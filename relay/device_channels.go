package main

import (
	"context"
	"errors"
	"net/http"
	"sync"
	"time"

	"github.com/google/uuid"
	"github.com/gorilla/websocket"
)

type boardStream struct {
	frames        chan []byte
	done          chan struct{}
	next          uint32
	haveSeq       bool
	input, output bool
	limit         int64
	reliable      bool
	once          sync.Once
}

// The board checks the capability again at open. The Relay applies the same
// direction, size and loss policy on the public socket before routing frames.
func (p *boardLink) OpenChannel(parent context.Context, deployment, name, id string) error {
	snapshot, err := p.service.snapshot(p.device)
	if err != nil {
		return err
	}
	active := asObject(snapshot["active_deployment"])
	if active["deployment_id"] != deployment {
		return problem("STALE_DEPLOYMENT", "deployment has changed")
	}
	var cap Object
	declarations, _ := active["channels"].([]any)
	for _, item := range declarations {
		o := asObject(item)
		if o["name"] == name {
			cap = o
			break
		}
	}
	if cap == nil {
		return problem("CHANNEL_NOT_FOUND", "undeclared channel")
	}
	dir := asString(cap["direction"])
	limit := intValue(cap["max_frame_bytes"])
	if limit <= 0 {
		limit = p.maxChunk
	}
	stream := &boardStream{
		frames: make(chan []byte, 8), done: make(chan struct{}),
		input: dir == "in" || dir == "duplex", output: dir == "out" || dir == "duplex",
		limit: min(limit, p.maxChunk), reliable: cap["overflow"] != "drop_oldest",
	}
	p.mu.Lock()
	p.streams[id] = stream
	p.mu.Unlock()
	ctx, cancel := context.WithTimeout(parent, 8*time.Second)
	defer cancel()
	replies, stop := p.listen(id)
	defer stop()
	err = p.send(Object{"type": "channel.open", "channel_id": id, "deployment_id": deployment, "channel_name": name})
	if err == nil {
		_, err = p.wait(ctx, replies, "channel.opened")
	}
	if err != nil {
		p.CloseChannel(id)
	}
	return err
}

func (p *boardLink) forgetStream(id string) bool {
	p.mu.Lock()
	s := p.streams[id]
	delete(p.streams, id)
	p.mu.Unlock()
	if s != nil {
		s.once.Do(func() { close(s.done) })
		return true
	}
	return false
}
func (p *boardLink) CloseChannel(id string) {
	if p.forgetStream(id) {
		_ = p.send(Object{"type": "channel.close", "channel_id": id})
	}
}
func (p *boardLink) routeStream(id string, seq uint32, data []byte) {
	p.mu.Lock()
	s := p.streams[id]
	p.mu.Unlock()
	if s == nil {
		return
	}
	if !s.output || int64(len(data)) > s.limit || (s.reliable && seq != s.next) {
		p.CloseChannel(id)
		return
	}
	if s.haveSeq && int32(seq-s.next) < 0 {
		return
	}
	s.next = seq + 1
	s.haveSeq = true
	select {
	case s.frames <- data:
		return
	default:
	}
	if s.reliable {
		p.CloseChannel(id)
		return
	}
	select {
	case <-s.frames:
	default:
	}
	select {
	case s.frames <- data:
	default:
	}
}
func (p *boardLink) ServeChannel(w http.ResponseWriter, r *http.Request, id string) {
	p.mu.Lock()
	stream := p.streams[id]
	p.mu.Unlock()
	if stream == nil {
		httpProblem(w, http.StatusGone, "channel ended")
		return
	}
	client, err := wsUpgrade.Upgrade(w, r, nil)
	if err != nil {
		return
	}
	defer p.CloseChannel(id)
	defer client.Close()
	parsed, err := uuid.Parse(id)
	if err != nil {
		return
	}
	client.SetReadLimit(stream.limit)
	finished := make(chan error, 1)
	go func() {
		var seq uint32
		for {
			kind, data, err := client.ReadMessage()
			if err == nil && (kind != websocket.BinaryMessage || !stream.input) {
				err = errors.New("unexpected client payload")
			}
			if err == nil {
				err = p.write(websocket.BinaryMessage, packet(2, parsed, seq, data))
				seq++
			}
			if err != nil {
				finished <- err
				return
			}
		}
	}()
	for {
		select {
		case <-p.done:
			return
		case <-stream.done:
			return
		case <-finished:
			return
		case frame := <-stream.frames:
			_ = client.SetWriteDeadline(time.Now().Add(4 * time.Second))
			if client.WriteMessage(websocket.BinaryMessage, frame) != nil {
				return
			}
		}
	}
}

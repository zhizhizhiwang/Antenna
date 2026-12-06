package main

import (
	"bytes"
	"context"
	"encoding/binary"
	"encoding/json"
	"errors"
	"fmt"
	"log"
	"net/http"
	"sync"
	"time"

	"github.com/google/uuid"
	"github.com/gorilla/websocket"
)

const (
	wireHeader   = 21
	maxControl   = 64 << 10
	maxWireChunk = 16 << 10
)

var wsUpgrade = websocket.Upgrader{HandshakeTimeout: 8 * time.Second}

type outputTransfer struct {
	id                                uuid.UUID
	object, deployment, media, digest string
	size                              int64
	data                              bytes.Buffer
}

type boardLink struct {
	conn              *websocket.Conn
	service           *Service
	device            string
	maxBlob, maxChunk int64
	done              chan struct{}
	shutdown          sync.Once
	sendMu            sync.Mutex
	mu                sync.Mutex
	pending           map[string]chan Object
	streams           map[string]*boardStream
	output            *outputTransfer // owned by the device reader
	inventorySent     int64           // guarded by service.mu
	inventoryWaiting  bool            // guarded by service.mu
	sequence          int64           // owned by the device reader
	lastStatus        int64           // guarded by service.mu
}

func (s *Service) deviceWS(w http.ResponseWriter, r *http.Request) {
	id, ok := s.authorizeDevice(r)
	if !ok {
		httpProblem(w, http.StatusUnauthorized, "device credentials required")
		return
	}
	c, err := wsUpgrade.Upgrade(w, r, nil)
	if err != nil {
		return
	}
	p := &boardLink{conn: c, service: s, device: id, done: make(chan struct{}), pending: make(map[string]chan Object), streams: make(map[string]*boardStream)}
	defer p.Close()
	c.SetReadLimit(maxControl)
	_ = c.SetReadDeadline(time.Now().Add(15 * time.Second))
	kind, data, err := c.ReadMessage()
	var hello Object
	if err != nil || kind != websocket.TextMessage || json.Unmarshal(data, &hello) != nil || asString(hello["type"]) != "hello" || intValue(hello["v"]) != 1 || asString(hello["device_id"]) != id {
		return
	}
	limits := asObject(hello["limits"])
	p.maxBlob = min(maxObject, intValue(limits["max_blob_bytes"]))
	p.maxChunk = min(int64(maxWireChunk), intValue(limits["max_chunk_bytes"]))
	if p.maxBlob <= 0 || p.maxChunk <= 0 {
		return
	}
	// Hold the writer through admission so welcome precedes any queued job.
	p.sendMu.Lock()
	err = s.attach(id, p, hello)
	if err == nil {
		_ = c.SetWriteDeadline(time.Now().Add(5 * time.Second))
		err = c.WriteJSON(Object{"v": 1, "type": "welcome", "max_blob_bytes": p.maxBlob, "max_chunk_bytes": p.maxChunk})
	}
	p.sendMu.Unlock()
	defer s.detach(id, p)
	if err != nil {
		return
	}
	log.Printf("device %s connected, boot %s", id, asString(hello["boot_id"]))
	defer log.Printf("device %s disconnected", id)
	_ = c.SetReadDeadline(time.Now().Add(75 * time.Second))
	c.SetPongHandler(func(_ string) error { return c.SetReadDeadline(time.Now().Add(75 * time.Second)) })
	go p.heartbeat()
	for {
		kind, data, err = c.ReadMessage()
		if err != nil {
			return
		}
		_ = c.SetReadDeadline(time.Now().Add(75 * time.Second))
		switch kind {
		case websocket.TextMessage:
			var m Object
			if json.Unmarshal(data, &m) != nil || intValue(m["v"]) != 1 {
				return
			}
			if err = p.control(m); err != nil {
				log.Printf("device %s rejected control %s: %v", id, asString(m["type"]), err)
				return
			}
		case websocket.BinaryMessage:
			if err = p.binary(data); err != nil {
				return
			}
		default:
			return
		}
	}
}

func (p *boardLink) Limits() (int64, int64) { return p.maxBlob, p.maxChunk }
func (p *boardLink) Close() error {
	p.shutdown.Do(func() { close(p.done); _ = p.conn.Close() })
	return nil
}
func (p *boardLink) heartbeat() {
	tick := time.NewTicker(20 * time.Second)
	defer tick.Stop()
	for {
		select {
		case <-p.done:
			return
		case <-tick.C:
			if p.conn.WriteControl(websocket.PingMessage, nil, time.Now().Add(5*time.Second)) != nil {
				p.Close()
				return
			}
		}
	}
}
func (p *boardLink) write(kind int, data []byte) error {
	p.sendMu.Lock()
	defer p.sendMu.Unlock()
	_ = p.conn.SetWriteDeadline(time.Now().Add(5 * time.Second))
	err := p.conn.WriteMessage(kind, data)
	if err != nil {
		p.Close()
	}
	return err
}
func (p *boardLink) send(m Object) error {
	m["v"] = 1
	data, err := json.Marshal(m)
	if err != nil {
		return err
	}
	if len(data) > maxControl {
		return errors.New("control exceeds frame limit")
	}
	return p.write(websocket.TextMessage, data)
}
func (p *boardLink) listen(key string) (chan Object, func()) {
	q := make(chan Object, 4)
	p.mu.Lock()
	p.pending[key] = q
	p.mu.Unlock()
	return q, func() { p.mu.Lock(); delete(p.pending, key); p.mu.Unlock() }
}
func (p *boardLink) wait(ctx context.Context, ch chan Object, expected string) (Object, error) {
	select {
	case <-ctx.Done():
		return nil, &DeviceError{Code: "UNKNOWN", Stage: "timeout", Message: "board acknowledgement timed out"}
	case <-p.done:
		return nil, &DeviceError{Code: "UNKNOWN", Stage: "disconnected", Message: "board disconnected before acknowledgement"}
	case m := <-ch:
		typ := asString(m["type"])
		if typ == "blob.error" || m["ok"] == false {
			v := asObject(m["error"])
			active, known := m["active_deployment"]
			code := asString(v["code"])
			if code == "" {
				code = "DEVICE_ERROR"
			}
			state := Object{}
			for _, k := range []string{"persistence", "previous_deployment", "last_crash", "last_control"} {
				if val, ok := m[k]; ok {
					state[k] = val
				}
			}
			return nil, &DeviceError{Code: code, Stage: asString(m["stage"]), Message: asString(v["message"]), Active: asObject(active), ActiveKnown: known, State: state, Order: intValue(m["_wire_order"])}
		}
		if typ != expected {
			return nil, fmt.Errorf("received %s while waiting for %s", typ, expected)
		}
		return m, nil
	}
}
func (p *boardLink) control(m Object) error {
	typ := asString(m["type"])
	var key string
	switch typ {
	case "blob.accept", "blob.ready", "blob.error":
		key = asString(m["transfer_id"])
	case "deploy.result", "app.result", "module.result":
		p.sequence++
		m["_wire_order"] = p.sequence
		key = asString(m["job_id"])
		if typ == "module.result" {
			if err := p.service.acknowledgeReboot(p, m); err != nil {
				return err
			}
		}
	case "inventory.result", "device.status":
		return p.service.updateDevice(p, m)
	case "job.diagnostic":
		return p.service.appendDiagnostic(p, m)
	case "channel.opened":
		key = asString(m["channel_id"])
	case "channel.close":
		p.forgetStream(asString(m["channel_id"]))
		return nil
	case "blob.begin":
		return p.startOutput(m)
	case "app.event":
		if err := p.service.recordEvent(p.device, m); err != nil {
			return err
		}
		return p.send(Object{"type": "event.ack", "event_id": m["event_id"]})
	case "deploy.progress", "job.stage":
		p.service.setStage(asString(m["job_id"]), asString(m["stage"]))
		return nil
	default:
		return fmt.Errorf("unsupported message %q", typ)
	}
	p.mu.Lock()
	ch := p.pending[key]
	p.mu.Unlock()
	if ch != nil {
		select {
		case ch <- m:
		default:
			return errors.New("too many replies")
		}
	}
	return nil
}
func (p *boardLink) blobError(id, reason string) error {
	return p.send(Object{"type": "blob.error", "transfer_id": id, "error": Object{"code": "INVALID_BLOB", "message": reason}})
}
func (p *boardLink) startOutput(m Object) error {
	raw := asString(m["transfer_id"])
	id, err := uuid.Parse(raw)
	size := intValue(m["size_bytes"])
	object := asString(m["object_id"])
	if err != nil || p.output != nil || m["purpose"] != "output" || size < 0 || size > p.maxBlob {
		return p.blobError(raw, "invalid output declaration or receiver busy")
	}
	p.output = &outputTransfer{id: id, object: object, deployment: asString(m["deployment_id"]), media: asString(m["media_type"]), digest: asString(m["sha256"]), size: size}
	if err = p.send(Object{"type": "blob.accept", "transfer_id": raw}); err != nil {
		return err
	}
	if size == 0 {
		return p.finishOutput()
	}
	return nil
}
func (p *boardLink) finishOutput() error {
	t := p.output
	p.output = nil
	_, err := p.service.saveOutput(p.device, t.deployment, t.object, t.media, t.digest, &t.data, t.size)
	if err != nil {
		return p.blobError(t.id.String(), err.Error())
	}
	return p.send(Object{"type": "blob.ready", "transfer_id": t.id.String(), "object_id": t.object})
}
func packet(kind byte, id uuid.UUID, n uint32, payload []byte) []byte {
	b := make([]byte, wireHeader+len(payload))
	b[0] = kind
	copy(b[1:17], id[:])
	binary.BigEndian.PutUint32(b[17:21], n)
	copy(b[21:], payload)
	return b
}
func (p *boardLink) binary(b []byte) error {
	if len(b) < wireHeader || int64(len(b)-wireHeader) > p.maxChunk {
		return errors.New("invalid binary message size")
	}
	var id uuid.UUID
	copy(id[:], b[1:17])
	n := binary.BigEndian.Uint32(b[17:21])
	data := b[21:]
	switch b[0] {
	case 1:
		t := p.output
		if t == nil || t.id != id {
			return p.blobError(id.String(), "unexpected transfer")
		}
		if int(n) != t.data.Len() || len(data) == 0 || int64(t.data.Len()+len(data)) > t.size {
			p.output = nil
			return p.blobError(id.String(), "invalid object offset or size")
		}
		_, _ = t.data.Write(data)
		if int64(t.data.Len()) == t.size {
			return p.finishOutput()
		}
	case 2:
		p.routeStream(id.String(), n, data)
	default:
		return errors.New("unknown binary kind")
	}
	return nil
}

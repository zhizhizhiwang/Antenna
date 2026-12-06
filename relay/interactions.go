package main

import (
	"bytes"
	"context"
	"database/sql"
	"errors"
	"io"
	"log"
	"net/http"
	"strings"
	"time"
)

func (s *Service) recordEvent(device string, e Object) error {
	if device != s.cfg.DeviceID {
		return errors.New("device not bound")
	}
	id, dep := asString(e["event_id"]), asString(e["deployment_id"])
	if id == "" || len(id) > 128 || strings.ContainsAny(id, "\r\n") || dep == "" || asString(e["name"]) == "" || intValue(e["uptime_ms"]) < 0 {
		return errors.New("invalid app.event")
	}
	body := Object{"device_id": device, "event_id": id, "deployment_id": dep, "name": e["name"], "uptime_ms": e["uptime_ms"], "payload": e["payload"], "output_ids": e["output_ids"]}
	if err := s.checkOutputs(device, dep, body["output_ids"]); err != nil {
		return err
	}
	// This single durable row is both the event and its pending delivery record.
	wire := objectJSON(body)
	res, err := s.db.Exec("INSERT INTO events(device,id,body) SELECT ?,?,? WHERE EXISTS(SELECT 1 FROM owned_deployments WHERE device=? AND dep=?) ON CONFLICT(device,id) DO NOTHING", device, id, wire, device, dep)
	if err != nil {
		return err
	}
	if n, _ := res.RowsAffected(); n == 0 {
		var previous string
		if err = s.db.QueryRow("SELECT body FROM events WHERE device=? AND id=?", device, id).Scan(&previous); err != nil || previous != wire {
			return errors.New("unknown deployment or conflicting event ID")
		}
	}
	return nil
}

func (s *Service) dispatch(ctx context.Context) {
	client := &http.Client{Timeout: 8 * time.Second, CheckRedirect: func(*http.Request, []*http.Request) error { return http.ErrUseLastResponse }}
	t := time.NewTicker(350 * time.Millisecond)
	defer t.Stop()
	for {
		select {
		case <-ctx.Done():
			return
		case <-t.C:
		}
		s.expireChannels()
		if s.cfg.WebhookURL == "" {
			continue
		}
		var dev, id, body string
		var attempts int
		err := s.db.QueryRow("SELECT device,id,body,attempts FROM events WHERE delivered=0 AND next_try<=? ORDER BY rowid LIMIT 1", time.Now().Unix()).Scan(&dev, &id, &body, &attempts)
		if errors.Is(err, sql.ErrNoRows) {
			continue
		}
		if err != nil {
			log.Printf("event queue: %v", err)
			continue
		}
		req, err := http.NewRequestWithContext(ctx, http.MethodPost, s.cfg.WebhookURL, bytes.NewBufferString(body))
		if err != nil {
			log.Printf("invalid webhook configuration")
			return
		}
		req.Header.Set("Content-Type", "application/json")
		req.Header.Set("Idempotency-Key", dev+"/"+id)
		if s.cfg.WebhookToken != "" {
			req.Header.Set("Authorization", "Bearer "+s.cfg.WebhookToken)
		}
		resp, err := client.Do(req)
		ok := false
		if err == nil {
			ok = resp.StatusCode >= 200 && resp.StatusCode < 300
			_, _ = io.Copy(io.Discard, io.LimitReader(resp.Body, 4096))
			_ = resp.Body.Close()
		}
		delay := time.Second << min(attempts, 6)
		if _, err = s.db.Exec("UPDATE events SET attempts=attempts+1, delivered=?,next_try=? WHERE device=? AND id=?", ok, time.Now().Add(delay).Unix(), dev, id); err != nil {
			log.Printf("could not persist webhook receipt for %s", id)
		}
	}
}

func (s *Service) takeChannelsLocked(device, dep string, p DevicePeer) []string {
	var ids []string
	for id, ch := range s.channels {
		if ch.device == device && (dep == "" || ch.deployment == dep) && ch.peer == p {
			ids = append(ids, id)
			delete(s.channels, id)
		}
	}
	return ids
}
func (s *Service) expireChannels() {
	s.mu.Lock()
	var expired []struct {
		id string
		p  DevicePeer
	}
	for id, ch := range s.channels {
		if !ch.used && !time.Now().Before(ch.expires) {
			expired = append(expired, struct {
				id string
				p  DevicePeer
			}{id, ch.peer})
			delete(s.channels, id)
		}
	}
	s.mu.Unlock()
	for _, x := range expired {
		x.p.CloseChannel(x.id)
	}
}
func (s *Service) openChannel(ctx context.Context, a Object) (Object, error) {
	device, dep, name := asString(a["device_id"]), asString(a["deployment_id"]), asString(a["channel_name"])
	s.mu.Lock()
	p := s.peers[device]
	snap, err := s.snapshot(device)
	s.mu.Unlock()
	if err != nil {
		return nil, err
	}
	if p == nil {
		return nil, problem("DEVICE_OFFLINE", "board is offline")
	}
	if activeID(snap) != dep {
		return nil, problem("STALE_DEPLOYMENT", "channel deployment changed")
	}
	if err := s.checkLiveActivation(device, snap); err != nil {
		return nil, err
	}
	if named(caps(snap, "channels"), name) == nil {
		return nil, problem("CHANNEL_NOT_FOUND", "unknown channel")
	}
	id := newID()
	if err = p.OpenChannel(ctx, dep, name, id); err != nil {
		return nil, err
	}
	credential := token()
	expires := time.Now().Add(ticketTTL)
	s.mu.Lock()
	snap, err = s.snapshot(device)
	if err != nil || activeID(snap) != dep || s.peers[device] != p {
		s.mu.Unlock()
		p.CloseChannel(id)
		return nil, problem("STALE_DEPLOYMENT", "channel deployment changed during handshake")
	}
	s.channels[id] = &channelLease{device: device, deployment: dep, digest: digest(credential), peer: p, expires: expires}
	s.mu.Unlock()
	return Object{"channel_id": id, "ws_url": "wss" + strings.TrimPrefix(s.cfg.BaseURL, "https") + "/v1/channels/" + id + "/ws", "channel_token": credential, "expires_at": iso(expires)}, nil
}
func (s *Service) closeChannel(id string) (Object, error) {
	s.mu.Lock()
	ch := s.channels[id]
	delete(s.channels, id)
	s.mu.Unlock()
	if ch == nil {
		return nil, problem("CHANNEL_NOT_FOUND", "unknown channel")
	}
	ch.peer.CloseChannel(id)
	return Object{"channel_id": id, "closed": true}, nil
}
func (s *Service) channelWS(w http.ResponseWriter, r *http.Request) {
	id := r.PathValue("id")
	s.mu.Lock()
	ch := s.channels[id]
	if ch == nil || !equal(ch.digest, digest(bearer(r))) {
		s.mu.Unlock()
		httpProblem(w, 401, "invalid channel credential")
		return
	}
	if !time.Now().Before(ch.expires) || s.peers[ch.device] != ch.peer {
		s.mu.Unlock()
		httpProblem(w, 410, "channel expired")
		return
	}
	if ch.used {
		s.mu.Unlock()
		httpProblem(w, 409, "channel already connected")
		return
	}
	ch.used = true
	s.mu.Unlock()
	defer func() {
		s.mu.Lock()
		if s.channels[id] == ch {
			delete(s.channels, id)
		}
		s.mu.Unlock()
		ch.peer.CloseChannel(id)
	}()
	ch.peer.ServeChannel(w, r, id)
}

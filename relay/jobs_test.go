package main

import (
	"context"
	"testing"
	"time"
)

// A timed-out, still-open device connection must be closed before more work
// can leave the queue. A reconnect is the source of truth for board state.
type timedOutPeer struct {
	DevicePeer
	closed chan struct{}
}

func (p *timedOutPeer) Close() error { close(p.closed); return nil }

func TestTimedOutLiveConnectionRequiresFreshHello(t *testing.T) {
	const device = "s3"
	s, err := openService(Config{DataDir: t.TempDir(), DeviceID: device})
	if err != nil {
		t.Fatal(err)
	}
	defer s.db.Close()
	p := &timedOutPeer{closed: make(chan struct{})}
	s.peers[device] = p
	if _, err = s.db.Exec("INSERT INTO jobs(id,device,request,kind,dep,args,state,stage) VALUES('j',?,'r','invoke','d','{}','running','dispatch')", device); err != nil {
		t.Fatal(err)
	}
	if err = s.finish(device, "j", "invoke", "d", p, Object{}, Object{}, nil, &DeviceError{Code: "UNKNOWN", Stage: "timeout", Message: "missing board reply"}); err != nil {
		t.Fatal(err)
	}
	select {
	case <-p.closed:
	case <-time.After(time.Second):
		t.Fatal("timed-out connection stayed open")
	}
	if o, err := s.job("j"); err != nil || o["state"] != "unknown" || o["stage"] != "timeout" {
		t.Fatalf("incorrect outcome %v (%v)", o, err)
	}
	if more, err := s.runNext(context.Background()); more || err != nil {
		t.Fatalf("dispatched work before next hello: %v, %v", more, err)
	}
}

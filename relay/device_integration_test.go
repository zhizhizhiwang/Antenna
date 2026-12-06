package main

import (
	"bytes"
	"context"
	"crypto/tls"
	"encoding/binary"
	"encoding/json"
	"io"
	"net/http"
	"net/http/httptest"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/google/uuid"
	"github.com/gorilla/websocket"
	"github.com/modelcontextprotocol/go-sdk/mcp"
)

type testAgentTransport struct{ trusted http.RoundTripper }

func (tr testAgentTransport) RoundTrip(req *http.Request) (*http.Response, error) {
	req = req.Clone(req.Context())
	req.Header.Set("Authorization", "Bearer test-agent")
	req.Header.Set("Origin", req.URL.Scheme+"://"+req.URL.Host)
	return tr.trusted.RoundTrip(req)
}

type deviceHarness struct {
	t       *testing.T
	ctx     context.Context
	origin  string
	http    *http.Client
	service *Service
	agent   *mcp.ClientSession
	dial    websocket.Dialer
	board   *websocket.Conn
}

func newDeviceHarness(t *testing.T, hook string) *deviceHarness {
	return newConfiguredHarness(t, hook, nil)
}

func newConfiguredHarness(t *testing.T, hook string, setup func(*Config)) *deviceHarness {
	t.Helper()
	cfg := Config{DataDir: t.TempDir(), DeviceID: "board-demo",
		AgentToken: "test-agent", DeviceToken: "test-device", WebhookURL: hook, WebhookToken: "test-hook"}
	if setup != nil {
		setup(&cfg)
	}
	service, err := openService(cfg)
	if err != nil {
		t.Fatal(err)
	}
	server := httptest.NewUnstartedServer(service.handler())
	service.cfg.BaseURL = "https://" + server.Listener.Addr().String()
	server.StartTLS()
	ctx, cancel := context.WithTimeout(context.Background(), 30*time.Second)
	var workers sync.WaitGroup
	workers.Go(func() { service.work(ctx) })
	workers.Go(func() { service.dispatch(ctx) })
	h := &deviceHarness{t: t, ctx: ctx, origin: server.URL, http: server.Client(), service: service,
		dial: websocket.Dialer{TLSClientConfig: &tls.Config{RootCAs: server.Client().Transport.(*http.Transport).TLSClientConfig.RootCAs}}}
	t.Cleanup(func() {
		if h.board != nil {
			_ = h.board.Close()
		}
		if h.agent != nil {
			_ = h.agent.Close()
		}
		cancel()
		workers.Wait()
		server.Close()
		_ = service.db.Close()
	})
	h.connectAgent()
	return h
}

func (h *deviceHarness) connectAgent() {
	h.t.Helper()
	client := mcp.NewClient(&mcp.Implementation{Name: "device-integration", Version: "1"}, nil)
	session, err := client.Connect(h.ctx, &mcp.StreamableClientTransport{
		Endpoint: h.origin + "/mcp", HTTPClient: &http.Client{Transport: testAgentTransport{h.http.Transport}},
		DisableStandaloneSSE: true, MaxRetries: -1}, nil)
	if err != nil {
		h.t.Fatal(err)
	}
	h.agent = session
}

func (h *deviceHarness) call(name string, args Object) (*mcp.CallToolResult, error) {
	return h.agent.CallTool(h.ctx, &mcp.CallToolParams{Name: name, Arguments: args})
}

func (h *deviceHarness) tool(name string, args Object) Object {
	h.t.Helper()
	result, err := h.call(name, args)
	if err != nil {
		h.t.Fatal(err)
	}
	if result.IsError {
		h.t.Fatalf("%s failed: %s", name, objectJSON(result.Content))
	}
	obj, ok := result.StructuredContent.(map[string]any)
	if !ok {
		h.t.Fatalf("%s missing structured result: %v", name, result)
	}
	return obj
}

func (h *deviceHarness) rejected(name string, args Object, code string) {
	h.t.Helper()
	r, err := h.call(name, args)
	if err != nil {
		h.t.Fatal(err)
	}
	if !r.IsError || !strings.Contains(objectJSON(r.Content), code) {
		h.t.Fatalf("%s expected %s, got %v", name, code, r)
	}
}

func (h *deviceHarness) connect(boot string, active any) {
	h.t.Helper()
	url := "wss" + strings.TrimPrefix(h.origin, "https") + "/v1/device/ws"
	board, _, err := h.dial.DialContext(h.ctx, url, http.Header{"Authorization": {"Bearer test-device"}, "Origin": {h.origin}})
	if err != nil {
		h.t.Fatal(err)
	}
	h.board = board
	h.send(Object{"type": "hello", "device_id": "board-demo", "boot_id": boot, "target": "esp32s3",
		"board_profile": "esp32s3-devkitc-1-n16r8@1.1", "build_profile": "antenna-s3-build@1", "host_abi": "antenna-host@1",
		"inventory_revision": 1, "identity_source": "static_config", "skill_ids": Object{"platform": "platform/antenna-s3-build@1"},
		"peripherals": []Object{{"instance_id": "boot", "slot": "board", "model_id": "espressif.devkitc.boot-button",
			"hw_revision": "1.1", "skill_id": "device/devkitc-boot-button@1",
			"binding": Object{"kind": "gpio", "signals": Object{"signal": Object{"gpio": 0}}}}},
		"limits": Object{"max_blob_bytes": 1 << 20, "max_chunk_bytes": 512}, "active_deployment": active})
	h.read("welcome")
}

func (h *deviceHarness) send(msg Object) {
	h.t.Helper()
	msg["v"] = 1
	_ = h.board.SetWriteDeadline(time.Now().Add(3 * time.Second))
	if err := h.board.WriteJSON(msg); err != nil {
		h.t.Fatal(err)
	}
}

func (h *deviceHarness) read(kind string) Object {
	h.t.Helper()
	_ = h.board.SetReadDeadline(time.Now().Add(5 * time.Second))
	var msg Object
	if err := h.board.ReadJSON(&msg); err != nil {
		h.t.Fatal(err)
	}
	if msg["type"] != kind || msg["v"] != float64(1) {
		h.t.Fatalf("expected %s, received %v", kind, msg)
	}
	return msg
}

func (h *deviceHarness) openChannel(deployment, name string) Object {
	h.t.Helper()
	type opening struct {
		result *mcp.CallToolResult
		err    error
	}
	opened := make(chan opening, 1)
	channelArgs := Object{"device_id": "board-demo", "deployment_id": deployment, "channel_name": name}
	go func() { r, e := h.call("open_channel", channelArgs); opened <- opening{r, e} }()
	open := h.read("channel.open")
	h.send(Object{"type": "channel.opened", "channel_id": open["channel_id"], "ok": true})
	o := <-opened
	if o.err != nil || o.result.IsError {
		h.t.Fatalf("open_channel: %v, %v", o.result, o.err)
	}
	return asObject(o.result.StructuredContent)
}

func (h *deviceHarness) waitJob(id any, state string) Object {
	h.t.Helper()
	var job Object
	for deadline := time.Now().Add(5 * time.Second); time.Now().Before(deadline); time.Sleep(20 * time.Millisecond) {
		job = h.tool("get_job", Object{"job_id": id})
		if job["state"] == state {
			return job
		}
	}
	h.t.Fatalf("job %v did not reach %s: %v", id, state, job)
	return nil
}

func (h *deviceHarness) status(method, url, token string, body io.Reader, want int) {
	h.t.Helper()
	req, err := http.NewRequestWithContext(h.ctx, method, url, body)
	if err != nil {
		h.t.Fatal(err)
	}
	req.Header.Set("Authorization", "Bearer "+token)
	resp, err := h.http.Do(req)
	if err != nil {
		h.t.Fatal(err)
	}
	defer resp.Body.Close()
	if resp.StatusCode != want {
		h.t.Fatalf("%s %s: got %d, expected %d", method, url, resp.StatusCode, want)
	}
}

// Seed the immutable object store to isolate the transfer and acknowledgement
// state machine. The board double accepts opaque bytes and never executes them.
func (h *deviceHarness) stageArtifact(data []byte, version ...string) string {
	h.t.Helper()
	sha := digest(string(data))
	tmp, err := h.service.stageObject(bytes.NewReader(data), int64(len(data)), sha)
	if err != nil {
		h.t.Fatal(err)
	}
	id := "art-" + newID()
	v := "1"
	if len(version) > 0 {
		v = version[0]
	}
	err = h.service.publish(id, tmp, Object{"device_id": "board-demo", "kind": "elf", "size_bytes": len(data),
		"sha256": sha, "media_type": "application/octet-stream", "target": "esp32s3", "host_abi": "antenna-host@" + v, "build_profile": "antenna-s3-build@" + v})
	if err != nil {
		h.t.Fatal(err)
	}
	return id
}

func (h *deviceHarness) receiveBlob(data []byte) {
	h.t.Helper()
	begin := h.read("blob.begin")
	id, err := uuid.Parse(asString(begin["transfer_id"]))
	if err != nil || intValue(begin["size_bytes"]) != int64(len(data)) {
		h.t.Fatalf("bad blob declaration %v", begin)
	}
	h.send(Object{"type": "blob.accept", "transfer_id": id.String()})
	for offset := 0; offset < len(data); {
		kind, msg, err := h.board.ReadMessage()
		if err != nil {
			h.t.Fatal(err)
		}
		if kind != websocket.BinaryMessage || len(msg) <= 21 || len(msg) > 21+512 || msg[0] != 1 || !bytes.Equal(msg[1:17], id[:]) ||
			binary.BigEndian.Uint32(msg[17:21]) != uint32(offset) {
			h.t.Fatalf("invalid block at offset %d", offset)
		}
		end := offset + len(msg) - 21
		if end > len(data) || !bytes.Equal(msg[21:], data[offset:end]) {
			h.t.Fatalf("incorrect contents at offset %d", offset)
		}
		offset = end
	}
	h.send(Object{"type": "blob.ready", "transfer_id": id.String(), "object_id": begin["object_id"]})
}

func TestDeviceRecoveryAndEventDelivery(t *testing.T) {
	type delivery struct {
		auth, key string
		body      Object
	}
	deliveries := make(chan delivery, 8)
	var attempts int
	var mu sync.Mutex
	webhook := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		var body Object
		if err := json.NewDecoder(r.Body).Decode(&body); err != nil {
			http.Error(w, err.Error(), 400)
			return
		}
		mu.Lock()
		attempts++
		first := attempts == 1
		mu.Unlock()
		deliveries <- delivery{r.Header.Get("Authorization"), r.Header.Get("Idempotency-Key"), body}
		if first {
			http.Error(w, "retry", 503)
			return
		}
		w.WriteHeader(204)
	}))
	t.Cleanup(webhook.Close)
	h := newDeviceHarness(t, webhook.URL)
	h.status("POST", h.origin+"/mcp", "test-device", nil, 401)
	h.status("GET", h.origin+"/v1/device/ws", "test-agent", nil, 401)
	h.connect("boot-1", nil)
	if o := h.tool("inspect_device", Object{}); o["online"] != true || o["boot_id"] != "boot-1" {
		t.Fatalf("wrong snapshot: %v", o)
	}

	data := bytes.Repeat([]byte("fragmented-module"), 90)
	artifact := h.stageArtifact(data)
	deployArgs := Object{"device_id": "board-demo", "artifact_id": artifact, "expected_active": nil, "inventory_revision": 1, "request_id": "deploy-once"}
	deploy := h.tool("deploy_module", deployArgs)
	h.receiveBlob(data)
	cmd := h.read("deploy.begin")
	if cmd["deployment_id"] != deploy["deployment_id"] || cmd["job_id"] != deploy["job_id"] || cmd["sha256"] != digest(string(data)) {
		t.Fatalf("wrong deploy command: %v", cmd)
	}
	// The board loaded the program, but the connection failed before its result.
	_ = h.board.Close()
	h.waitJob(deploy["job_id"], "unknown")
	if o := h.tool("inspect_device", Object{}); o["online"] != false || o["boot_id"] != "boot-1" {
		t.Fatalf("wrong offline snapshot: %v", o)
	}
	active := Object{"deployment_id": deploy["deployment_id"], "artifact_id": artifact, "sha256": digest(string(data)),
		"operations": []Object{{"name": "sample_once", "input_schema": Object{"type": "object"}}},
		"channels":   []Object{{"name": "board_io", "max_frame_bytes": 5, "direction": "duplex", "overflow": "drop_oldest"}}}
	h.connect("boot-1", active)
	h.waitJob(deploy["job_id"], "succeeded")
	if retry := h.tool("deploy_module", deployArgs); retry["job_id"] != deploy["job_id"] {
		t.Fatal("duplicate deploy created a job")
	}

	invoke := Object{"device_id": "board-demo", "deployment_id": deploy["deployment_id"], "operation": "sample_once", "arguments": Object{}, "request_id": "invoke-once"}
	job := h.tool("invoke_module", invoke)
	if cmd := h.read("app.invoke"); cmd["job_id"] != job["job_id"] {
		t.Fatal("wrong invocation job")
	}
	_ = h.board.Close() // a side effect may already have occurred
	h.waitJob(job["job_id"], "unknown")
	h.connect("boot-1", active)
	if retry := h.tool("invoke_module", invoke); retry["job_id"] != job["job_id"] {
		t.Fatal("ambiguous call replayed")
	}
	h.waitJob(job["job_id"], "unknown")
	invoke["arguments"] = Object{"changed": true}
	h.rejected("invoke_module", invoke, "REQUEST_ID_CONFLICT")

	event := Object{"type": "app.event", "event_id": "boot-1:1", "deployment_id": deploy["deployment_id"],
		"name": "button_pressed", "uptime_ms": 2300, "payload": Object{"pressed": true}, "output_ids": []string{}}
	for range 2 {
		h.send(event)
		if ack := h.read("event.ack"); ack["event_id"] != event["event_id"] {
			t.Fatal("incorrect event ack")
		}
	}
	for range 2 {
		select {
		case d := <-deliveries:
			if d.auth != "Bearer test-hook" || d.key != "board-demo/boot-1:1" || d.body["event_id"] != event["event_id"] ||
				d.body["deployment_id"] != deploy["deployment_id"] || asObject(d.body["payload"])["pressed"] != true {
				t.Fatalf("unexpected delivery: %v", d)
			}
		case <-time.After(5 * time.Second):
			t.Fatal("webhook retry missing")
		}
	}
	var delivered, tries int
	for until := time.Now().Add(2 * time.Second); delivered == 0 && time.Now().Before(until); time.Sleep(10 * time.Millisecond) {
		if err := h.service.db.QueryRow("SELECT delivered,attempts FROM events WHERE device=? AND id=?", "board-demo", "boot-1:1").Scan(&delivered, &tries); err != nil {
			t.Fatal(err)
		}
	}
	if delivered != 1 || tries != 2 {
		t.Fatalf("delivery ledger: delivered=%d attempts=%d", delivered, tries)
	}

	lease := h.openChannel(asString(deploy["deployment_id"]), "board_io")
	url := "https" + strings.TrimPrefix(asString(lease["ws_url"]), "wss")
	h.status("GET", url, "test-agent", nil, 401)
	// Fill the bounded telemetry queue before attaching a consumer. An event
	// acknowledgement is an ordering barrier for the preceding device frames.
	cid := uuid.MustParse(asString(lease["channel_id"]))
	for seq := range uint32(32) {
		if err := h.board.WriteMessage(websocket.BinaryMessage, packet(2, cid, seq, []byte{byte(seq)})); err != nil {
			t.Fatal(err)
		}
	}
	h.send(event)
	h.read("event.ack")
	stream, _, err := h.dial.DialContext(h.ctx, asString(lease["ws_url"]), http.Header{"Authorization": {"Bearer " + asString(lease["channel_token"])}})
	if err != nil {
		t.Fatal(err)
	}
	defer stream.Close()
	_ = stream.SetReadDeadline(time.Now().Add(3 * time.Second))
	for seq := byte(24); seq < 32; seq++ {
		kind, data, err := stream.ReadMessage()
		if err != nil || kind != websocket.BinaryMessage || !bytes.Equal(data, []byte{seq}) {
			t.Fatalf("slow consumer expected %d, got %v, %v", seq, data, err)
		}
	}
	h.status("GET", url, asString(lease["channel_token"]), nil, 409)
	rgb := []byte{4, 9, 3}
	if err := stream.WriteMessage(websocket.BinaryMessage, rgb); err != nil {
		t.Fatal(err)
	}
	kind, frame, err := h.board.ReadMessage()
	if err != nil || kind != websocket.BinaryMessage || !bytes.Equal(frame, packet(2, cid, 0, rgb)) {
		t.Fatalf("incorrect duplex input %v, %v", frame, err)
	}
	// A fresh board connection invalidates channel tickets from the old peer.
	_ = h.board.Close()
	h.connect("boot-2", nil)
	h.status("GET", url, asString(lease["channel_token"]), nil, 401)
	h.rejected("open_channel", Object{"device_id": "board-demo", "deployment_id": deploy["deployment_id"], "channel_name": "board_io"}, "STALE_DEPLOYMENT")
	invoke["request_id"] = "new-request-on-old-deployment"
	h.rejected("invoke_module", invoke, "STALE_DEPLOYMENT")
	if o := h.tool("inspect_device", Object{}); o["active_deployment"] != nil || o["boot_id"] != "boot-2" {
		t.Fatalf("unexpected cold boot state: %v", o)
	}
}

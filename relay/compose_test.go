package main

import (
	"archive/zip"
	"bytes"
	"context"
	"crypto/tls"
	"crypto/x509"
	"encoding/json"
	"io"
	"net/http"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"github.com/google/uuid"
	"github.com/gorilla/websocket"
	"github.com/modelcontextprotocol/go-sdk/mcp"
)

// scripts/test-compose.sh owns the two listeners, test volume and certificate.
func composeHarness(t *testing.T) (*deviceHarness, string) {
	t.Helper()
	dir := os.Getenv("ANTENNA_SMOKE_DIR")
	if dir == "" {
		t.Skip("requires scripts/test-compose.sh")
	}
	cert, err := os.ReadFile(filepath.Join(dir, "cert.pem"))
	if err != nil {
		t.Fatal(err)
	}
	roots := x509.NewCertPool()
	if !roots.AppendCertsFromPEM(cert) {
		t.Fatal("invalid smoke certificate")
	}
	trust := &tls.Config{RootCAs: roots}
	ctx, cancel := context.WithTimeout(t.Context(), 30*time.Second)
	t.Cleanup(cancel)
	h := &deviceHarness{t: t, ctx: ctx, origin: os.Getenv("ANTENNA_BASE_URL"),
		http: &http.Client{Transport: &http.Transport{TLSClientConfig: trust}},
		dial: websocket.Dialer{TLSClientConfig: trust}}
	h.connectAgent()
	t.Cleanup(func() {
		if h.board != nil {
			_ = h.board.Close()
		}
		_ = h.agent.Close()
		h.http.CloseIdleConnections()
	})
	return h, filepath.Join(dir, "receipts.json")
}

func smokeDeployment() Object {
	return Object{"deployment_id": "smoke-deployment",
		"operations": []Object{{"name": "consume", "input_schema": Object{"type": "object"}}},
		"channels":   []Object{{"name": "echo", "direction": "duplex", "max_frame_bytes": 32}}}
}

func smokePayload() []byte { return bytes.Repeat([]byte("Antenna!"), (1<<20)/8) }

type smokeReceipt struct {
	InputID string
	SDKs    []Object
}

func TestComposeProxy(t *testing.T) {
	h, receiptPath := composeHarness(t)
	if want := os.Getenv("ANTENNA_EXPECTED_VERSION"); want != "" {
		if got := h.agent.InitializeResult().ServerInfo.Version; got != want {
			t.Fatalf("MCP server version %q, want %q", got, want)
		}
	}
	h.status("GET", h.origin+"/v1/device/ws", "test-agent", nil, 401)
	tools, err := h.agent.ListTools(h.ctx, &mcp.ListToolsParams{})
	if err != nil || len(tools.Tools) != len(toolCatalog()) {
		t.Fatalf("tools/list failed or incomplete: %v", err)
	}
	h.connect("proxy-smoke", smokeDeployment())
	if o := h.tool("inspect_device", Object{}); o["online"] != true {
		t.Fatal("simulated device did not connect")
	}

	var sdks []Object
	for _, id := range []string{"device/servo-sg90@1", "device/joystick-xy@1"} {
		skill := h.tool("get_skill", Object{"skill_id": id})
		if skill["skill_id"] != id || asString(skill["body"]) == "" {
			t.Fatalf("missing peripheral skill %s", id)
		}
	}
	for _, id := range []string{"platform/antenna-s3-build@1", "platform/antenna-s3-build@2", "platform/antenna-s3-build@3"} {
		skill := h.tool("get_skill", Object{"skill_id": id})
		files := list(skill["attachments"])
		if len(files) != 1 {
			t.Fatal("expected one SDK attachment")
		}
		sdk := asObject(files[0])
		if !strings.HasPrefix(asString(sdk["url"]), h.origin+"/v1/files/") {
			t.Fatal("SDK URL is outside the public origin")
		}
		h.status("GET", asString(sdk["url"]), "test-agent", nil, 401)
		sdks = append(sdks, sdk)
	}

	data := smokePayload()
	ticket := h.tool("prepare_upload", Object{"kind": "input", "device_id": "board-demo",
		"deployment_id": "smoke-deployment", "size_bytes": len(data), "sha256": digest(string(data)),
		"media_type": "application/octet-stream"})
	putURL := asString(ticket["put_url"])
	if !strings.HasPrefix(putURL, h.origin+"/v1/uploads/") {
		t.Fatal("upload URL is outside the public origin")
	}
	h.status("PUT", putURL, "test-agent", nil, 401)
	req, err := http.NewRequestWithContext(h.ctx, "PUT", putURL, bytes.NewReader(data))
	if err != nil {
		t.Fatal(err)
	}
	req.Header.Set("Authorization", "Bearer "+asString(ticket["upload_token"]))
	resp, err := h.http.Do(req)
	if err != nil {
		t.Fatal(err)
	}
	defer resp.Body.Close()
	var upload Object
	if resp.StatusCode != 201 || json.NewDecoder(resp.Body).Decode(&upload) != nil || asString(upload["input_id"]) == "" {
		t.Fatalf("1 MiB upload failed: %s", resp.Status)
	}
	receipt, err := json.Marshal(smokeReceipt{InputID: asString(upload["input_id"]), SDKs: sdks})
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(receiptPath, receipt, 0600); err != nil {
		t.Fatal(err)
	}
	testProxiedChannel(h)
}

func testProxiedChannel(h *deviceHarness) {
	t := h.t
	t.Helper()
	lease := h.openChannel("smoke-deployment", "echo")
	url := asString(lease["ws_url"])
	if !strings.HasPrefix(url, "wss"+strings.TrimPrefix(h.origin, "https")+"/v1/channels/") {
		t.Fatal("channel URL is outside the public origin")
	}
	h.status("GET", "https"+strings.TrimPrefix(url, "wss"), "test-agent", nil, 401)
	channel, _, err := h.dial.DialContext(h.ctx, url, http.Header{
		"Authorization": {"Bearer " + asString(lease["channel_token"])}, "Origin": {h.origin}})
	if err != nil {
		t.Fatal(err)
	}
	defer channel.Close()
	payload := []byte("echo")
	if err := channel.WriteMessage(websocket.BinaryMessage, payload); err != nil {
		t.Fatal(err)
	}
	kind, frame, err := h.board.ReadMessage()
	id := uuid.MustParse(asString(lease["channel_id"]))
	if err != nil || kind != websocket.BinaryMessage || !bytes.Equal(frame, packet(2, id, 0, payload)) {
		t.Fatalf("client frame did not reach device: %v", err)
	}
	if err := h.board.WriteMessage(websocket.BinaryMessage, frame); err != nil {
		t.Fatal(err)
	}
	_ = channel.SetReadDeadline(time.Now().Add(5 * time.Second))
	kind, echoed, err := channel.ReadMessage()
	if err != nil || kind != websocket.BinaryMessage || !bytes.Equal(echoed, payload) {
		t.Fatalf("device frame did not reach client: %v", err)
	}
}

// Both the scoped download ticket and input ID predate container recreation.
func TestComposePersistence(t *testing.T) {
	h, receiptPath := composeHarness(t)
	b, err := os.ReadFile(receiptPath)
	if err != nil {
		t.Fatal(err)
	}
	var receipt smokeReceipt
	if err := json.Unmarshal(b, &receipt); err != nil {
		t.Fatal(err)
	}
	if o := h.tool("inspect_device", Object{}); o["online"] != false || o["boot_id"] != "proxy-smoke" {
		t.Fatal("missing persisted device snapshot")
	}
	if len(receipt.SDKs) != 3 {
		t.Fatal("expected all three versioned SDKs")
	}
	for i, descriptor := range receipt.SDKs {
		verifySDK(h, descriptor, i+1)
	}

	h.connect("proxy-smoke", smokeDeployment())
	job := h.tool("invoke_module", Object{"operation": "consume", "device_id": "board-demo",
		"deployment_id": "smoke-deployment", "request_id": "persisted-object", "arguments": Object{},
		"input_ids": []string{receipt.InputID}})
	h.receiveBlob(smokePayload())
	invoke := h.read("app.invoke")
	if invoke["job_id"] != job["job_id"] {
		t.Fatal("unexpected job after restart")
	}
	h.send(Object{"type": "app.result", "ok": true, "job_id": job["job_id"], "output_ids": []string{}})
	h.waitJob(job["job_id"], "succeeded")
}

func verifySDK(h *deviceHarness, descriptor Object, version int) {
	t := h.t
	t.Helper()
	req, err := http.NewRequestWithContext(h.ctx, "GET", asString(descriptor["url"]), nil)
	if err != nil {
		t.Fatal(err)
	}
	req.Header.Set("Authorization", "Bearer "+asString(descriptor["download_token"]))
	resp, err := h.http.Do(req)
	if err != nil {
		t.Fatal(err)
	}
	defer resp.Body.Close()
	archive, err := io.ReadAll(resp.Body)
	if err != nil || resp.StatusCode != 200 || digest(string(archive)) != descriptor["sha256"] || int64(len(archive)) != intValue(descriptor["size_bytes"]) {
		t.Fatalf("SDK download failed or digest mismatch: %s, %v", resp.Status, err)
	}
	if version == 1 && (len(archive) != 12422 || digest(string(archive)) != "07ca608c86a29555a00a65e5924fab2e36ba2fbcfa21d58f17085b7f8ff01e57") {
		t.Fatal("the frozen v1 SDK changed")
	}
	if version == 2 && digest(string(archive)) != "a6bde761f64c7e9fe27d7571b627ab296aac8e6c5ee431beaf4a4a3885c6689d" {
		t.Fatal("the frozen v2 SDK changed")
	}
	sdk, err := zip.NewReader(bytes.NewReader(archive), int64(len(archive)))
	if err != nil {
		t.Fatal(err)
	}
	for _, name := range []string{"LICENSE", "include/antenna_host.h", "build.py"} {
		f, err := sdk.Open(name)
		if err != nil {
			t.Fatalf("SDK missing %s: %v", name, err)
		}
		if name == "include/antenna_host.h" {
			header, err := io.ReadAll(f)
			if err != nil || bytes.Contains(header, []byte("antenna_finish(")) != (version >= 2) {
				t.Fatalf("SDK v%d ABI/header mismatch", version)
			}
		}
		f.Close()
	}
	if version == 3 {
		exports, err := sdk.Open("exports.def")
		if err != nil {
			t.Fatal(err)
		}
		defer exports.Close()
		catalog, err := io.ReadAll(exports)
		if err != nil || !bytes.Contains(catalog, []byte("ANTENNA_EXPORT(ledc_timer_config)")) || !bytes.Contains(catalog, []byte("ANTENNA_EXPORT(adc_oneshot_read)")) {
			t.Fatal("v3 SDK is missing PWM or ADC imports")
		}
	}
}

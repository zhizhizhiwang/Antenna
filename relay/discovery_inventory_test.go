package main

import (
	"encoding/xml"
	"io"
	"net/http"
	"net/url"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"testing"
	"time"

	"github.com/modelcontextprotocol/go-sdk/mcp"
)

func TestOriginDiscoveryAndSkillResources(t *testing.T) {
	dir := t.TempDir()
	skill := filepath.Join(dir, "platform", "fixture@2")
	if err := os.MkdirAll(skill, 0700); err != nil {
		t.Fatal(err)
	}
	for name, body := range map[string]string{"SKILL.md": "# Firmware manual\nRead the pins.", "sdk.zip": "test", "attachments.json": `[{"name":"sdk.zip","path":"sdk.zip","media_type":"application/zip"}]`} {
		if err := os.WriteFile(filepath.Join(skill, name), []byte(body), 0600); err != nil {
			t.Fatal(err)
		}
	}
	h := newConfiguredHarness(t, "", func(c *Config) { c.SkillsDir = dir; c.DemoPassword = "operator-only" })
	resp, err := h.http.Get(h.origin + "/")
	if err != nil {
		t.Fatal(err)
	}
	page, _ := io.ReadAll(resp.Body)
	resp.Body.Close()
	if resp.StatusCode != 200 || !strings.Contains(string(page), "/mcp") || strings.Contains(string(page), "/_demo") || strings.Contains(string(page), "board-demo") {
		t.Fatalf("unexpected landing page %s", page)
	}
	h.status("GET", h.origin+"/.well-known/mcp", "", nil, 404)
	h.status("POST", h.origin+"/", "", nil, 401)
	h.status("GET", h.origin+"/_demo/peripherals", "test-agent", nil, 401)
	client := mcp.NewClient(&mcp.Implementation{Name: "origin-test", Version: "1"}, nil)
	session, err := client.Connect(h.ctx, &mcp.StreamableClientTransport{Endpoint: h.origin + "/", HTTPClient: &http.Client{Transport: testAgentTransport{h.http.Transport}}, DisableStandaloneSSE: true}, nil)
	if err != nil {
		t.Fatal(err)
	}
	defer session.Close()
	resources, err := session.ListResources(h.ctx, nil)
	if err != nil || len(resources.Resources) != 2 {
		t.Fatalf("resources %v %v", resources, err)
	}
	content, err := session.ReadResource(h.ctx, &mcp.ReadResourceParams{URI: "antenna://skills/platform/fixture@2"})
	if err != nil || !strings.Contains(content.Contents[0].Text, "Read the pins") || strings.Contains(content.Contents[0].Text, "download_token") {
		t.Fatalf("resource %v %v", content, err)
	}
	if len(list(h.tool("list_skills", Object{})["skills"])) != 1 {
		t.Fatal("skill missing")
	}
	unseen := asObject(list(h.tool("list_devices", Object{})["devices"])[0])
	if unseen["device_id"] != "board-demo" || unseen["online"] != false || unseen["inventory_known"] != false {
		t.Fatalf("unseen device %v", unseen)
	}
	var count int
	if err = h.service.db.QueryRow("SELECT count(*) FROM downloads").Scan(&count); err != nil || count != 0 {
		t.Fatalf("resources minted tickets %d %v", count, err)
	}
	h.tool("get_skill", Object{"skill_id": "platform/fixture@2"})
	if err = h.service.db.QueryRow("SELECT count(*) FROM downloads").Scan(&count); err != nil || count != 1 {
		t.Fatalf("download ticket %d %v", count, err)
	}
	h.connect("legacy", nil)
	h.rejected("reboot_device", Object{"device_id": "board-demo", "request_id": "legacy-reboot", "expected_active": nil, "expected_boot_id": "legacy"}, "UNSUPPORTED_FIRMWARE")
}

func testPeripheral(id string) Object {
	return Object{"instance_id": id, "slot": "test", "model_id": "model", "hw_revision": "1", "skill_id": "device/fixture@2", "binding": Object{"kind": "gpio", "signals": Object{"signal": Object{"gpio": 4}}}}
}
func (h *deviceHarness) connectV2(boot string, rev int, ids []string, active, previous any, persistence ...Object) {
	h.t.Helper()
	var fields Object
	if len(persistence) > 0 {
		fields = Object{"persistence": persistence[0]}
	}
	h.connectV2Hello(boot, rev, ids, active, previous, fields)
}
func (h *deviceHarness) connectV2Hello(boot string, rev int, ids []string, active, previous any, fields Object) {
	h.t.Helper()
	ws, _, err := h.dial.DialContext(h.ctx, "wss"+strings.TrimPrefix(h.origin, "https")+"/v1/device/ws", http.Header{"Authorization": {"Bearer test-device"}})
	if err != nil {
		h.t.Fatal(err)
	}
	h.board = ws
	peripherals := []Object{}
	for _, id := range ids {
		peripherals = append(peripherals, testPeripheral(id))
	}
	hello := Object{"type": "hello", "device_id": "board-demo", "boot_id": boot, "target": "esp32s3", "build_profile": "antenna-s3-build@2", "host_abi": "antenna-host@2", "board_profile": "devkit", "skill_ids": Object{"platform": "platform/fixture@2"}, "inventory_revision": rev, "features": []string{"inventory.apply", "module.stop", "module.rollback", "device.reboot"}, "identity_source": "demo_config", "peripherals": peripherals, "active_deployment": active, "previous_deployment": previous, "limits": Object{"max_blob_bytes": 1048576, "max_chunk_bytes": 1024}}
	for k, v := range fields {
		hello[k] = v
	}
	h.send(hello)
	h.read("welcome")
}

func TestRebootReceiptAfterLostAcknowledgement(t *testing.T) {
	h := newDeviceHarness(t, "")
	ids := []string{"boot_button", "rgb_led"}
	h.connectV2("before", 1, ids, nil, nil)
	req := Object{"device_id": "board-demo", "request_id": "restart-once", "expected_active": nil, "expected_boot_id": "before"}
	job := h.tool("reboot_device", req)["job_id"]
	wire := h.read("device.reboot")
	if wire["job_id"] != job {
		t.Fatal(wire)
	}
	h.board.Close() // The reset happened before module.result was delivered.
	h.waitJob(job, "unknown")
	receipt := Object{"operation": "device.reboot", "ok": true, "job_id": job, "request_id": "restart-once", "from_boot_id": "before"}
	fields := Object{"last_control": receipt}
	h.connectV2Hello("before", 1, ids, nil, nil, fields)
	h.waitJob(job, "unknown") // An accepted request without a new boot is insufficient.
	h.board.Close()
	receipt["request_id"] = "another-request"
	h.connectV2Hello("after", 1, ids, nil, nil, fields)
	h.waitJob(job, "unknown")
	h.board.Close()
	receipt["request_id"] = "restart-once"
	h.connectV2Hello("after", 1, ids, nil, nil, fields)
	result := asObject(h.waitJob(job, "succeeded")["result"])
	if result["from_boot_id"] != "before" || result["boot_id"] != "after" || result["confirmation"] != "device_receipt" {
		t.Fatal(result)
	}
	if retry := h.tool("reboot_device", req); retry["job_id"] != job {
		t.Fatalf("reboot retry created another job: %v", retry)
	}
}

// Read hidden controls from the HTML that an authenticated operator receives.
func (h *deviceHarness) demoForm(action string) url.Values {
	h.t.Helper()
	req, err := http.NewRequestWithContext(h.ctx, "GET", h.origin+"/_demo/peripherals", nil)
	if err != nil {
		h.t.Fatal(err)
	}
	req.SetBasicAuth("demo", "operator-only")
	res, err := h.http.Do(req)
	if err != nil {
		h.t.Fatal(err)
	}
	defer res.Body.Close()
	if res.StatusCode != http.StatusOK {
		h.t.Fatalf("GET demo form: %s", res.Status)
	}
	if got := res.Header.Get("Referrer-Policy"); got != "same-origin" {
		h.t.Fatalf("demo form Referrer-Policy = %q, want same-origin", got)
	}

	decoder := xml.NewDecoder(res.Body)
	decoder.Strict = false
	decoder.AutoClose = xml.HTMLAutoClose
	var form url.Values
	for {
		token, err := decoder.Token()
		if err == io.EOF {
			h.t.Fatalf("demo page did not offer %q form", action)
		}
		if err != nil {
			h.t.Fatal(err)
		}
		switch tag := token.(type) {
		case xml.StartElement:
			if tag.Name.Local != "form" && tag.Name.Local != "input" {
				continue
			}
			attrs := map[string]string{}
			for _, attr := range tag.Attr {
				attrs[attr.Name.Local] = attr.Value
			}
			if tag.Name.Local == "form" && attrs["method"] == "post" {
				form = url.Values{}
			}
			if tag.Name.Local == "input" && form != nil && attrs["type"] == "hidden" {
				form.Set(attrs["name"], attrs["value"])
			}
		case xml.EndElement:
			if tag.Name.Local == "form" {
				if form.Get("action") == action {
					return form
				}
				form = nil
			}
		}
	}
}

func (h *deviceHarness) demoPost(vals url.Values, origin string) int {
	h.t.Helper()
	req, _ := http.NewRequestWithContext(h.ctx, "POST", h.origin+"/_demo/peripherals", strings.NewReader(vals.Encode()))
	req.SetBasicAuth("demo", "operator-only")
	req.Header.Set("Content-Type", "application/x-www-form-urlencoded")
	if origin != "" {
		req.Header.Set("Origin", origin)
	}
	client := *h.http
	client.CheckRedirect = func(*http.Request, []*http.Request) error { return http.ErrUseLastResponse }
	res, err := client.Do(req)
	if err != nil {
		h.t.Fatal(err)
	}
	res.Body.Close()
	return res.StatusCode
}
func awaitCheck(t *testing.T, check func() bool) {
	t.Helper()
	deadline := time.Now().Add(3 * time.Second)
	for !check() {
		if time.Now().After(deadline) {
			t.Fatal("state did not converge")
		}
		time.Sleep(10 * time.Millisecond)
	}
}
func TestDesiredConfigAndBoardControl(t *testing.T) {
	h := newConfiguredHarness(t, "", func(c *Config) { c.DemoPassword = "operator-only" })
	base := []string{"boot_button", "rgb_led"}
	h.connectV2("first", 1, base, nil, nil)
	save := h.demoForm("save")
	save.Set("peripheral", "st7789_gmt020")
	for _, origin := range []string{"null", "", "https://other.invalid"} {
		if got := h.demoPost(save, origin); got != http.StatusForbidden {
			t.Fatalf("save with Origin %q returned %d, want 403", origin, got)
		}
	}
	csrf := save.Get("csrf")
	for _, bad := range []string{"", "bad"} {
		save.Set("csrf", bad)
		if got := h.demoPost(save, h.origin); got != http.StatusForbidden {
			t.Fatalf("save with invalid CSRF returned %d, want 403", got)
		}
	}
	save.Set("csrf", csrf)
	if h.demoPost(save, h.origin) != 303 || h.demoPost(save, h.origin) != 409 {
		t.Fatal("revision guard failed")
	}
	req := h.read("inventory.apply")
	if intValue(req["inventory_revision"]) != 2 || len(list(req["peripheral_ids"])) != 3 {
		t.Fatalf("apply %v", req)
	}
	if o := h.tool("inspect_device", Object{}); intValue(o["inventory_revision"]) != 1 {
		t.Fatal("unconfirmed selection became visible")
	}
	expanded := slices.Concat(base, []string{"st7789_gmt020"})
	h.send(Object{"type": "inventory.result", "inventory_revision": 2, "ok": true, "peripherals": []Object{testPeripheral(base[0]), testPeripheral(base[1]), testPeripheral(expanded[2])}})
	awaitCheck(t, func() bool { return intValue(h.tool("inspect_device", Object{})["inventory_revision"]) == 2 })
	active := Object{"deployment_id": "old", "operations": []Object{}, "channels": []Object{}}
	h.send(Object{"type": "device.status", "active_deployment": active, "previous_deployment": nil})
	awaitCheck(t, func() bool { return activeID(h.tool("inspect_device", Object{})) == "old" })
	save.Set("revision", "2")
	if h.demoPost(save, h.origin) != 409 {
		t.Fatal("editing active module succeeded")
	}
	stop := h.demoForm("stop")
	if got := h.demoPost(stop, h.origin); got != http.StatusSeeOther {
		t.Fatalf("valid stop form returned %d, want 303", got)
	}
	wire := h.read("module.stop")
	stopJob := wire["job_id"]
	if wire["request_id"] != stop.Get("request_id") || wire["expected_boot_id"] != "first" || wire["expected_active"] != "old" {
		t.Fatalf("stop command did not match operator form: %v", wire)
	}
	for i := 0; i < maxJobLogs+5; i++ {
		h.send(Object{"type": "job.diagnostic", "job_id": stopJob, "level": "info", "message": "stopping", "uptime_ms": i})
	}
	h.send(Object{"type": "module.result", "ok": true, "job_id": wire["job_id"], "active_deployment": nil, "previous_deployment": active})
	awaitCheck(t, func() bool { return h.tool("get_job", Object{"job_id": stopJob})["state"] == "succeeded" })
	j := h.tool("get_job", Object{"job_id": stopJob})
	if len(list(j["diagnostics"])) != maxJobLogs || intValue(asObject(list(j["diagnostics"])[0])["uptime_ms"]) != 5 || j["diagnostics_truncated"] != true || intValue(j["diagnostics_dropped"]) != 5 {
		t.Fatalf("diagnostic retention %v", j)
	}
	args := Object{"device_id": "board-demo", "expected_boot_id": "first", "expected_active": "old", "request_id": stop.Get("request_id")}
	if dup := h.tool("stop_module", args); dup["job_id"] != stopJob {
		t.Fatal("stop retry was not idempotent")
	}
	h.rejected("stop_module", Object{"device_id": "board-demo", "expected_boot_id": "unexpected", "expected_active": "old", "request_id": "stale"}, "STALE_BOOT")
	roll := h.tool("rollback_module", Object{"device_id": "board-demo", "expected_boot_id": "first", "expected_active": nil, "expected_previous": "old", "request_id": "rollback"})
	wire = h.read("module.rollback")
	restored := Object{"deployment_id": roll["deployment_id"], "channels": []Object{}, "operations": []Object{}}
	h.send(Object{"type": "module.result", "job_id": wire["job_id"], "ok": true, "active_deployment": restored, "previous_deployment": nil})
	awaitCheck(t, func() bool { return activeID(h.tool("inspect_device", Object{})) == roll["deployment_id"] })
	reboot := h.tool("reboot_device", Object{"device_id": "board-demo", "expected_boot_id": "first", "expected_active": roll["deployment_id"], "request_id": "restart"})
	wire = h.read("device.reboot")
	h.send(Object{"type": "module.result", "job_id": wire["job_id"], "ok": true})
	awaitCheck(t, func() bool { return h.tool("get_job", Object{"job_id": reboot["job_id"]})["stage"] == "awaiting_boot" })
	h.board.Close()
	h.connectV2("second", 2, expanded, restored, nil)
	awaitCheck(t, func() bool { return h.tool("get_job", Object{"job_id": reboot["job_id"]})["state"] == "succeeded" })
}

func TestOfflineSelectionSurvivesRestartAndReconciles(t *testing.T) {
	cfg := Config{DeviceID: "board-demo", DataDir: t.TempDir()}
	s, err := openService(cfg)
	if err != nil {
		t.Fatal(err)
	}
	if err = s.saveSelection(cfg.DeviceID, 0, []string{"cam12_usb"}); err != nil {
		t.Fatal(err)
	}
	if err = s.db.Close(); err != nil {
		t.Fatal(err)
	}
	s, err = openService(cfg)
	if err != nil {
		t.Fatal(err)
	}
	defer s.db.Close()
	p, err := s.policy(cfg.DeviceID)
	if err != nil || p.Revision != 1 || !slices.Contains(p.IDs, "cam12_usb") {
		t.Fatalf("offline selection %v %v", p, err)
	}
	// The newly paired board uses the same revision for its factory defaults.
	snap := parseObject(objectJSON(Object{"features": []string{"inventory.apply"}, "inventory_revision": 1, "peripherals": []Object{testPeripheral("boot_button"), testPeripheral("rgb_led")}}))
	tx, err := s.db.Begin()
	if err != nil {
		t.Fatal(err)
	}
	if err = seedInventory(tx, cfg.DeviceID, snap); err != nil {
		t.Fatal(err)
	}
	if err = tx.Commit(); err != nil {
		t.Fatal(err)
	}
	p, err = s.policy(cfg.DeviceID)
	if err != nil || p.Revision != 2 || p.applied(snap) {
		t.Fatalf("reconciliation failed %v %v", p, err)
	}
}

func TestAdvertisedInventoryAcrossFirmwareChanges(t *testing.T) {
	h := newConfiguredHarness(t, "", func(c *Config) { c.DemoPassword = "operator-only" })
	base := []string{"boot_button", "rgb_led"}
	additions := []string{"servo_sg90", "joystick_xy"}
	all := slices.Concat(legacyPeripheralIDs, additions)
	v3 := Object{"build_profile": "antenna-s3-build@3", "supported_peripheral_ids": all}
	assertChoices := func(enabled bool) {
		t.Helper()
		view, err := h.service.demoView()
		if err != nil {
			t.Fatal(err)
		}
		var checked int
		for _, c := range view.Choices {
			if slices.Contains(additions, c.ID) {
				checked++
				if c.Supported != enabled {
					t.Fatalf("demo choice %s supported = %v, want %v", c.ID, c.Supported, enabled)
				}
			}
		}
		if checked != len(additions) {
			t.Fatal("missing optional demo choices")
		}
	}

	assertChoices(false)
	h.connectV2("old", 1, base, nil, nil)
	assertChoices(false)
	form := h.demoForm("save")
	form["peripheral"] = additions
	if got := h.demoPost(form, h.origin); got != http.StatusConflict {
		t.Fatalf("legacy board accepted new peripherals: HTTP %d", got)
	}
	h.board.Close()
	h.connectV2Hello("upgraded", 1, base, nil, nil, v3)
	assertChoices(true)
	h.board.Close()
	awaitCheck(t, func() bool { return h.tool("inspect_device", Object{})["online"] == false })
	if got := h.demoPost(form, h.origin); got != http.StatusSeeOther {
		t.Fatalf("offline save for known v3 board: HTTP %d", got)
	}

	h.connectV2("downgraded", 1, base, nil, nil)
	// A saved selection still targets the upgraded board; don't send it to old firmware.
	h.service.mu.Lock()
	peer := h.service.peers["board-demo"].(*boardLink)
	h.service.mu.Unlock()
	if err := h.service.pushInventory(peer); err != nil {
		t.Fatal(err)
	}
	h.service.mu.Lock()
	sent := peer.inventoryWaiting || peer.inventorySent > 0
	h.service.mu.Unlock()
	if sent {
		t.Fatal("unavailable peripheral selection dispatched to old firmware")
	}
	assertChoices(false)
	h.board.Close()

	h.connectV2Hello("upgraded-again", 1, base, nil, nil, v3)
	wire := h.read("inventory.apply")
	selected := slices.Concat(base, additions)
	if rev := intValue(wire["inventory_revision"]); rev != 2 || objectJSON(wire["peripheral_ids"]) != objectJSON(selected) {
		t.Fatalf("unexpected desired selection %v", wire)
	}
	confirmed := make([]Object, 0, len(selected))
	for _, id := range selected {
		confirmed = append(confirmed, testPeripheral(id))
	}
	h.send(Object{"type": "inventory.result", "inventory_revision": 2, "ok": true, "peripherals": confirmed})
	awaitCheck(t, func() bool {
		snap := h.tool("inspect_device", Object{})
		return intValue(snap["inventory_revision"]) == 2 && sameSelection(snap, selected) && slices.Equal(supportedPeripheralIDs(snap), all)
	})
}

func TestValidateSupportedPeripheralIDs(t *testing.T) {
	implicit := Object{"features": []any{"inventory.apply"}, "peripherals": []any{testPeripheral("joystick_xy")}}
	if err := validateInventorySupport(implicit); err == nil {
		t.Error("accepted new peripheral without advertised support")
	}
	for _, invalid := range []any{nil, "servo_sg90", []any{"boot_button"},
		[]any{"boot_button", "rgb_led", "servo_sg90", "servo_sg90"},
		[]any{"boot_button", "rgb_led", 3}, []any{"boot_button", "rgb_led"}} {
		snap := Object{"supported_peripheral_ids": invalid, "peripherals": []any{testPeripheral("servo_sg90")}}
		if err := validateInventorySupport(snap); err == nil {
			t.Errorf("accepted invalid supported IDs %v", invalid)
		}
	}
}

func TestCorrelateControlAndCrashAfterLostReply(t *testing.T) {
	cfg := Config{DeviceID: "board-demo", DataDir: t.TempDir()}
	s, err := openService(cfg)
	if err != nil {
		t.Fatal(err)
	}
	defer s.db.Close()
	for id, kind := range map[string]string{"matched": "stop_module", "unproven": "stop_module", "faulted": "deploy"} {
		_, err = s.db.Exec("INSERT INTO jobs(id,device,request,kind,dep,args,state,stage) VALUES(?,?,?,?,?,'{}','unknown','disconnected')", id, cfg.DeviceID, "req-"+id, kind, "old")
		if err != nil {
			t.Fatal(err)
		}
	}
	snap := Object{"boot_id": "new", "active_deployment": nil, "last_control": Object{"job_id": "matched", "request_id": "req-matched", "operation": "module.stop", "ok": true}, "last_crash": Object{"job_id": "faulted", "reason": "module_guard", "artifact_id": "bin", "deployment_id": "old", "log_tail": []string{"callback started"}}}
	tx, err := s.db.Begin()
	if err != nil {
		t.Fatal(err)
	}
	if err = reconcileControls(tx, cfg.DeviceID, snap); err != nil {
		t.Fatal(err)
	}
	if err = tx.Commit(); err != nil {
		t.Fatal(err)
	}
	for id, state := range map[string]string{"matched": "succeeded", "unproven": "unknown", "faulted": "failed"} {
		j, err := s.job(id)
		if err != nil || j["state"] != state {
			t.Fatalf("%s = %v %v", id, j, err)
		}
		if id == "faulted" && (j["stage"] != "crash" || asObject(j["last_crash"])["reason"] != "module_guard") {
			t.Fatalf("missing crash evidence %v", j)
		}
	}
}

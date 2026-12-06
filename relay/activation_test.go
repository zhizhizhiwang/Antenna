package main

import (
	"bytes"
	"encoding/json"
	"net/http"
	"testing"

	"github.com/google/uuid"
	"github.com/gorilla/websocket"
)

func TestColdRestoredModuleInputOutputEvent(t *testing.T) {
	h := newDeviceHarness(t, "")
	peripherals := []string{"boot_button", "rgb_led"}
	h.connectV2("original", 1, peripherals, nil, nil)
	image := []byte("board-owned ELF transfer fixture")
	art := h.stageArtifact(image, "2")
	dep := h.tool("deploy_module", Object{"device_id": "board-demo", "request_id": "install", "inventory_revision": 1, "expected_active": nil, "artifact_id": art})
	h.receiveBlob(image)
	cmd := h.read("deploy.begin")
	ops := []Object{{"name": "echo", "input_schema": Object{"type": "object"}}}
	h.send(Object{"type": "deploy.result", "ok": true, "deployment_id": dep["deployment_id"], "job_id": cmd["job_id"], "operations": ops, "channels": []Object{}})
	h.waitJob(dep["job_id"], "succeeded")
	h.board.Close()
	fresh := "dep-" + newID()
	active := Object{"deployment_id": fresh, "artifact_id": art, "sha256": digest(string(image)), "operations": ops, "channels": []Object{}}
	// Updating the resident firmware preserves the qualified v2 ELF in Flash.
	h.connectV2Hello("cold", 1, peripherals, active, nil, Object{
		"build_profile": "antenna-s3-build@3",
		"persistence":   Object{"state": "confirmed", "autostart": true, "current": active},
	})
	if activeID(h.tool("inspect_device", Object{})) != fresh {
		t.Fatal("restored activation not visible")
	}
	h.rejected("invoke_module", Object{"device_id": "board-demo", "request_id": "stale", "deployment_id": dep["deployment_id"], "operation": "echo", "arguments": Object{}}, "STALE_DEPLOYMENT")
	data := []byte("cold boot echo")
	input := h.tool("prepare_upload", Object{"device_id": "board-demo", "kind": "input", "deployment_id": fresh, "sha256": digest(string(data)), "size_bytes": len(data), "media_type": "text/plain"})
	req, _ := http.NewRequestWithContext(h.ctx, "PUT", asString(input["put_url"]), bytes.NewReader(data))
	req.Header.Set("Authorization", "Bearer "+asString(input["upload_token"]))
	res, err := h.http.Do(req)
	if err != nil {
		t.Fatal(err)
	}
	var uploaded Object
	if err = json.NewDecoder(res.Body).Decode(&uploaded); err != nil {
		t.Fatal(err)
	}
	res.Body.Close()
	j := h.tool("invoke_module", Object{"device_id": "board-demo", "request_id": "after-restart", "deployment_id": fresh, "operation": "echo", "arguments": Object{}, "input_ids": []any{uploaded["input_id"]}})
	h.receiveBlob(data)
	h.read("app.invoke")
	transfer := uuid.New()
	out := "out-" + newID()
	h.send(Object{"type": "blob.begin", "transfer_id": transfer.String(), "purpose": "output", "object_id": out, "deployment_id": fresh, "sha256": digest(string(data)), "size_bytes": len(data), "media_type": "text/plain"})
	h.read("blob.accept")
	if err = h.board.WriteMessage(websocket.BinaryMessage, packet(1, transfer, 0, data)); err != nil {
		t.Fatal(err)
	}
	h.read("blob.ready")
	h.send(Object{"type": "app.result", "ok": true, "job_id": j["job_id"], "output_ids": []string{out}})
	h.waitJob(j["job_id"], "succeeded")
	if got := h.tool("read_output", Object{"output_id": out}); got["deployment_id"] != fresh || got["text"] != string(data) {
		t.Fatal(got)
	}
	h.send(Object{"type": "app.event", "name": "echo_finished", "event_id": "cold:1", "deployment_id": fresh, "output_ids": []string{out}, "uptime_ms": 85})
	h.read("event.ack")
	if got := h.tool("get_job", Object{"job_id": dep["job_id"]}); got["state"] != "succeeded" {
		t.Fatal(got)
	}
	// An authenticated board's assertion alone must not authorize a different hash.
	h.board.Close()
	active["deployment_id"] = "dep-" + newID()
	active["sha256"] = digest("different")
	h.connectV2("foreign", 1, peripherals, active, nil, Object{"state": "confirmed", "autostart": true, "current": active})
	h.rejected("invoke_module", Object{"device_id": "board-demo", "request_id": "foreign", "deployment_id": active["deployment_id"], "operation": "echo", "arguments": Object{}}, "UNVERIFIED_ACTIVATION")
	h.send(Object{"type": "blob.begin", "transfer_id": uuid.NewString(), "purpose": "output", "object_id": "out-" + newID(), "deployment_id": active["deployment_id"], "sha256": digest(""), "size_bytes": 0, "media_type": "text/plain"})
	h.read("blob.accept")
	h.read("blob.error")
}

func TestELFProfileCompatibility(t *testing.T) {
	tuple := func(profile string) Object {
		return Object{"target": "esp32s3", "host_abi": "antenna-host@2", "build_profile": profile}
	}
	const v2, v3 = "antenna-s3-build@2", "antenna-s3-build@3"
	for _, tc := range []struct {
		board, elf, overrideField, overrideValue string
		compatible                               bool
	}{
		{v2, v2, "", "", true}, {v3, v3, "", "", true}, {v3, v2, "", "", true},
		{v2, v3, "", "", false}, {v3, "", "", "", false},
		{v3, v2, "target", "esp32", false}, {v3, v2, "host_abi", "antenna-host@1", false},
	} {
		artifact := tuple(tc.elf)
		if tc.overrideField != "" {
			artifact[tc.overrideField] = tc.overrideValue
		}
		if err := checkELFCompatibility(tuple(tc.board), artifact); (err == nil) != tc.compatible {
			t.Errorf("board %s, artifact %v: expected compatible=%t, got %v", tc.board, artifact, tc.compatible, err)
		}
	}
}

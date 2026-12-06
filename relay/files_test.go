package main

import (
	"encoding/json"
	"io"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func TestUploadTicketsAndImmutableReplay(t *testing.T) {
	s, err := openService(Config{DataDir: t.TempDir(), DeviceID: "board", BaseURL: "https://relay.example"})
	if err != nil {
		t.Fatal(err)
	}
	defer s.db.Close()
	snap := Object{"active_deployment": Object{"deployment_id": "dep"}, "limits": Object{"max_blob_bytes": 1024}}
	if _, err = s.db.Exec("INSERT INTO devices VALUES(?,?,0)", "board", objectJSON(snap)); err != nil {
		t.Fatal(err)
	}
	data := "test\x00data"
	ticket, err := s.prepare(Object{"device_id": "board", "deployment_id": "dep", "kind": "input", "sha256": digest(data), "size_bytes": len(data), "media_type": "application/octet-stream"})
	if err != nil {
		t.Fatal(err)
	}
	put := func(secret, body string, want int) Object {
		t.Helper()
		r := httptest.NewRequest(http.MethodPut, asString(ticket["put_url"]), strings.NewReader(body))
		r.SetPathValue("id", asString(ticket["upload_id"]))
		r.Header.Set("Authorization", "Bearer "+secret)
		w := httptest.NewRecorder()
		s.putUpload(w, r)
		if w.Code != want {
			t.Fatalf("PUT status %d, want %d: %s", w.Code, want, w.Body)
		}
		var o Object
		if err := json.Unmarshal(w.Body.Bytes(), &o); err != nil {
			t.Fatal(err)
		}
		return o
	}
	secret := asString(ticket["upload_token"])
	put("wrong", data, 401)
	put(secret, "bad", 422)
	first := put(secret, data, 201)
	second := put(secret, data, 201)
	if first["input_id"] != second["input_id"] {
		t.Fatal("replayed upload created a new input")
	}
	put(secret, "west\x00data", 422)
	obj, err := s.object(asString(first["input_id"]))
	if err != nil {
		t.Fatal(err)
	}
	b, err := os.ReadFile(asString(obj["path"]))
	if err != nil || string(b) != data {
		t.Fatal("immutable input changed", err)
	}
	if _, err = s.readOutput(asString(first["input_id"])); err == nil {
		t.Fatal("input exposed as output")
	}
	if _, err = s.db.Exec("UPDATE uploads SET expires=0"); err != nil {
		t.Fatal(err)
	}
	put(secret, data, 410)
}

func TestSkillAttachmentScopedDownload(t *testing.T) {
	root := t.TempDir()
	dir := filepath.Join(root, "platform", "fixture@1")
	if err := os.MkdirAll(dir, 0700); err != nil {
		t.Fatal(err)
	}
	for name, data := range map[string]string{"SKILL.md": "Firmware SDK", "sdk.zip": "SDK fixture", "attachments.json": `[{"name":"sdk.zip","path":"sdk.zip","media_type":"application/zip"}]`} {
		if err := os.WriteFile(filepath.Join(dir, name), []byte(data), 0600); err != nil {
			t.Fatal(err)
		}
	}
	s, err := openService(Config{DataDir: t.TempDir(), SkillsDir: root, BaseURL: "https://relay.example"})
	if err != nil {
		t.Fatal(err)
	}
	defer s.db.Close()
	o, err := s.skill("platform/fixture@1")
	if err != nil {
		t.Fatal(err)
	}
	f := o["attachments"].([]Object)[0]
	if f["sha256"] != digest("SDK fixture") {
		t.Fatal("wrong advertised attachment digest")
	}
	mux := http.NewServeMux()
	mux.HandleFunc("GET /v1/files/{id}", s.getFile)
	for _, test := range []struct {
		secret string
		status int
	}{{"wrong", 401}, {asString(f["download_token"]), 200}} {
		r := httptest.NewRequest("GET", asString(f["url"]), nil)
		r.Header.Set("Authorization", "Bearer "+test.secret)
		w := httptest.NewRecorder()
		mux.ServeHTTP(w, r)
		if w.Code != test.status {
			t.Fatal(w.Code, w.Body)
		}
		if w.Code == 200 {
			b, _ := io.ReadAll(w.Result().Body)
			if string(b) != "SDK fixture" {
				t.Fatal("wrong attachment")
			}
		}
	}
}

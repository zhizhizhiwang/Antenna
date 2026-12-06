package main

import (
	_ "embed"
	"errors"
	"html/template"
	"net/http"
	"slices"
	"strconv"
)

//go:embed peripherals.html
var peripheralPage string
var demoPage = template.Must(template.New("hardware").Parse(peripheralPage))

type demoChoice struct {
	peripheralChoice
	Desired, Applied, Supported bool
}
type demoView struct {
	Device, Token, Boot, Active, State, Error, RequestID string
	Desired, Applied                                     int64
	Online, Editable, CanStop                            bool
	Choices                                              []demoChoice
}

func (s *Service) demoView() (demoView, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	id := s.cfg.DeviceID
	v := demoView{Device: id, Token: s.formToken, RequestID: newID(), Online: s.peers[id] != nil, Editable: true, Applied: -1}
	p, err := s.policy(id)
	if err != nil {
		return v, err
	}
	snap, err := s.snapshot(id)
	if err != nil {
		var d *DeviceError
		if !errors.As(err, &d) || d.Code != "DEVICE_NOT_FOUND" {
			return v, err
		}
	}
	v.Desired, v.State, v.Error = p.Revision, "Pending board confirmation", p.Failure
	ids := reportedIDs(snap)
	if snap != nil {
		v.Applied, v.Boot, v.Active = intValue(snap["inventory_revision"]), asString(snap["boot_id"]), activeID(snap)
		v.Editable = supports(snap, "inventory.apply") && v.Active == ""
		v.CanStop = supports(snap, "module.stop") && v.Online && v.Active != ""
		switch {
		case !supports(snap, "inventory.apply"):
			v.State = "Firmware update required"
		case !selectionSupported(snap, p.IDs):
			v.State = "Desired selection requires newer board firmware"
		case p.applied(snap):
			v.State = "Confirmed by board"
		case p.Failure != "":
			v.State = "Board rejected the selection"
		}
	}
	supported := supportedPeripheralIDs(snap)
	for _, c := range peripheralCatalog {
		v.Choices = append(v.Choices, demoChoice{c, slices.Contains(p.IDs, c.ID), slices.Contains(ids, c.ID), slices.Contains(supported, c.ID)})
	}
	return v, nil
}

func (s *Service) demoPeripherals(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Cache-Control", "private, no-store")
	w.Header().Set("X-Content-Type-Options", "nosniff")
	// Native form POSTs need their same-origin Origin for the check below.
	w.Header().Set("Referrer-Policy", "same-origin")
	w.Header().Set("Content-Security-Policy", "default-src 'none'; style-src 'unsafe-inline'; frame-ancestors 'none'; form-action 'self'; base-uri 'none'")
	user, pass, ok := r.BasicAuth()
	if !ok || !equal(digest(pass), digest(s.cfg.DemoPassword)) || user != "demo" {
		w.Header().Set("WWW-Authenticate", `Basic realm="Antenna hardware", charset="UTF-8"`)
		http.Error(w, "Sign in with the demo operator account.", 401)
		return
	}
	switch r.Method {
	case "POST":
		if r.Header.Get("Origin") != s.cfg.BaseURL {
			http.Error(w, "Origin verification failed.", 403)
			return
		}
		r.Body = http.MaxBytesReader(w, r.Body, 8192)
		if err := r.ParseForm(); err != nil {
			http.Error(w, "Invalid hardware form.", 400)
			return
		}
		if !equal(r.PostForm.Get("csrf"), s.formToken) {
			http.Error(w, "Refresh the page to renew this form.", 403)
			return
		}
		var err error
		switch r.PostForm.Get("action") {
		case "save":
			var revision int64
			if revision, err = strconv.ParseInt(r.PostForm.Get("revision"), 10, 64); err == nil {
				err = s.saveSelection(s.cfg.DeviceID, revision, r.PostForm["peripheral"])
			}
		case "stop":
			request := r.PostForm.Get("request_id")
			if len(request) == 0 || len(request) > 256 {
				http.Error(w, "Invalid request ID.", 400)
				return
			}
			_, err = s.submit("stop_module", Object{"device_id": s.cfg.DeviceID, "expected_boot_id": r.PostForm.Get("boot"), "expected_active": r.PostForm.Get("active"), "request_id": request})
		default:
			http.Error(w, "Unknown action.", 400)
			return
		}
		if err != nil {
			http.Error(w, err.Error(), http.StatusConflict)
			return
		}
		http.Redirect(w, r, "/_demo/peripherals", http.StatusSeeOther)
	case "GET", "HEAD":
		v, err := s.demoView()
		if err != nil {
			http.Error(w, "Unable to read peripheral configuration.", 500)
			return
		}
		w.Header().Set("Content-Type", "text/html; charset=utf-8")
		if r.Method == "GET" {
			_ = demoPage.Execute(w, v)
		}
	default:
		w.Header().Set("Allow", "GET, HEAD, POST")
		http.Error(w, "Method not allowed.", 405)
	}
}

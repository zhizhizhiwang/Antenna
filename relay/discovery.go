package main

import (
	"context"
	"errors"
	"html/template"
	"net/http"
	"net/url"
	"os"
	"path/filepath"
	"sort"
	"strings"

	"github.com/modelcontextprotocol/go-sdk/mcp"
)

var originPage = template.Must(template.New("landing").Parse(`<!doctype html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>Antenna Relay</title></head>
<body><main><h1>Antenna Relay</h1><p>Connect an MCP client using Streamable HTTP at <code>{{.}}/mcp</code> and your agent bearer token.</p>
<p>Call <code>list_devices</code> to find your board, then <code>inspect_device</code> for its confirmed wiring, running application and skill references.</p></main></body></html>`))

func (s *Service) landing(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Content-Type", "text/html; charset=utf-8")
	w.Header().Set("Content-Security-Policy", "default-src 'none'; frame-ancestors 'none'; base-uri 'none'")
	w.Header().Set("X-Content-Type-Options", "nosniff")
	if r.Method == "GET" {
		_ = originPage.Execute(w, s.cfg.BaseURL)
	}
}

func (s *Service) listDevices() (Object, error) {
	id := s.cfg.DeviceID
	s.mu.Lock()
	defer s.mu.Unlock()
	board := Object{"device_id": id, "online": s.peers[id] != nil, "inventory_known": false}
	snap, err := s.snapshot(id)
	if err == nil {
		board["inventory_known"] = true
		for _, key := range []string{"boot_id", "board_profile", "target", "inventory_revision", "last_seen"} {
			board[key] = snap[key]
		}
	} else {
		var d *DeviceError
		if !errors.As(err, &d) || d.Code != "DEVICE_NOT_FOUND" {
			return nil, err
		}
	}
	return Object{"devices": []Object{board}}, nil
}

func (s *Service) skillIDs() ([]string, error) {
	paths, err := filepath.Glob(filepath.Join(s.cfg.SkillsDir, "*", "*", "SKILL.md"))
	if err != nil {
		return nil, err
	}
	ids := []string{}
	for _, p := range paths {
		id, err := filepath.Rel(s.cfg.SkillsDir, filepath.Dir(p))
		if err != nil {
			return nil, err
		}
		if id = filepath.ToSlash(id); skillPattern.MatchString(id) {
			ids = append(ids, id)
		}
	}
	sort.Strings(ids)
	return ids, nil
}

func (s *Service) listSkills() (Object, error) {
	ids, err := s.skillIDs()
	if err != nil {
		return nil, err
	}
	skills := make([]Object, 0, len(ids))
	for _, id := range ids {
		body, err := os.ReadFile(filepath.Join(s.cfg.SkillsDir, filepath.FromSlash(id), "SKILL.md"))
		if err != nil {
			return nil, err
		}
		header, _, _ := strings.Cut(string(body), "\n")
		skills = append(skills, Object{"skill_id": id, "title": strings.TrimSpace(strings.TrimPrefix(header, "#")), "uri": "antenna://skills/" + id})
	}
	return Object{"skills": skills}, nil
}

func (s *Service) addResources(server *mcp.Server) {
	add := func(uri, name string, read func() (Object, error)) {
		server.AddResource(&mcp.Resource{URI: uri, Name: name, MIMEType: "application/json"}, func(context.Context, *mcp.ReadResourceRequest) (*mcp.ReadResourceResult, error) {
			o, err := read()
			if err != nil {
				return nil, err
			}
			return &mcp.ReadResourceResult{Contents: []*mcp.ResourceContents{{URI: uri, MIMEType: "application/json", Text: objectJSON(o)}}}, nil
		})
	}
	add("antenna://devices/"+url.PathEscape(s.cfg.DeviceID), s.cfg.DeviceID, func() (Object, error) {
		return s.inspect(s.cfg.DeviceID)
	})
	ids, _ := s.skillIDs()
	for _, id := range ids {
		add("antenna://skills/"+id, id, func() (Object, error) { return s.readSkill(id, false) })
	}
}

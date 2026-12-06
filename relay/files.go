package main

import (
	"crypto/sha256"
	"database/sql"
	"debug/elf"
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net/http"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"time"
)

var shaPattern = regexp.MustCompile("^[a-f0-9]{64}$")
var outputPattern = regexp.MustCompile("^out-[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}$")
var skillPattern = regexp.MustCompile("^[a-z0-9_-]+/[a-zA-Z0-9_.-]+@[a-zA-Z0-9_.-]+$")

// The S3 v3 build adds native drivers to the v2 import table and keeps its ABI.
func checkELFCompatibility(board, artifact Object) error {
	for _, key := range []string{"target", "host_abi", "build_profile"} {
		value := asString(artifact[key])
		if value != "" && value == asString(board[key]) {
			continue
		}
		if key == "build_profile" && board["target"] == "esp32s3" && board["host_abi"] == "antenna-host@2" &&
			board[key] == "antenna-s3-build@3" && value == "antenna-s3-build@2" {
			continue
		}
		return problem("INCOMPATIBLE_ELF", "incompatible "+key)
	}
	return nil
}

func (s *Service) prepare(a Object) (Object, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	id := asString(a["device_id"])
	snap, err := s.snapshot(id)
	if err != nil {
		return nil, err
	}
	size := intValue(a["size_bytes"])
	lim := intValue(asObject(snap["limits"])["max_blob_bytes"])
	if size < 0 || size > maxObject || size > lim {
		return nil, problem("SIZE_LIMIT", "object exceeds negotiated capacity")
	}
	if !shaPattern.MatchString(asString(a["sha256"])) {
		return nil, problem("BAD_DIGEST", "expected lowercase SHA-256 in hexadecimal")
	}
	kind := asString(a["kind"])
	prefix := "in-"
	if kind == "elf" {
		prefix = "art-"
		if err := checkELFCompatibility(snap, a); err != nil {
			return nil, err
		}
	} else if kind == "input" {
		if dep := asString(a["deployment_id"]); dep == "" || dep != activeID(snap) {
			return nil, problem("STALE_DEPLOYMENT", "input requires the current deployment")
		}
		if err := s.checkLiveActivation(id, snap); err != nil {
			return nil, err
		}
	} else {
		return nil, problem("BAD_KIND", "unknown upload kind")
	}
	id = "up-" + newID()
	credential := token()
	expires := time.Now().Add(ticketTTL)
	_, err = s.db.Exec("INSERT INTO uploads(id,secret,expires,args,object_id) VALUES(?,?,?,?,?)", id, digest(credential), expires.Unix(), objectJSON(a), prefix+newID())
	return Object{"upload_id": id, "put_url": s.cfg.BaseURL + "/v1/uploads/" + id, "upload_token": credential, "expires_at": iso(expires)}, err
}

func validateELF(path string, spec Object) error {
	f, err := elf.Open(path)
	if err != nil {
		return fmt.Errorf("invalid ELF header: %w", err)
	}
	defer f.Close()
	if f.Class != elf.ELFCLASS32 || f.Data != elf.ELFDATA2LSB || f.Machine != elf.EM_XTENSA || f.Type != elf.ET_DYN || f.Entry == 0 {
		return errors.New("expected an ESP32-S3 little-endian Xtensa ELF32 dynamic module with a valid entry point")
	}
	sec := f.Section(".antenna")
	if sec == nil || sec.Size > 256 || sec.Flags&elf.SHF_COMPRESSED != 0 {
		return errors.New("missing or invalid .antenna compatibility section")
	}
	b, err := sec.Data()
	if err != nil {
		return err
	}
	marker := asString(spec["host_abi"]) + "\x00" + asString(spec["build_profile"]) + "\x00" + asString(spec["target"]) + "\x00"
	if !strings.HasPrefix(string(b), marker) || strings.Trim(string(b[len(marker):]), "\x00") != "" {
		return errors.New(".antenna compatibility signature does not match upload declaration")
	}
	return nil
}

// The caller removes the temporary file or publishes it under its immutable ID.
func (s *Service) stageObject(r io.Reader, size int64, sha string) (string, error) {
	if size < 0 || size > maxObject {
		return "", errors.New("object size out of range")
	}
	f, err := os.CreateTemp(filepath.Join(s.cfg.DataDir, "objects"), ".incoming-*")
	if err != nil {
		return "", err
	}
	path := f.Name()
	good := false
	defer func() {
		_ = f.Close()
		if !good {
			_ = os.Remove(path)
		}
	}()
	hash := sha256.New()
	n, err := io.Copy(io.MultiWriter(f, hash), io.LimitReader(r, size+1))
	if err != nil {
		return "", err
	}
	if n != size || hex.EncodeToString(hash.Sum(nil)) != sha {
		return "", errors.New("object length or SHA-256 mismatch")
	}
	if err = f.Sync(); err != nil {
		return "", err
	}
	if err = f.Close(); err != nil {
		return "", err
	}
	good = true
	return path, nil
}

// Caller serializes publication so identical ticket retries yield the same object.
func (s *Service) publish(id, path string, spec Object) error {
	var previous string
	err := s.db.QueryRow("SELECT meta FROM objects WHERE id=?", id).Scan(&previous)
	spec["id"] = id
	meta := objectJSON(spec)
	if err == nil {
		if previous != meta {
			return errors.New("object ID conflict")
		}
		return nil
	}
	if !errors.Is(err, sql.ErrNoRows) {
		return err
	}
	dest := s.objectPath(id)
	if err = os.Rename(path, dest); err != nil {
		return err
	}
	_, err = s.db.Exec("INSERT INTO objects(id,device,dep,kind,meta) VALUES(?,?,?,?,?)", id, asString(spec["device_id"]), asString(spec["deployment_id"]), asString(spec["kind"]), meta)
	if err != nil {
		_ = os.Remove(dest)
	}
	return err
}

func (s *Service) putUpload(w http.ResponseWriter, r *http.Request) {
	var hash, spec, id string
	var expires int64
	if err := s.db.QueryRow("SELECT secret,expires,args,object_id FROM uploads WHERE id=?", r.PathValue("id")).Scan(&hash, &expires, &spec, &id); err != nil || !equal(hash, digest(bearer(r))) {
		httpProblem(w, 401, "invalid upload credential")
		return
	}
	if time.Now().Unix() >= expires {
		httpProblem(w, 410, "upload ticket expired")
		return
	}
	a := parseObject(spec)
	size := intValue(a["size_bytes"])
	if r.ContentLength > maxObject {
		httpProblem(w, 413, "object too large")
		return
	}
	if r.ContentLength >= 0 && r.ContentLength != size {
		httpProblem(w, 422, "declared size differs")
		return
	}
	path, err := s.stageObject(r.Body, size, asString(a["sha256"]))
	if err != nil {
		httpProblem(w, 422, err.Error())
		return
	}
	defer os.Remove(path)
	field := "input_id"
	if a["kind"] == "elf" {
		field = "artifact_id"
		if err = validateELF(path, a); err != nil {
			httpProblem(w, 422, err.Error())
			return
		}
	}
	s.mu.Lock()
	err = s.publish(id, path, a)
	s.mu.Unlock()
	if err != nil {
		httpProblem(w, 500, "cannot commit object")
		return
	}
	httpJSON(w, 201, Object{"kind": a["kind"], "state": "ready", field: id})
}

func (s *Service) saveOutput(deviceID, deploymentID, suppliedID, mediaType, expectedSHA string, reader io.Reader, size int64) (string, error) {
	if deviceID != s.cfg.DeviceID || deploymentID == "" || !outputPattern.MatchString(suppliedID) || !shaPattern.MatchString(expectedSHA) || mediaType == "" {
		return "", errors.New("invalid output declaration")
	}
	var count int
	if err := s.db.QueryRow("SELECT EXISTS(SELECT 1 FROM owned_deployments WHERE device=? AND dep=?)", deviceID, deploymentID).Scan(&count); err != nil || count != 1 {
		return "", errors.New("unknown output deployment")
	}
	path, err := s.stageObject(reader, size, expectedSHA)
	if err != nil {
		return "", err
	}
	defer os.Remove(path)
	s.mu.Lock()
	defer s.mu.Unlock()
	err = s.publish(suppliedID, path, Object{"kind": "output", "device_id": deviceID, "deployment_id": deploymentID, "media_type": mediaType, "size_bytes": size, "sha256": expectedSHA})
	return suppliedID, err
}

func (s *Service) fileTicket(path, media, name string) (Object, error) {
	id := "file-" + newID()
	secret := token()
	expires := time.Now().Add(ticketTTL)
	_, err := s.db.Exec("INSERT INTO downloads(id,secret,expires,path,media,name) VALUES(?,?,?,?,?,?)", id, digest(secret), expires.Unix(), path, media, name)
	return Object{"url": s.cfg.BaseURL + "/v1/files/" + id, "download_token": secret, "expires_at": iso(expires), "name": name, "media_type": media}, err
}
func (s *Service) getFile(w http.ResponseWriter, r *http.Request) {
	var hash, path, media, name string
	var expires int64
	if err := s.db.QueryRow("SELECT secret,expires,path,media,name FROM downloads WHERE id=?", r.PathValue("id")).Scan(&hash, &expires, &path, &media, &name); err != nil || !equal(hash, digest(bearer(r))) {
		httpProblem(w, 401, "invalid download credential")
		return
	}
	if time.Now().Unix() >= expires {
		httpProblem(w, 410, "download ticket expired")
		return
	}
	f, err := os.Open(path)
	if err != nil {
		httpProblem(w, 404, "file unavailable")
		return
	}
	defer f.Close()
	w.Header().Set("Content-Type", media)
	w.Header().Set("Cache-Control", "private, no-store")
	http.ServeContent(w, r, name, time.Time{}, f)
}
func (s *Service) skill(id string) (Object, error) {
	return s.readSkill(id, true)
}
func (s *Service) readSkill(id string, tickets bool) (Object, error) {
	if !skillPattern.MatchString(id) {
		return nil, problem("SKILL_NOT_FOUND", "unknown skill")
	}
	dir, err := os.OpenRoot(filepath.Join(s.cfg.SkillsDir, filepath.FromSlash(id)))
	if err != nil {
		return nil, problem("SKILL_NOT_FOUND", "skill unavailable")
	}
	defer dir.Close()
	body, err := dir.ReadFile("SKILL.md")
	if err != nil {
		return nil, problem("SKILL_NOT_FOUND", "skill body unavailable")
	}
	var attachments []struct {
		Name, Path string
		MediaType  string `json:"media_type"`
	}
	b, err := dir.ReadFile("attachments.json")
	if err != nil && !errors.Is(err, os.ErrNotExist) {
		return nil, err
	}
	if err == nil {
		if err = json.Unmarshal(b, &attachments); err != nil {
			return nil, err
		}
	}
	files := []Object{}
	for _, a := range attachments {
		f, err := dir.Open(a.Path)
		if err != nil {
			return nil, err
		}
		h := sha256.New()
		n, err := io.Copy(h, f)
		f.Close()
		if err != nil {
			return nil, err
		}
		path, err := filepath.Abs(filepath.Join(dir.Name(), a.Path))
		if err != nil {
			return nil, err
		}
		t := Object{"name": a.Name, "media_type": a.MediaType}
		if tickets {
			t, err = s.fileTicket(path, a.MediaType, a.Name)
			if err != nil {
				return nil, err
			}
		}
		t["sha256"] = hex.EncodeToString(h.Sum(nil))
		t["size_bytes"] = n
		files = append(files, t)
	}
	return Object{"skill_id": id, "body": string(body), "attachments": files}, nil
}
func (s *Service) readOutput(id string) (Object, error) {
	o, err := s.object(id)
	if err != nil || o["kind"] != "output" {
		return nil, problem("OUTPUT_NOT_FOUND", "output unavailable")
	}
	path := asString(o["path"])
	delete(o, "path")
	o["output_id"] = id
	if intValue(o["size_bytes"]) > 64<<10 {
		ref, err := s.fileTicket(path, asString(o["media_type"]), id)
		if err != nil {
			return nil, err
		}
		o["download"] = ref
		return o, nil
	}
	b, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	media := strings.Split(asString(o["media_type"]), ";")[0]
	switch {
	case media == "application/json" && json.Valid(b):
		var v any
		_ = json.Unmarshal(b, &v)
		o["value"] = v
	case strings.HasPrefix(media, "text/"):
		o["text"] = string(b)
	default:
		o["base64"] = base64.StdEncoding.EncodeToString(b)
	}
	return o, nil
}

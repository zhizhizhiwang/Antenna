package main

import (
	"context"
	"database/sql"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log"
	"time"

	"github.com/google/jsonschema-go/jsonschema"
)

func list(v any) []any { a, _ := v.([]any); return a }
func activeID(snap Object) string {
	return asString(asObject(snap["active_deployment"])["deployment_id"])
}
func caps(snap Object, kind string) []any {
	active := asObject(snap["active_deployment"])
	if a := list(active[kind]); a != nil {
		return a
	}
	return list(snap[kind])
}
func named(items []any, name string) Object {
	for _, v := range items {
		if o := asObject(v); asString(o["name"]) == name {
			return o
		}
	}
	return nil
}
func resolveSchema(in any) (*jsonschema.Resolved, error) {
	b, err := json.Marshal(in)
	if err != nil {
		return nil, err
	}
	var schema jsonschema.Schema
	if err = json.Unmarshal(b, &schema); err != nil {
		return nil, err
	}
	return schema.Resolve(nil)
}
func validateSchema(in, value any) error {
	rs, err := resolveSchema(in)
	if err != nil {
		return err
	}
	return rs.Validate(value)
}
func validateHello(device string, h Object) error {
	source := asString(h["identity_source"])
	if asString(h["device_id"]) != device || intValue(h["v"]) != 1 || asString(h["target"]) != "esp32s3" || (source != "static_config" && source != "demo_config") || intValue(h["inventory_revision"]) < 0 {
		return errors.New("invalid device identity, version or inventory revision")
	}
	for _, k := range []string{"boot_id", "board_profile", "build_profile", "host_abi"} {
		if asString(h[k]) == "" {
			return fmt.Errorf("missing %s", k)
		}
	}
	if !skillPattern.MatchString(asString(asObject(h["skill_ids"])["platform"])) {
		return errors.New("missing platform skill")
	}
	limits := asObject(h["limits"])
	if intValue(limits["max_blob_bytes"]) <= 0 || intValue(limits["max_chunk_bytes"]) <= 0 {
		return errors.New("invalid transfer limits")
	}
	peripherals := list(h["peripherals"])
	if peripherals == nil {
		return errors.New("missing peripherals array")
	}
	seen := map[string]bool{}
	for _, v := range peripherals {
		p := asObject(v)
		id := asString(p["instance_id"])
		if id == "" || seen[id] || asString(p["slot"]) == "" || asString(p["model_id"]) == "" || asString(p["hw_revision"]) == "" || !skillPattern.MatchString(asString(p["skill_id"])) {
			return errors.New("invalid or duplicate peripheral")
		}
		seen[id] = true
		binding := asObject(p["binding"])
		signals := asObject(binding["signals"])
		if asString(binding["kind"]) == "" || len(signals) == 0 {
			return errors.New("invalid peripheral binding")
		}
		for name, sig := range signals {
			gpio := intValue(asObject(sig)["gpio"])
			if name == "" || gpio < 0 || gpio > 48 {
				return errors.New("invalid GPIO signal")
			}
		}
		if a, ok := binding["address"]; ok && (intValue(a) < 0 || intValue(a) > 127) {
			return errors.New("invalid peripheral address")
		}
	}
	if err := validateInventorySupport(h); err != nil {
		return err
	}
	if _, ok := h["active_deployment"]; !ok {
		return errors.New("missing active_deployment")
	}
	if h["active_deployment"] != nil {
		return validateCaps(h)
	}
	return nil
}
func validateCaps(snap Object) error {
	if activeID(snap) == "" {
		return errors.New("missing active deployment ID")
	}
	for _, k := range []string{"operations", "channels"} {
		seen := map[string]bool{}
		for _, v := range caps(snap, k) {
			o := asObject(v)
			name := asString(o["name"])
			if name == "" || seen[name] {
				return fmt.Errorf("invalid %s name", k)
			}
			seen[name] = true
			if k == "operations" {
				if o["input_schema"] == nil {
					return errors.New("missing operation input_schema")
				}
				if _, err := resolveSchema(o["input_schema"]); err != nil {
					return err
				}
				if schema := o["output_schema"]; schema != nil {
					if _, err := resolveSchema(schema); err != nil {
						return err
					}
				}
			} else {
				dir := asString(o["direction"])
				if (dir != "in" && dir != "out" && dir != "duplex") || intValue(o["max_frame_bytes"]) < 1 {
					return errors.New("invalid channel direction or frame limit")
				}
			}
		}
	}
	return nil
}

func (s *Service) attach(id string, p DevicePeer, h Object) error {
	if id != s.cfg.DeviceID {
		return errors.New("device not bound")
	}
	if err := validateHello(id, h); err != nil {
		return err
	}
	s.mu.Lock()
	if s.closing {
		s.mu.Unlock()
		return errors.New("relay is stopping")
	}
	old := s.peers[id]
	tx, err := s.db.Begin()
	if err == nil {
		defer tx.Rollback()
		_, err = tx.Exec("UPDATE jobs SET state='unknown',stage='disconnected' WHERE device=? AND state='running' AND stage!='awaiting_boot'", id)
		if err == nil {
			err = s.writeSnapshotTx(tx, id, h)
		}
		if err == nil {
			err = seedInventory(tx, id, h)
		}
		if err == nil {
			err = bindRestoredActivation(tx, id, h)
		}
		if err == nil {
			err = reconcileControls(tx, id, h)
		}
		if dep := activeID(h); err == nil && dep != "" {
			_, err = tx.Exec("UPDATE jobs SET state='succeeded',stage='completed',result=?,error=NULL WHERE device=? AND kind='deploy' AND dep=? AND state='unknown'", objectJSON(Object{"active_deployment": h["active_deployment"], "deployment_id": dep}), id, dep)
		}
		if err == nil {
			err = tx.Commit()
		}
	}
	if err == nil {
		s.peers[id] = p
	}
	stale := []string{}
	if err == nil && old != nil {
		stale = s.takeChannelsLocked(id, "", old)
	}
	s.mu.Unlock()
	if err != nil {
		return err
	}
	if old != nil && old != p {
		if c, ok := old.(io.Closer); ok {
			_ = c.Close()
		}
		for _, cid := range stale {
			old.CloseChannel(cid)
		}
	}
	s.notify()
	return nil
}
func (s *Service) detach(id string, p DevicePeer) {
	s.mu.Lock()
	if s.peers[id] != p {
		s.mu.Unlock()
		return
	}
	delete(s.peers, id)
	stale := s.takeChannelsLocked(id, "", p)
	_, err := s.db.Exec("UPDATE jobs SET state='unknown',stage='disconnected' WHERE device=? AND state='running' AND stage!='awaiting_boot'", id)
	s.mu.Unlock()
	for _, cid := range stale {
		p.CloseChannel(cid)
	}
	if err != nil {
		log.Printf("could not persist disconnect for %s: %v", id, err)
	}
}
func (s *Service) setStage(id, stage string) {
	_, _ = s.db.Exec("UPDATE jobs SET stage=? WHERE id=? AND state='running'", stage, id)
}

func (s *Service) validateJob(kind string, a, snap Object) (Object, error) {
	active := activeID(snap)
	payload := parseObject(objectJSON(a))
	if kind == "deploy" || kind == "rollback_module" {
		if supports(snap, "inventory.apply") {
			policy, err := s.policy(s.cfg.DeviceID)
			if err != nil {
				return nil, err
			}
			if !policy.applied(snap) {
				return nil, problem("INVENTORY_PENDING", "wait for the board to confirm its peripheral selection")
			}
		}
	}
	if _, ok := controlTypes[kind]; ok {
		return payload, validateControl(kind, a, snap)
	}
	if kind == "deploy" {
		if asString(a["expected_active"]) != active {
			return nil, problem("STALE_DEPLOYMENT", "active deployment changed")
		}
		if intValue(a["inventory_revision"]) != intValue(snap["inventory_revision"]) {
			return nil, problem("INVENTORY_CHANGED", "device wiring has changed")
		}
		artifact, err := s.object(asString(a["artifact_id"]))
		if err != nil || artifact["kind"] != "elf" {
			return nil, problem("OBJECT_NOT_FOUND", "ELF artifact unavailable")
		}
		if intValue(artifact["size_bytes"]) > intValue(asObject(snap["limits"])["max_blob_bytes"]) {
			return nil, problem("SIZE_LIMIT", "ELF exceeds the current device limit")
		}
		if err := checkELFCompatibility(snap, artifact); err != nil {
			return nil, err
		}
		payload["artifact"] = artifact
	} else {
		dep := asString(a["deployment_id"])
		if dep == "" || dep != active {
			return nil, problem("STALE_DEPLOYMENT", "deployment is no longer active")
		}
		if err := s.checkLiveActivation(s.cfg.DeviceID, snap); err != nil {
			return nil, err
		}
		op := named(caps(snap, "operations"), asString(a["operation"]))
		if op == nil {
			return nil, problem("OPERATION_NOT_FOUND", "operation not advertised")
		}
		if err := validateSchema(op["input_schema"], a["arguments"]); err != nil {
			return nil, problem("INVALID_ARGUMENTS", err.Error())
		}
		inputs := []Object{}
		inputIDs := list(a["input_ids"])
		limits := asObject(snap["limits"])
		if limit := intValue(limits["max_inputs"]); limit >= 0 && int64(len(inputIDs)) > limit {
			return nil, problem("SIZE_LIMIT", "too many inputs for the device")
		}
		for _, v := range inputIDs {
			o, err := s.object(asString(v))
			if err != nil || o["kind"] != "input" || o["deployment_id"] != dep {
				return nil, problem("INPUT_NOT_FOUND", "input unavailable for this deployment")
			}
			if intValue(o["size_bytes"]) > intValue(limits["max_blob_bytes"]) {
				return nil, problem("SIZE_LIMIT", "input exceeds the current device limit")
			}
			inputs = append(inputs, o)
		}
		payload["inputs"] = inputs
	}
	return payload, nil
}
func (s *Service) submit(kind string, a Object) (Object, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	device, rid := asString(a["device_id"]), asString(a["request_id"])
	wire := objectJSON(a)
	var id, dep, oldKind, oldArgs string
	err := s.db.QueryRow("SELECT id,dep,kind,args FROM jobs WHERE device=? AND request=?", device, rid).Scan(&id, &dep, &oldKind, &oldArgs)
	if err == nil {
		if oldKind != kind || oldArgs != wire {
			return nil, problem("REQUEST_ID_CONFLICT", "request ID was used with different parameters")
		}
		return jobRef(kind, id, dep), nil
	}
	if !errors.Is(err, sql.ErrNoRows) {
		return nil, err
	}
	if _, ok := controlTypes[kind]; ok && s.peers[device] == nil {
		return nil, problem("DEVICE_OFFLINE", "board must be online for this operation")
	}
	snap, err := s.snapshot(device)
	if err != nil {
		return nil, err
	}
	if _, err = s.validateJob(kind, a, snap); err != nil {
		return nil, err
	}
	dep = asString(a["deployment_id"])
	if kind == "deploy" || controlTypes[kind] != "" {
		var busy int
		if err = s.db.QueryRow("SELECT count(*) FROM jobs WHERE device=? AND kind!='invoke' AND (state IN ('queued','running') OR (kind='reboot_device' AND stage='awaiting_boot' AND state='unknown'))", device).Scan(&busy); err != nil {
			return nil, err
		}
		if busy > 0 {
			return nil, problem("DEPLOYMENT_BUSY", "another deployment is pending")
		}
		if kind == "deploy" || kind == "rollback_module" {
			dep = "dep-" + newID()
		} else {
			dep = asString(a["expected_active"])
		}
	}
	id = "job-" + newID()
	_, err = s.db.Exec("INSERT INTO jobs(id,device,request,kind,dep,args,state,stage) VALUES(?,?,?,?,?,?,'queued','queued')", id, device, rid, kind, dep, wire)
	if err != nil {
		return nil, err
	}
	s.notify()
	return jobRef(kind, id, dep), nil
}
func jobRef(kind, id, dep string) Object {
	r := Object{"job_id": id}
	if kind == "deploy" || kind == "rollback_module" {
		r["deployment_id"] = dep
	}
	return r
}
func (s *Service) job(id string) (Object, error) {
	var kind, state, stage, dep string
	var result, diag, crash sql.NullString
	var dropped int
	tx, err := s.db.Begin()
	if err != nil {
		return nil, err
	}
	defer tx.Rollback()
	err = tx.QueryRow(`SELECT j.kind,j.state,j.stage,j.dep,j.result,j.error,c.report,COALESCE(d.dropped,0)
	FROM jobs j LEFT JOIN job_crashes c ON c.job=j.id LEFT JOIN job_log_drops d ON d.job=j.id
	WHERE j.id=? AND j.device=?`, id, s.cfg.DeviceID).Scan(&kind, &state, &stage, &dep, &result, &diag, &crash, &dropped)
	if errors.Is(err, sql.ErrNoRows) {
		return nil, problem("JOB_NOT_FOUND", "job unavailable")
	}
	if err != nil {
		return nil, err
	}
	o := Object{"job_id": id, "kind": kind, "state": state, "stage": stage, "deployment_id": dep}
	if result.Valid {
		o["result"] = parseObject(result.String)
	}
	if diag.Valid {
		o["error"] = parseObject(diag.String)
	}
	logs, err := jobLogs(tx, id)
	if err != nil {
		return nil, err
	}
	o["diagnostics"] = logs
	o["diagnostics_truncated"] = dropped > 0
	o["diagnostics_dropped"] = dropped
	if crash.Valid {
		o["last_crash"] = parseObject(crash.String)
	}
	return o, tx.Commit()
}
func (s *Service) work(ctx context.Context) {
	ticker := time.NewTicker(time.Second)
	defer ticker.Stop()
	for {
		select {
		case <-ctx.Done():
			return
		case <-s.wake:
		case <-ticker.C:
		}
		if _, err := s.db.Exec("UPDATE jobs SET state='unknown',stage='reboot_unconfirmed',error=? WHERE kind='reboot_device' AND state='running' AND stage='awaiting_boot' AND json_extract(result,'$.acknowledged_at')<?", objectJSON(Object{"code": "REBOOT_UNCONFIRMED", "message": "the board acknowledged the command but no new boot was observed before timeout"}), time.Now().Add(-90*time.Second).Unix()); err != nil {
			log.Printf("reboot confirmation: %v", err)
		}
		for ctx.Err() == nil {
			more, err := s.runNext(ctx)
			if err != nil {
				log.Printf("job worker: %v", err)
				break
			}
			if !more {
				break
			}
		}
	}
}
func (s *Service) runNext(ctx context.Context) (bool, error) {
	s.mu.Lock()
	device := s.cfg.DeviceID
	p := s.peers[device]
	if p == nil {
		s.mu.Unlock()
		return false, nil
	}
	if board, ok := p.(*boardLink); ok {
		s.mu.Unlock()
		if err := s.pushInventory(board); err != nil {
			_ = board.Close()
			return false, err
		}
		s.mu.Lock()
		if s.peers[device] != p {
			s.mu.Unlock()
			return false, nil
		}
	}
	var id, kind, dep, args string
	err := s.db.QueryRow("SELECT id,kind,dep,args FROM jobs WHERE device=? AND state='queued' AND NOT EXISTS(SELECT 1 FROM jobs WHERE device=? AND state='running' AND stage='awaiting_boot') ORDER BY rowid LIMIT 1", device, device).Scan(&id, &kind, &dep, &args)
	if err != nil {
		s.mu.Unlock()
		if errors.Is(err, sql.ErrNoRows) {
			return false, nil
		}
		return false, err
	}
	snap, err := s.snapshot(device)
	var job Object
	if err == nil {
		job, err = s.validateJob(kind, parseObject(args), snap)
	}
	if err != nil {
		_, e := s.db.Exec("UPDATE jobs SET state='failed',stage='validate',error=? WHERE id=?", objectJSON(diagnostic(err)), id)
		s.mu.Unlock()
		return true, e
	}
	job["job_id"] = id
	job["kind"] = kind
	job["deployment_id"] = dep
	_, err = s.db.Exec("UPDATE jobs SET state='running',stage='dispatch' WHERE id=?", id)
	s.mu.Unlock()
	if err != nil {
		return false, err
	}
	call, cancel := context.WithTimeout(ctx, 90*time.Second)
	result, runErr := p.RunJob(call, job)
	cancel()
	err = s.finish(device, id, kind, dep, p, snap, job, result, runErr)
	if err != nil {
		// The next hello reconciles a board reply we could not commit.
		if closer, ok := p.(io.Closer); ok {
			_ = closer.Close()
		}
		s.detach(device, p)
	}
	return true, err
}
func diagnostic(err error) Object {
	var d *DeviceError
	if errors.As(err, &d) {
		return Object{"code": d.Code, "message": d.Message}
	}
	return Object{"code": "DEVICE_ERROR", "message": err.Error()}
}
func (s *Service) finish(device, id, kind, dep string, p DevicePeer, snap, job, result Object, runErr error) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.peers[device] != p {
		return nil
	} // A disconnect or a newer hello already reconciled this job.
	// Status and inventory acknowledgments may have arrived while the job was executing.
	if kind != "invoke" {
		latest, err := s.snapshot(device)
		if err != nil {
			return err
		}
		snap = latest
	}
	state, stage := "succeeded", "completed"
	updateActive := false
	order := intValue(result["_wire_order"])
	delete(result, "_wire_order")
	if runErr == nil && kind == "reboot_device" {
		return nil // The reader persisted the ACK. A new hello confirms completion.
	}
	if runErr == nil && kind == "deploy" {
		a := asObject(result["active_deployment"])
		if a == nil && asString(result["deployment_id"]) == dep && supports(snap, "module.stop") {
			snap["active_deployment"] = nil
			delete(snap, "operations")
			delete(snap, "channels")
			updateActive = true
		} else if asString(a["deployment_id"]) != dep {
			runErr = problem("UNKNOWN", "invalid deployment acknowledgement")
		} else {
			a["artifact_id"] = job["artifact_id"]
			a["sha256"] = asObject(job["artifact"])["sha256"]
			snap["active_deployment"] = a
			delete(snap, "operations")
			delete(snap, "channels")
			if err := validateCaps(snap); err != nil {
				runErr = problem("UNKNOWN", err.Error())
			} else {
				updateActive = true
			}
		}
	} else if runErr == nil && (kind == "stop_module" || kind == "rollback_module") {
		active, ok := result["active_deployment"]
		if !ok || (kind == "stop_module" && active != nil) || (kind == "rollback_module" && asString(asObject(active)["deployment_id"]) != dep) {
			runErr = problem("UNKNOWN", "invalid lifecycle acknowledgement")
		} else {
			snap["active_deployment"] = active
			delete(snap, "operations")
			delete(snap, "channels")
			if active != nil {
				if err := validateCaps(snap); err != nil {
					runErr = problem("UNKNOWN", err.Error())
				}
			}
			updateActive = runErr == nil
		}
	} else if runErr == nil {
		op := named(caps(snap, "operations"), asString(job["operation"]))
		if schema := op["output_schema"]; schema != nil {
			if err := validateSchema(schema, result["value"]); err != nil {
				runErr = problem("INVALID_RESULT", err.Error())
			}
		}
		if runErr == nil {
			runErr = s.checkOutputs(device, dep, result["output_ids"])
		}
	}
	var output, diag any
	if runErr == nil {
		if board, ok := p.(*boardLink); ok && order > 0 && board.lastStatus > order {
			// A later board notification already committed its state (e.g. a clean finish).
			updateActive = false
		}
		if updateActive {
			for _, key := range []string{"previous_deployment", "persistence", "last_crash", "last_control"} {
				if v, ok := result[key]; ok {
					snap[key] = v
				}
			}
		}
		result["deployment_id"] = dep
		output = objectJSON(result)
	} else {
		state, stage = "failed", "execute"
		var d *DeviceError
		if !errors.As(runErr, &d) || d.Code == "UNKNOWN" {
			state, stage = "unknown", "disconnected"
		}
		if d != nil && d.Stage != "" {
			stage = d.Stage
		}
		if (kind == "deploy" || controlTypes[kind] != "") && d != nil && d.ActiveKnown {
			snap["active_deployment"] = d.Active
			delete(snap, "operations")
			delete(snap, "channels")
			for k, v := range d.State {
				snap[k] = v
			}
			updateActive = true
			if board, ok := p.(*boardLink); ok && d.Order > 0 && board.lastStatus > d.Order {
				updateActive = false
			}
		}
		diag = objectJSON(diagnostic(runErr))
	}
	tx, err := s.db.Begin()
	if err != nil {
		return err
	}
	defer tx.Rollback()
	if _, err = tx.Exec("UPDATE jobs SET state=?,stage=?,result=?,error=? WHERE id=? AND state='running' AND stage!='awaiting_boot'", state, stage, output, diag, id); err != nil {
		return err
	}
	if updateActive {
		if err = s.writeSnapshotTx(tx, device, snap); err != nil {
			return err
		}
		if err = bindRestoredActivation(tx, device, snap); err != nil {
			return err
		}
	}
	if err = tx.Commit(); err != nil {
		return err
	}
	if state == "unknown" {
		// A live socket can time out after the board performed the operation.
		// Require a fresh hello before dispatching another queued request.
		delete(s.peers, device)
		toClose := s.takeChannelsLocked(device, "", p)
		go func() {
			if closer, ok := p.(io.Closer); ok {
				_ = closer.Close()
			}
			for _, id := range toClose {
				p.CloseChannel(id)
			}
		}()
		return nil
	}
	if updateActive {
		for cid, ch := range s.channels {
			if ch.device == device && ch.deployment != activeID(snap) {
				delete(s.channels, cid)
				go ch.peer.CloseChannel(cid)
			}
		}
	}
	return nil
}
func (s *Service) checkOutputs(device, dep string, raw any) error {
	if raw == nil {
		return nil
	}
	// The device transport and wire decoder can produce []string or []any.
	var ids []string
	if err := json.Unmarshal([]byte(objectJSON(raw)), &ids); err != nil {
		return problem("INVALID_OUTPUT", "output_ids must be an array of strings")
	}
	for _, id := range ids {
		o, err := s.object(id)
		if err != nil || o["kind"] != "output" || o["device_id"] != device || o["deployment_id"] != dep {
			return problem("INVALID_OUTPUT", "unavailable output reference")
		}
	}
	return nil
}

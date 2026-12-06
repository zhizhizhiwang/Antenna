package main

import (
	"context"
	"database/sql"
	"errors"
	"time"
)

var controlTypes = map[string]string{
	"stop_module": "module.stop", "reboot_device": "device.reboot", "rollback_module": "module.rollback",
}

func validateControl(kind string, a, snap Object) error {
	if n := len(asString(a["request_id"])); n == 0 || n > 95 {
		return problem("INVALID_ARGUMENTS", "request_id must contain 1 to 95 bytes")
	}
	if !supports(snap, controlTypes[kind]) {
		return problem("UNSUPPORTED_FIRMWARE", "the board does not advertise this operation")
	}
	if a["expected_boot_id"] != snap["boot_id"] {
		return problem("STALE_BOOT", "the board has restarted; inspect it again")
	}
	if asString(a["expected_active"]) != activeID(snap) {
		return problem("STALE_DEPLOYMENT", "the active deployment changed")
	}
	if kind == "rollback_module" {
		previous := asString(asObject(snap["previous_deployment"])["deployment_id"])
		if previous == "" || previous != asString(a["expected_previous"]) {
			return problem("STALE_DEPLOYMENT", "the previous healthy deployment is unavailable or changed")
		}
	}
	if kind == "stop_module" && activeID(snap) == "" {
		return problem("NO_ACTIVE_MODULE", "the board has no running module")
	}
	return nil
}

func (p *boardLink) runControl(ctx context.Context, job Object) (Object, error) {
	kind := asString(job["kind"])
	id := asString(job["job_id"])
	cmd := Object{"type": controlTypes[kind]}
	for _, k := range []string{"job_id", "request_id", "expected_active", "expected_boot_id", "expected_previous", "deployment_id"} {
		if v, ok := job[k]; ok {
			cmd[k] = v
		}
	}
	q, stop := p.listen(id)
	defer stop()
	if err := p.send(cmd); err != nil {
		return nil, &DeviceError{Code: "UNKNOWN", Stage: "disconnected", Message: "connection lost while sending control"}
	}
	result, err := p.wait(ctx, q, "module.result")
	if err != nil {
		return nil, err
	}
	delete(result, "v")
	delete(result, "type")
	return result, nil
}

// Record the acknowledgment in the reader before a device that is rebooting can close the socket.
func (s *Service) acknowledgeReboot(p *boardLink, m Object) error {
	if m["ok"] != true {
		return nil
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.peers[p.device] != p {
		return nil
	}
	_, err := s.db.Exec("UPDATE jobs SET stage='awaiting_boot',result=? WHERE id=? AND device=? AND kind='reboot_device' AND state='running'", objectJSON(Object{"acknowledged": true, "acknowledged_at": time.Now().Unix()}), asString(m["job_id"]), p.device)
	return err
}

func reconcileControls(tx *sql.Tx, device string, hello Object) error {
	boot, active := hello["boot_id"], activeID(hello)
	result := objectJSON(Object{"boot_id": boot, "active_deployment": hello["active_deployment"], "previous_deployment": hello["previous_deployment"]})
	_, err := tx.Exec(`UPDATE jobs SET state='succeeded',stage='completed',result=?,error=NULL WHERE device=? AND state IN ('running','unknown')
		AND ((kind='reboot_device' AND stage='awaiting_boot' AND json_extract(args,'$.expected_boot_id')!=?)
		OR (kind='rollback_module' AND dep=? AND json_extract(args,'$.expected_boot_id')=?))`, result, device, boot, active, boot)
	if err != nil {
		return err
	}
	ack := asObject(hello["last_control"])
	if ack["operation"] == "module.stop" && ack["ok"] == true {
		_, err = tx.Exec("UPDATE jobs SET state='succeeded',stage='completed',result=?,error=NULL WHERE device=? AND kind='stop_module' AND id=? AND request=? AND state='unknown'", result, device, asString(ack["job_id"]), asString(ack["request_id"]))
	}
	if ack["operation"] == "device.reboot" && ack["ok"] == true {
		from := asString(ack["from_boot_id"])
		if from != "" && from != asString(boot) {
			// esp_restart can close WSS before module.result reaches the reader.
			// The board carries the accepted request through the reset and returns
			// it in the next hello. A general change of boot ID alone is ambiguous.
			proof := objectJSON(Object{"boot_id": boot, "from_boot_id": from, "active_deployment": hello["active_deployment"], "previous_deployment": hello["previous_deployment"], "confirmation": "device_receipt"})
			_, err = tx.Exec(`UPDATE jobs SET state='succeeded',stage='completed',result=?,error=NULL
				WHERE device=? AND kind='reboot_device' AND id=? AND request=?
				AND json_extract(args,'$.expected_boot_id')=? AND state IN ('running','unknown')`, proof, device, asString(ack["job_id"]), asString(ack["request_id"]), from)
		}
	}
	if err != nil {
		return err
	}
	return attachCrash(tx, device, asObject(hello["last_crash"]))
}

func attachCrash(tx *sql.Tx, device string, report Object) error {
	job := asString(report["job_id"])
	if job == "" {
		dep := asString(report["deployment_id"])
		if dep == "" {
			return nil
		}
		// An autonomously restored module has no live request ID. Its deployment
		// still names the activation whose artifact and retained debug ELF match.
		err := tx.QueryRow(`SELECT id FROM jobs WHERE device=? AND dep=? AND kind IN ('deploy','rollback_module') AND state='succeeded'
			UNION ALL SELECT origin_job FROM restored_activations WHERE device=? AND dep=? LIMIT 1`, device, dep, device, dep).Scan(&job)
		if errors.Is(err, sql.ErrNoRows) {
			return nil
		}
		if err != nil {
			return err
		}
	}
	body := objectJSON(report)
	if len(body) > 16<<10 {
		return errors.New("last_crash exceeds its diagnostic budget")
	}
	_, err := tx.Exec("INSERT INTO job_crashes(job,report) SELECT id,? FROM jobs WHERE device=? AND id=? ON CONFLICT(job) DO UPDATE SET report=excluded.report", body, device, job)
	if err != nil {
		return err
	}
	_, err = tx.Exec("UPDATE jobs SET state='failed',stage='crash',error=? WHERE device=? AND id=? AND state IN ('running','unknown')", objectJSON(Object{"code": "MODULE_CRASH", "message": "the board reported a crash during this job"}), device, job)
	return err
}

const maxJobLogs = 32

func (s *Service) appendDiagnostic(p *boardLink, m Object) error {
	id, message, level := asString(m["job_id"]), asString(m["message"]), asString(m["level"])
	if id == "" || len(message) == 0 || len(message) > 1024 || len(level) > 16 || intValue(m["uptime_ms"]) < 0 {
		return errors.New("invalid job diagnostic")
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.peers[p.device] != p {
		return nil
	}
	tx, err := s.db.Begin()
	if err != nil {
		return err
	}
	defer tx.Rollback()
	entry := Object{"level": level, "message": message, "uptime_ms": m["uptime_ms"], "received_at": iso(time.Now())}
	// A short callback may return its result before the board flushes its diagnostic ring.
	if _, err = tx.Exec("INSERT INTO job_logs(job,entry) SELECT id,? FROM jobs WHERE id=? AND device=? AND state!='queued'", objectJSON(entry), id, p.device); err != nil {
		return err
	}
	pruned, err := tx.Exec("DELETE FROM job_logs WHERE job=? AND seq NOT IN (SELECT seq FROM job_logs WHERE job=? ORDER BY seq DESC LIMIT ?)", id, id, maxJobLogs)
	if err != nil {
		return err
	}
	n, err := pruned.RowsAffected()
	if err != nil {
		return err
	}
	if n > 0 {
		if _, err = tx.Exec("INSERT INTO job_log_drops(job,dropped) VALUES(?,?) ON CONFLICT(job) DO UPDATE SET dropped=job_log_drops.dropped+excluded.dropped", id, n); err != nil {
			return err
		}
	}
	return tx.Commit()
}

func jobLogs(tx *sql.Tx, job string) ([]Object, error) {
	rows, err := tx.Query("SELECT entry FROM job_logs WHERE job=? ORDER BY seq", job)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	logs := []Object{}
	for rows.Next() {
		var raw string
		if err = rows.Scan(&raw); err != nil {
			return nil, err
		}
		logs = append(logs, parseObject(raw))
	}
	return logs, rows.Err()
}

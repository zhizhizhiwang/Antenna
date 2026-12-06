package main

import (
	"database/sql"
	"errors"
	"strings"

	"github.com/google/uuid"
)

// The board gives a healthy stored ELF a fresh activation ID on cold boot.
// Admit that ID for data transfers only when its confirmed slot matches this
// device's uploaded ELF and a previous Relay deployment of that artifact.
func bindRestoredActivation(tx *sql.Tx, device string, hello Object) error {
	persistence := asObject(hello["persistence"])
	active := asObject(hello["active_deployment"])
	if persistence["autostart"] != true {
		return nil
	}
	slot := asObject(persistence["current"])
	switch {
	case active != nil && persistence["state"] == "confirmed":
	case active == nil && persistence["state"] == "completed":
		// A one-shot may finish and enqueue an event before Wi-Fi connects.
		active = slot
	default:
		return nil
	}
	dep, artifact, sha := asString(active["deployment_id"]), asString(active["artifact_id"]), asString(active["sha256"])
	uuidText, ok := strings.CutPrefix(dep, "dep-")
	if !ok || uuid.Validate(uuidText) != nil || !shaPattern.MatchString(sha) || artifact == "" || slot["deployment_id"] != dep || slot["artifact_id"] != artifact || slot["sha256"] != sha {
		return nil
	}
	var origin, meta string
	err := tx.QueryRow(`SELECT j.id, o.meta FROM objects o JOIN jobs j ON j.device=o.device AND json_extract(j.args,'$.artifact_id')=o.id
		WHERE o.device=? AND o.id=? AND o.kind='elf' AND json_extract(o.meta,'$.sha256')=?
		AND j.kind='deploy' AND j.state IN ('running','succeeded','unknown') ORDER BY j.rowid DESC LIMIT 1`,
		device, artifact, sha).Scan(&origin, &meta)
	if errors.Is(err, sql.ErrNoRows) {
		return nil
	}
	if err != nil {
		return err
	}
	if checkELFCompatibility(hello, parseObject(meta)) != nil {
		return nil
	}
	// A reconnect on the same boot repeats the receipt, but must never reassign it.
	row, err := tx.Exec(`INSERT INTO restored_activations(device,dep,boot,artifact,sha,origin_job) VALUES(?,?,?,?,?,?)
		ON CONFLICT(device,dep) DO UPDATE SET origin_job=restored_activations.origin_job WHERE
		restored_activations.boot=excluded.boot AND restored_activations.artifact=excluded.artifact AND restored_activations.sha=excluded.sha`, device, dep, hello["boot_id"], artifact, sha, origin)
	if err != nil {
		return err
	}
	n, err := row.RowsAffected()
	if err == nil && n == 0 {
		return errors.New("restored activation ID already belongs to another boot or artifact")
	}
	return err
}

// Keep a newly paired board inspectable and stoppable even if its restored
// artifact belongs to a different installation. Data calls require provenance.
func (s *Service) checkLiveActivation(device string, snap Object) error {
	policy := asObject(snap["persistence"])
	active := asObject(snap["active_deployment"])
	if active == nil || policy["state"] != "confirmed" || policy["autostart"] != true {
		return nil
	}
	var authorized bool
	err := s.db.QueryRow("SELECT EXISTS(SELECT 1 FROM restored_activations WHERE device=? AND dep=? AND boot=? AND artifact=? AND sha=?)", device, activeID(snap), snap["boot_id"], active["artifact_id"], active["sha256"]).Scan(&authorized)
	if err != nil {
		return err
	}
	if !authorized {
		return problem("UNVERIFIED_ACTIVATION", "this board's restored artifact has no matching deployment in this Relay")
	}
	return nil
}

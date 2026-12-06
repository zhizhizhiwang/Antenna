package main

import (
	"database/sql"
	"encoding/json"
	"errors"
	"slices"
)

type peripheralChoice struct {
	ID, Label string
	Builtin   bool
}

var peripheralCatalog = []peripheralChoice{
	{"boot_button", "BOOT button · GPIO0", true},
	{"rgb_led", "RGB LED · GPIO38", true},
	{"st7789_gmt020", "ST7789 GMT020 display · SPI2 SCLK GPIO12, MOSI GPIO11, CS GPIO10, DC GPIO4, RST GPIO5, BL 3V3", false},
	{"cam12_usb", "CAM12-720P-V2 camera · USB D− GPIO19, D+ GPIO20, external 5 V VBUS", false},
	{"servo_sg90", "SG90 servo · PWM GPIO16, 4.8–5 V servo supply, common GND", false},
	{"joystick_xy", "Analog XY joystick · X GPIO6 (ADC1 CH5), Y GPIO7 (ADC1 CH6), SW GPIO15, switched power GPIO17, common GND", false},
}

// Boards predating supported_peripheral_ids recognize only the original assembly.
var legacyPeripheralIDs = []string{"boot_button", "rgb_led", "st7789_gmt020", "cam12_usb"}

func supportedPeripheralIDs(snap Object) []string {
	advertised, ok := snap["supported_peripheral_ids"]
	if !ok {
		return legacyPeripheralIDs
	}
	ids := make([]string, 0, len(list(advertised)))
	for _, v := range list(advertised) {
		ids = append(ids, asString(v))
	}
	return ids
}

func validateInventorySupport(snap Object) error {
	if _, ok := snap["supported_peripheral_ids"]; !ok {
		if supports(snap, "inventory.apply") && !selectionSupported(snap, reportedIDs(snap)) {
			return errors.New("configured peripheral requires an advertised capability")
		}
		return nil
	}
	seen := map[string]bool{}
	for _, id := range supportedPeripheralIDs(snap) {
		if id == "" || seen[id] {
			return errors.New("invalid supported peripheral ID")
		}
		seen[id] = true
	}
	for _, c := range peripheralCatalog {
		if c.Builtin && !seen[c.ID] {
			return errors.New("missing built-in peripheral in supported IDs")
		}
	}
	for _, id := range reportedIDs(snap) {
		if !seen[id] {
			return errors.New("configured peripheral is not listed as supported")
		}
	}
	return nil
}

func selectionSupported(snap Object, ids []string) bool {
	supported := supportedPeripheralIDs(snap)
	for _, id := range ids {
		if !slices.Contains(supported, id) {
			return false
		}
	}
	return true
}

func selectedIDs(raw []string) ([]string, error) {
	known := map[string]bool{}
	selected := []string{}
	for _, c := range peripheralCatalog {
		known[c.ID] = true
		if c.Builtin || slices.Contains(raw, c.ID) {
			selected = append(selected, c.ID)
		}
	}
	for _, id := range raw {
		if !known[id] {
			return nil, problem("INVALID_PERIPHERAL", "unknown peripheral")
		}
	}
	return selected, nil
}

func reportedIDs(o Object) []string {
	ids := []string{}
	for _, v := range list(o["peripherals"]) {
		ids = append(ids, asString(asObject(v)["instance_id"]))
	}
	slices.Sort(ids)
	return ids
}

func sameSelection(snap Object, ids []string) bool {
	ordered := slices.Clone(ids)
	slices.Sort(ordered)
	return slices.Equal(ordered, reportedIDs(snap))
}

func supports(snap Object, feature string) bool {
	for _, v := range list(snap["features"]) {
		if v == feature {
			return true
		}
	}
	return false
}

type inventoryPolicy struct {
	Revision int64
	IDs      []string
	Failure  string
}

func (s *Service) policy(device string) (inventoryPolicy, error) {
	var p inventoryPolicy
	var raw string
	err := s.db.QueryRow("SELECT revision,selection,last_error FROM inventory_policy WHERE device=?", device).Scan(&p.Revision, &raw, &p.Failure)
	if errors.Is(err, sql.ErrNoRows) {
		p.IDs, _ = selectedIDs(nil)
		return p, nil
	}
	if err != nil {
		return p, err
	}
	err = json.Unmarshal([]byte(raw), &p.IDs)
	return p, err
}

func (p inventoryPolicy) applied(snap Object) bool {
	return supports(snap, "inventory.apply") && p.Revision == intValue(snap["inventory_revision"]) && sameSelection(snap, p.IDs)
}

// Seed the policy once from the board, so upgrading the Relay preserves the current assembly.
func seedInventory(tx *sql.Tx, device string, snap Object) error {
	if !supports(snap, "inventory.apply") {
		return nil
	}
	ids, err := selectedIDs(reportedIDs(snap))
	if err != nil || !sameSelection(snap, ids) {
		return errors.New("invalid configured peripheral selection")
	}
	_, err = tx.Exec(`INSERT INTO inventory_policy(device,revision,selection) VALUES(?,?,?)
	ON CONFLICT(device) DO UPDATE SET revision=excluded.revision+1,last_error='' WHERE inventory_policy.revision<=excluded.revision AND inventory_policy.selection!=excluded.selection`, device, intValue(snap["inventory_revision"]), objectJSON(ids))
	if err == nil {
		_, err = tx.Exec("UPDATE inventory_policy SET revision=?,last_error='' WHERE device=? AND selection=? AND revision<=?", intValue(snap["inventory_revision"]), device, objectJSON(ids), intValue(snap["inventory_revision"]))
	}
	return err
}

func (s *Service) saveSelection(device string, expected int64, raw []string) error {
	ids, err := selectedIDs(raw)
	if err != nil {
		return err
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	p, err := s.policy(device)
	if err != nil {
		return err
	}
	if expected != p.Revision {
		return problem("INVENTORY_CHANGED", "the selection changed; reload the page")
	}
	snap, snapshotErr := s.snapshot(device)
	if snapshotErr != nil {
		var d *DeviceError
		if !errors.As(snapshotErr, &d) || d.Code != "DEVICE_NOT_FOUND" {
			return snapshotErr
		}
	}
	if snap != nil && !supports(snap, "inventory.apply") {
		return problem("UNSUPPORTED_FIRMWARE", "this firmware cannot apply a peripheral selection")
	}
	if !selectionSupported(snap, ids) {
		return problem("UNSUPPORTED_PERIPHERAL", "the board must advertise support for the selected peripherals")
	}
	if activeID(snap) != "" {
		return problem("MODULE_ACTIVE", "stop the current application before changing peripherals")
	}
	var pending int
	if err = s.db.QueryRow("SELECT count(*) FROM jobs WHERE device=? AND state IN ('running','queued') AND kind IN ('deploy','rollback_module')", device).Scan(&pending); err != nil {
		return err
	}
	if pending != 0 {
		return problem("DEPLOYMENT_BUSY", "a deployment is pending")
	}
	rev := max(p.Revision, intValue(snap["inventory_revision"]), 0) + 1
	_, err = s.db.Exec("INSERT INTO inventory_policy(device,revision,selection) VALUES(?,?,?) ON CONFLICT(device) DO UPDATE SET revision=excluded.revision,selection=excluded.selection,last_error=''", device, rev, objectJSON(ids))
	if err == nil {
		s.notify()
	}
	return err
}

// Dispatch only on an admitted connection, and once per revision on this connection.
func (s *Service) pushInventory(p *boardLink) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.peers[p.device] != p {
		return nil
	}
	snap, err := s.snapshot(p.device)
	if err != nil || !supports(snap, "inventory.apply") || activeID(snap) != "" {
		return err
	}
	policy, err := s.policy(p.device)
	if err != nil || policy.applied(snap) || p.inventoryWaiting || p.inventorySent == policy.Revision || !selectionSupported(snap, policy.IDs) {
		return err
	}
	p.inventorySent = policy.Revision
	p.inventoryWaiting = true
	return p.send(Object{"type": "inventory.apply", "peripheral_ids": policy.IDs, "inventory_revision": policy.Revision})
}

func (s *Service) updateDevice(p *boardLink, m Object) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.peers[p.device] != p {
		return nil
	}
	snap, err := s.snapshot(p.device)
	if err != nil {
		return err
	}
	if m["type"] == "inventory.result" {
		rev := intValue(m["inventory_revision"])
		if rev <= 0 || rev != p.inventorySent {
			return nil // Superseded edit or a stale acknowledgment.
		}
		p.inventoryWaiting = false
		if m["ok"] != true {
			code := asString(asObject(m["error"])["code"])
			if code == "" || len(code) > 96 {
				code = "INVENTORY_REJECTED"
			}
			_, err = s.db.Exec("UPDATE inventory_policy SET last_error=? WHERE device=? AND revision=?", code, p.device, rev)
			return err
		}
		snap["peripherals"], snap["inventory_revision"] = m["peripherals"], rev
		policy, err := s.policy(p.device)
		if err != nil {
			return err
		}
		if policy.Revision == rev && !sameSelection(snap, policy.IDs) {
			return errors.New("inventory acknowledgement does not match the requested selection")
		}
	} else {
		if boot, ok := m["boot_id"]; ok && boot != snap["boot_id"] {
			return errors.New("status belongs to another boot")
		}
		for _, k := range []string{"active_deployment", "previous_deployment", "persistence", "last_crash", "last_control"} {
			if v, ok := m[k]; ok {
				snap[k] = v
			}
		}
		p.sequence++
		p.lastStatus = p.sequence
	}
	if err = validateHello(p.device, snap); err != nil {
		return err
	}
	tx, err := s.db.Begin()
	if err != nil {
		return err
	}
	defer tx.Rollback()
	if err = s.writeSnapshotTx(tx, p.device, snap); err != nil {
		return err
	}
	if m["type"] == "device.status" {
		if err = bindRestoredActivation(tx, p.device, snap); err != nil {
			return err
		}
	}
	if err = attachCrash(tx, p.device, asObject(snap["last_crash"])); err != nil {
		return err
	}
	if m["type"] == "inventory.result" {
		if _, err = tx.Exec("UPDATE inventory_policy SET last_error='' WHERE device=? AND revision=?", p.device, intValue(m["inventory_revision"])); err != nil {
			return err
		}
	}
	if err = tx.Commit(); err == nil {
		for cid, ch := range s.channels {
			if ch.peer == p && ch.deployment != activeID(snap) {
				delete(s.channels, cid)
				go p.CloseChannel(cid)
			}
		}
		s.notify()
	}
	return err
}

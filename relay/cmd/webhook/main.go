// Command webhook is a local receiver for verifying durable event delivery.
package main

import (
	"crypto/subtle"
	"database/sql"
	"encoding/json"
	"errors"
	"io"
	"log"
	"net/http"
	"os"
	"path/filepath"
	"time"

	_ "github.com/mattn/go-sqlite3"
)

func run() error {
	token := os.Getenv("ANTENNA_WEBHOOK_TOKEN")
	if token == "" {
		return errors.New("ANTENNA_WEBHOOK_TOKEN is required")
	}
	dir := os.Getenv("ANTENNA_DATA_DIR")
	if dir == "" {
		dir = "../.local/relay-data"
	}
	if err := os.MkdirAll(dir, 0700); err != nil {
		return err
	}
	db, err := sql.Open("sqlite3", filepath.Join(dir, "webhook.db")+"?_journal_mode=WAL&_busy_timeout=5000")
	if err != nil {
		return err
	}
	defer db.Close()
	db.SetMaxOpenConns(1)
	if _, err = db.Exec("CREATE TABLE IF NOT EXISTS receipts(id TEXT PRIMARY KEY,body TEXT NOT NULL,received_at INTEGER NOT NULL)"); err != nil {
		return err
	}
	mux := http.NewServeMux()
	mux.HandleFunc("POST /events", func(w http.ResponseWriter, r *http.Request) {
		if subtle.ConstantTimeCompare([]byte(r.Header.Get("Authorization")), []byte("Bearer "+token)) != 1 {
			http.Error(w, "invalid credential", http.StatusUnauthorized)
			return
		}
		b, err := io.ReadAll(http.MaxBytesReader(w, r.Body, 1<<20))
		if err != nil {
			http.Error(w, "request too large", 413)
			return
		}
		var event struct {
			Event  string `json:"event_id"`
			Device string `json:"device_id"`
		}
		if json.Unmarshal(b, &event) != nil || event.Device == "" || event.Event == "" || r.Header.Get("Idempotency-Key") != event.Device+"/"+event.Event {
			http.Error(w, "invalid event identity", 422)
			return
		}
		id := r.Header.Get("Idempotency-Key")
		res, err := db.Exec("INSERT INTO receipts VALUES(?,?,?) ON CONFLICT(id) DO NOTHING", id, string(b), time.Now().Unix())
		if err != nil {
			http.Error(w, "cannot persist receipt", 503)
			return
		}
		if n, _ := res.RowsAffected(); n == 1 {
			log.Printf("received event %s from %s", event.Event, event.Device)
		} else {
			var prior string
			if err := db.QueryRow("SELECT body FROM receipts WHERE id=?", id).Scan(&prior); err != nil || prior != string(b) {
				http.Error(w, "conflicting event ID", 409)
				return
			}
		}
		w.WriteHeader(http.StatusNoContent)
	})
	addr := os.Getenv("ANTENNA_WEBHOOK_LISTEN")
	if addr == "" {
		addr = "127.0.0.1:8181"
	}
	server := &http.Server{Addr: addr, Handler: mux, ReadHeaderTimeout: 5 * time.Second, ReadTimeout: 15 * time.Second}
	log.Printf("event receiver listening on %s", addr)
	return server.ListenAndServe()
}
func main() {
	if err := run(); err != nil {
		log.Fatal(err)
	}
}

package main

import (
	"context"
	"crypto/rand"
	"crypto/sha256"
	"crypto/subtle"
	"crypto/tls"
	"database/sql"
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"errors"
	"io"
	"log"
	"net/http"
	"net/url"
	"os"
	"os/signal"
	"path/filepath"
	"strings"
	"sync"
	"syscall"
	"time"

	"github.com/google/uuid"
	_ "github.com/mattn/go-sqlite3"
)

type Object = map[string]any

type DevicePeer interface {
	RunJob(context.Context, Object) (Object, error)
	OpenChannel(context.Context, string, string, string) error
	CloseChannel(string)
	ServeChannel(http.ResponseWriter, *http.Request, string)
	Limits() (int64, int64)
}

type DeviceError struct {
	Code, Stage, Message string
	Active               Object
	ActiveKnown          bool
	State                Object
	Order                int64
}

func (e *DeviceError) Error() string { return e.Code + ": " + e.Message }
func problem(code, msg string) error { return &DeviceError{Code: code, Message: msg} }

type Config struct {
	Listen, BaseURL, TLSMode, TLSCert, TLSKey    string
	AgentToken, DeviceToken, DeviceID            string
	DemoPassword                                 string
	WebhookURL, WebhookToken, DataDir, SkillsDir string
}

func config() (Config, error) {
	env := func(key, fallback string) string {
		if v := os.Getenv("ANTENNA_" + key); v != "" {
			return v
		}
		return fallback
	}
	c := Config{
		Listen:       env("LISTEN", ":8443"),
		BaseURL:      strings.TrimSuffix(env("BASE_URL", ""), "/"),
		TLSMode:      env("TLS_MODE", "direct"),
		TLSCert:      env("TLS_CERT", ""),
		TLSKey:       env("TLS_KEY", ""),
		AgentToken:   env("AGENT_TOKEN", ""),
		DeviceToken:  env("DEVICE_TOKEN", ""),
		DeviceID:     env("DEVICE_ID", "board-demo"),
		DemoPassword: env("DEMO_PASSWORD", ""),
		DataDir:      env("DATA_DIR", "../.local/relay-data"),
		SkillsDir:    env("SKILLS_DIR", "../skills"),
		WebhookURL:   env("WEBHOOK_URL", ""),
		WebhookToken: env("WEBHOOK_TOKEN", ""),
	}
	u, err := url.Parse(c.BaseURL)
	if err != nil || u.Scheme != "https" || u.Host == "" || u.User != nil || u.Path != "" || u.RawQuery != "" || u.Fragment != "" {
		return c, errors.New("ANTENNA_BASE_URL must be an HTTPS origin")
	}
	switch c.TLSMode {
	case "direct":
		if c.TLSCert == "" || c.TLSKey == "" {
			return c, errors.New("direct TLS requires ANTENNA_TLS_CERT and ANTENNA_TLS_KEY")
		}
	case "proxy":
		if c.TLSCert != "" || c.TLSKey != "" {
			return c, errors.New("proxy mode requires ANTENNA_TLS_CERT and ANTENNA_TLS_KEY to be unset")
		}
	default:
		return c, errors.New("ANTENNA_TLS_MODE must be direct or proxy")
	}
	if c.AgentToken == "" || c.DeviceToken == "" || c.DeviceToken == c.AgentToken {
		return c, errors.New("configure distinct agent and device tokens")
	}
	if c.DemoPassword != "" && (c.DemoPassword == c.DeviceToken || c.DemoPassword == c.AgentToken) {
		return c, errors.New("ANTENNA_DEMO_PASSWORD must differ from agent and device credentials")
	}
	if c.WebhookURL != "" {
		if c.WebhookToken == "" {
			return c, errors.New("ANTENNA_WEBHOOK_TOKEN is required for webhook delivery")
		}
		u, err := url.Parse(c.WebhookURL)
		if err != nil || u.Host == "" || u.User != nil || (u.Scheme != "https" && !(u.Scheme == "http" && (u.Hostname() == "127.0.0.1" || u.Hostname() == "localhost" || u.Hostname() == "::1"))) {
			return c, errors.New("webhook requires HTTPS or loopback HTTP")
		}
	}
	return c, nil
}

type channelLease struct {
	device, deployment, digest string
	expires                    time.Time
	peer                       DevicePeer
	used                       bool
}

type Service struct {
	cfg            Config
	db             *sql.DB
	mu             sync.Mutex
	peers          map[string]DevicePeer
	channels       map[string]*channelLease
	wake           chan struct{}
	closing        bool
	deviceSessions sync.WaitGroup
	formToken      string
}

const maxObject int64 = 1 << 20
const ticketTTL = 5 * time.Minute

func newID() string { return uuid.NewString() }
func token() string {
	var v [32]byte
	if _, err := rand.Read(v[:]); err != nil {
		panic(err)
	}
	return base64.RawURLEncoding.EncodeToString(v[:])
}
func digest(s string) string { v := sha256.Sum256([]byte(s)); return hex.EncodeToString(v[:]) }
func equal(a, b string) bool { return subtle.ConstantTimeCompare([]byte(a), []byte(b)) == 1 && a != "" }
func bearer(r *http.Request) string {
	t := strings.Fields(r.Header.Get("Authorization"))
	if len(t) == 2 && strings.EqualFold(t[0], "Bearer") {
		return t[1]
	}
	return ""
}
func (s *Service) authorizeDevice(r *http.Request) (string, bool) {
	return s.cfg.DeviceID, equal(bearer(r), s.cfg.DeviceToken)
}
func asString(v any) string { s, _ := v.(string); return s }
func asObject(v any) Object { o, _ := v.(map[string]any); return o }
func objectJSON(v any) string {
	b, err := json.Marshal(v)
	if err != nil {
		panic(err)
	}
	return string(b)
}
func parseObject(s string) Object { var o Object; _ = json.Unmarshal([]byte(s), &o); return o }
func intValue(v any) int64 {
	switch n := v.(type) {
	case int:
		return int64(n)
	case int64:
		return n
	case float64:
		if n >= 0 && float64(int64(n)) == n {
			return int64(n)
		}
	}
	return -1
}
func iso(t time.Time) string { return t.UTC().Format(time.RFC3339) }
func (s *Service) notify() {
	select {
	case s.wake <- struct{}{}:
	default:
	}
}
func httpJSON(w http.ResponseWriter, status int, v any) {
	w.Header().Set("Content-Type", "application/json")
	w.WriteHeader(status)
	_ = json.NewEncoder(w).Encode(v)
}
func httpProblem(w http.ResponseWriter, status int, message string) {
	httpJSON(w, status, Object{"error": http.StatusText(status), "message": message})
}

const tables = `
CREATE TABLE IF NOT EXISTS devices(id TEXT PRIMARY KEY,snapshot TEXT NOT NULL,last_seen INTEGER NOT NULL);
CREATE TABLE IF NOT EXISTS jobs(id TEXT PRIMARY KEY,device TEXT NOT NULL,request TEXT NOT NULL,kind TEXT NOT NULL,dep TEXT NOT NULL,args TEXT NOT NULL,state TEXT NOT NULL,stage TEXT NOT NULL,result TEXT,error TEXT,UNIQUE(device,request));
CREATE TABLE IF NOT EXISTS objects(id TEXT PRIMARY KEY,device TEXT NOT NULL,dep TEXT NOT NULL,kind TEXT NOT NULL,meta TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS uploads(id TEXT PRIMARY KEY,secret TEXT NOT NULL,expires INTEGER NOT NULL,args TEXT NOT NULL,object_id TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS events(device TEXT NOT NULL,id TEXT NOT NULL,body TEXT NOT NULL,delivered INTEGER NOT NULL DEFAULT 0,attempts INTEGER NOT NULL DEFAULT 0,next_try INTEGER NOT NULL DEFAULT 0,PRIMARY KEY(device,id));
CREATE TABLE IF NOT EXISTS downloads(id TEXT PRIMARY KEY,secret TEXT NOT NULL,expires INTEGER NOT NULL,path TEXT NOT NULL,media TEXT NOT NULL,name TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS inventory_policy(device TEXT PRIMARY KEY,revision INTEGER NOT NULL,selection TEXT NOT NULL,last_error TEXT NOT NULL DEFAULT '');
CREATE TABLE IF NOT EXISTS job_logs(job TEXT NOT NULL,seq INTEGER PRIMARY KEY AUTOINCREMENT,entry TEXT NOT NULL);
CREATE INDEX IF NOT EXISTS job_logs_by_job ON job_logs(job,seq);
CREATE TABLE IF NOT EXISTS job_crashes(job TEXT PRIMARY KEY,report TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS job_log_drops(job TEXT PRIMARY KEY,dropped INTEGER NOT NULL);
CREATE TABLE IF NOT EXISTS restored_activations(device TEXT NOT NULL,dep TEXT NOT NULL,boot TEXT NOT NULL,artifact TEXT NOT NULL,sha TEXT NOT NULL,origin_job TEXT NOT NULL,PRIMARY KEY(device,dep));
CREATE VIEW IF NOT EXISTS owned_deployments AS
 SELECT device,dep FROM jobs WHERE kind IN ('deploy','rollback_module') AND state IN ('running','succeeded','unknown')
 UNION ALL SELECT device,dep FROM restored_activations;
`

func openService(c Config) (*Service, error) {
	d, err := filepath.Abs(c.DataDir)
	if err != nil {
		return nil, err
	}
	c.DataDir = d
	if err = os.MkdirAll(filepath.Join(d, "objects"), 0700); err != nil {
		return nil, err
	}
	db, err := sql.Open("sqlite3", filepath.Join(d, "relay.db")+"?_journal_mode=WAL&_busy_timeout=5000&_synchronous=FULL")
	if err != nil {
		return nil, err
	}
	db.SetMaxOpenConns(1)
	if _, err = db.Exec(tables); err != nil {
		db.Close()
		return nil, err
	}
	if _, err = db.Exec("UPDATE jobs SET state='unknown',stage='disconnected' WHERE state='running' AND stage!='awaiting_boot'"); err != nil {
		db.Close()
		return nil, err
	}
	return &Service{cfg: c, db: db, peers: map[string]DevicePeer{}, channels: map[string]*channelLease{}, wake: make(chan struct{}, 1), formToken: token()}, nil
}

func (s *Service) handler() http.Handler {
	mux := http.NewServeMux()
	mcpHandler := s.mcpHTTP()
	protocol := func(w http.ResponseWriter, r *http.Request) {
		if !equal(bearer(r), s.cfg.AgentToken) {
			w.Header().Set("WWW-Authenticate", `Bearer realm="antenna"`)
			httpProblem(w, 401, "agent credentials required")
			return
		}
		mcpHandler.ServeHTTP(w, r)
	}
	mux.HandleFunc("/mcp", protocol)
	mux.HandleFunc("/{$}", func(w http.ResponseWriter, r *http.Request) {
		if (r.Method == "GET" || r.Method == "HEAD") && !strings.Contains(r.Header.Get("Accept"), "text/event-stream") && r.Header.Get("Mcp-Session-Id") == "" && r.Header.Get("Mcp-Protocol-Version") == "" {
			s.landing(w, r)
			return
		}
		protocol(w, r)
	})
	if s.cfg.DemoPassword != "" {
		mux.HandleFunc("/_demo/peripherals", s.demoPeripherals)
	}
	mux.HandleFunc("GET /v1/device/ws", func(w http.ResponseWriter, r *http.Request) {
		s.mu.Lock()
		if s.closing {
			s.mu.Unlock()
			httpProblem(w, http.StatusServiceUnavailable, "relay is stopping")
			return
		}
		s.deviceSessions.Add(1)
		s.mu.Unlock()
		defer s.deviceSessions.Done()
		s.deviceWS(w, r)
	})
	mux.HandleFunc("PUT /v1/uploads/{id}", s.putUpload)
	mux.HandleFunc("GET /v1/files/{id}", s.getFile)
	mux.HandleFunc("GET /v1/channels/{id}/ws", s.channelWS)
	return mux
}
func run() error {
	c, err := config()
	if err != nil {
		return err
	}
	s, err := openService(c)
	if err != nil {
		return err
	}
	defer s.db.Close()
	ctx, cancel := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	var workers sync.WaitGroup
	workers.Go(func() { s.work(ctx) })
	workers.Go(func() { s.dispatch(ctx) })
	server := &http.Server{Addr: c.Listen, Handler: s.handler(), ReadHeaderTimeout: 8 * time.Second, IdleTimeout: 90 * time.Second, TLSConfig: &tls.Config{MinVersion: tls.VersionTLS12}}
	workers.Go(func() {
		<-ctx.Done()
		// Upgraded sockets are outside net/http's shutdown lifecycle.
		s.mu.Lock()
		s.closing = true
		p := s.peers[c.DeviceID]
		s.mu.Unlock()
		if board, ok := p.(io.Closer); ok {
			_ = board.Close()
		}
		t, stop := context.WithTimeout(context.Background(), 5*time.Second)
		defer stop()
		_ = server.Shutdown(t)
		s.deviceSessions.Wait()
	})
	log.Printf("Antenna Relay listening on %s (TLS mode %s)", c.Listen, c.TLSMode)
	if c.TLSMode == "proxy" {
		err = server.ListenAndServe()
	} else {
		err = server.ListenAndServeTLS(c.TLSCert, c.TLSKey)
	}
	cancel()
	workers.Wait()
	if errors.Is(err, http.ErrServerClosed) {
		return nil
	}
	return err
}
func main() {
	if err := run(); err != nil {
		log.Fatal(err)
	}
}

// Files in the object store are immutable and named exclusively by generated or validated IDs.
func (s *Service) objectPath(id string) string { return filepath.Join(s.cfg.DataDir, "objects", id) }
func (s *Service) object(id string) (Object, error) {
	var spec string
	if err := s.db.QueryRow("SELECT meta FROM objects WHERE id=? AND device=?", id, s.cfg.DeviceID).Scan(&spec); err != nil {
		return nil, problem("OBJECT_NOT_FOUND", "object unavailable")
	}
	o := parseObject(spec)
	o["path"] = s.objectPath(id)
	return o, nil
}
func (s *Service) snapshot(device string) (Object, error) {
	var b string
	var seen int64
	err := s.db.QueryRow("SELECT snapshot,last_seen FROM devices WHERE id=?", device).Scan(&b, &seen)
	if errors.Is(err, sql.ErrNoRows) {
		return nil, problem("DEVICE_NOT_FOUND", "device has not sent a valid hello")
	}
	if err != nil {
		return nil, err
	}
	o := parseObject(b)
	o["last_seen"] = iso(time.Unix(seen, 0))
	return o, nil
}
func (s *Service) inspect(device string) (Object, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	o, err := s.snapshot(device)
	if err != nil {
		return nil, err
	}
	o["online"] = s.peers[device] != nil
	return o, nil
}
func (s *Service) writeSnapshotTx(tx *sql.Tx, device string, o Object) error {
	_, err := tx.Exec("INSERT INTO devices(id,snapshot,last_seen) VALUES(?,?,?) ON CONFLICT(id) DO UPDATE SET snapshot=excluded.snapshot,last_seen=excluded.last_seen", device, objectJSON(o), time.Now().Unix())
	return err
}

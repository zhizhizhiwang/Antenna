package main

import "testing"

func TestListenerConfiguration(t *testing.T) {
	t.Setenv("ANTENNA_WEBHOOK_URL", "")
	t.Setenv("ANTENNA_AGENT_TOKEN", "agent")
	t.Setenv("ANTENNA_DEVICE_TOKEN", "device")

	for _, test := range []struct {
		name, mode, cert, key, baseURL string
		wantMode                       string
	}{
		{"existing TLS configuration", "", "cert.pem", "key.pem", "https://relay.example", "direct"},
		{"explicit direct TLS", "direct", "cert.pem", "key.pem", "https://relay.example", "direct"},
		{"missing TLS configuration", "", "", "", "https://relay.example", ""},
		{"missing TLS key", "direct", "cert.pem", "", "https://relay.example", ""},
		{"proxy behind HTTPS", "proxy", "", "", "https://relay.example:8443", "proxy"},
		{"public plaintext", "proxy", "", "", "http://relay.example", ""},
		{"proxy with conflicting TLS", "proxy", "", "key.pem", "https://relay.example", ""},
		{"unknown mode", "off", "", "", "https://relay.example", ""},
	} {
		t.Run(test.name, func(t *testing.T) {
			t.Setenv("ANTENNA_TLS_MODE", test.mode)
			t.Setenv("ANTENNA_TLS_CERT", test.cert)
			t.Setenv("ANTENNA_TLS_KEY", test.key)
			t.Setenv("ANTENNA_BASE_URL", test.baseURL)
			cfg, err := config()
			if test.wantMode == "" {
				if err == nil {
					t.Fatal("expected a configuration error")
				}
				return
			}
			if err != nil || cfg.TLSMode != test.wantMode || cfg.BaseURL != test.baseURL {
				t.Fatalf("mode %q, base URL %q, error %v", cfg.TLSMode, cfg.BaseURL, err)
			}
		})
	}
}

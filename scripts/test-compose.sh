#!/usr/bin/env bash
# Smoke-test a locally available Relay image through the documented Nginx proxy.
set -euo pipefail
: "${ANTENNA_IMAGE:?Set ANTENNA_IMAGE to the local Relay image under test}"
cd "$(dirname "$0")/.."
export ANTENNA_SMOKE_DIR
ANTENNA_SMOKE_DIR=$(mktemp -d)
project="antenna-smoke-$(openssl rand -hex 8)"
compose=(docker compose --env-file /dev/null -p "$project" -f compose.yaml)
export ANTENNA_AGENT_TOKEN=test-agent ANTENNA_DEVICE_TOKEN=test-device ANTENNA_DEVICE_ID=board-demo
export ANTENNA_WEBHOOK_URL='' ANTENNA_WEBHOOK_TOKEN=''
nginx_pid=
compose_started=false
cleanup() {
    status=$?
    if [[ -n "$nginx_pid" ]]; then
        kill -TERM "$nginx_pid" 2>/dev/null || true
        wait "$nginx_pid" || true
    fi
    if [[ "$compose_started" == true ]]; then
        if ((status != 0)); then
            "${compose[@]}" logs --no-color relay >&2 || true
            cat "$ANTENNA_SMOKE_DIR/error.log" >&2 2>/dev/null || true
        fi
        "${compose[@]}" down --volumes
    fi
    rm -rf -- "$ANTENNA_SMOKE_DIR"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

# Docker selects an ephemeral upstream port. The public test port is also loopback only.
export ANTENNA_PORT=0
public_port=$(python3 -c 'import socket; s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])')
export ANTENNA_BASE_URL="https://127.0.0.1:$public_port"
"${compose[@]}" config --quiet
compose_started=true
"${compose[@]}" up -d --no-build --pull never relay
binding=$("${compose[@]}" port relay 8080)
if [[ ! "$binding" =~ ^127\.0\.0\.1:([0-9]+)$ ]]; then
    echo "Expected a loopback-only Relay port, got $binding" >&2
    exit 1
fi
ANTENNA_PORT=${BASH_REMATCH[1]}

openssl req -x509 -newkey rsa:2048 -nodes -days 1 -subj /CN=localhost \
    -addext 'subjectAltName=IP:127.0.0.1,DNS:localhost' \
    -keyout "$ANTENNA_SMOKE_DIR/key.pem" -out "$ANTENNA_SMOKE_DIR/cert.pem" >/dev/null 2>&1
awk '/^### Proxy directives$/{found=1} found && /^```nginx$/{copy=1;next} copy && /^```$/{exit} copy' \
    docs/cloud-deployment.md | sed "s/127.0.0.1:18080/$binding/" > "$ANTENNA_SMOKE_DIR/location.conf"
cat > "$ANTENNA_SMOKE_DIR/nginx.conf" <<NGINX
pid nginx.pid;
error_log error.log;
events {}
http {
    access_log off;
    client_body_temp_path client_body;
    proxy_temp_path proxy_temp;
    fastcgi_temp_path fastcgi_temp;
    uwsgi_temp_path uwsgi_temp;
    scgi_temp_path scgi_temp;
    map \$http_upgrade \$antenna_connection { default upgrade; '' close; }
    server {
        listen 127.0.0.1:$public_port ssl;
        server_name localhost;
        ssl_certificate cert.pem;
        ssl_certificate_key key.pem;
        include location.conf;
    }
}
NGINX
nginx_args=(-p "$ANTENNA_SMOKE_DIR/" -c nginx.conf -e stderr)
nginx "${nginx_args[@]}" -t
nginx "${nginx_args[@]}" -g 'daemon off;' &
nginx_pid=$!

wait_for_relay() {
    local status
    for _ in {1..60}; do
        status=$(curl --noproxy '*' --cacert "$ANTENNA_SMOKE_DIR/cert.pem" -s -o /dev/null \
            --max-time 2 -w '%{http_code}' "$ANTENNA_BASE_URL/mcp") || true
        [[ "$status" == 401 ]] && return 0
        sleep 0.25
    done
    echo "Relay did not answer unauthenticated /mcp with 401 (last status $status)" >&2
    return 1
}

wait_for_relay
go -C relay test -count=1 -run '^TestComposeProxy$' .
"${compose[@]}" up -d --force-recreate --no-build --pull never relay
wait_for_relay
go -C relay test -count=1 -run '^TestComposePersistence$' .

# Deploy the Relay with Docker Compose and Nginx

Run one Relay per data volume. On the same host, Nginx accepts public HTTPS and WSS on port 443 and forwards requests to `127.0.0.1:18080`. The device, MCP client and SDK build environment all use the same public origin. Only Nginx needs the server certificate and key.

## Upgrade an existing Relay

Run these steps in the existing Compose project directory, using the same project name and env file as the running service. This keeps the `relay-data` volume, device identity and credentials in use. Before upgrading, record the current image with `docker compose images relay` and [back up the data and configuration](#back-up-migrate-and-upgrade).

- **From v0.2.0 or v0.2.1**, keep your Compose file and volume. Upgrade the Relay first. Existing boards can reconnect and download their original SDK. Flash the v0.3.0 firmware to enable the new controls and status LED.
- **From v0.1.2**, download the new Compose file alongside your existing file.

  ```sh
  curl -fL https://raw.githubusercontent.com/TeamSegmentationFault/Antenna/v0.3.0/compose.yaml -o compose.v0.3.0.yaml
  ```

  For the stock file, run `cp compose.v0.3.0.yaml compose.yaml`. For a customized file, merge the image reference and `ANTENNA_DEMO_PASSWORD` environment mapping. To enable the demo page, save an independent password from `openssl rand -hex 32` as `ANTENNA_DEMO_PASSWORD` in your existing `.env`. An empty value disables the page.

Set `ANTENNA_IMAGE=ghcr.io/teamsegmentationfault/antenna:v0.3.0` in the existing `.env`. This pin overrides the Compose file default. Keep the existing origin, device ID, tokens and local settings.

```sh
docker compose config --quiet
docker compose config --images
docker compose pull relay
docker compose up -d relay
docker inspect --format '{{ index .Config.Labels "org.opencontainers.image.version" }}' "$(docker compose ps -q relay)"
```

The resolved image should be `ghcr.io/teamsegmentationfault/antenna:v0.3.0`. The running container's version label should be `0.3.0`. Connect an MCP client to the public HTTPS origin with the existing agent credential. Check that `initialize` returns `serverInfo.version` equal to `0.3.0` and that `list_devices` and `list_skills` succeed.

Flash the updated board firmware using its existing production device credential and current Wi-Fi settings. Check that `inspect_device` shows the new boot ID and `antenna-s3-build@3`. Sign in as `demo` at `/_demo/peripherals`, stop any running module you intend to replace, select the connected peripherals and save. After the board confirms the revision, its snapshot will include their pins and Skills. [Wiring and hardware acceptance](plans/0006-native-controls-and-status.md)

## Install a new production Relay on Arch Linux

Point the relay's DNS name at the host, allow inbound TCP 443, and provision its certificate through your existing Nginx infrastructure. Install Docker and Compose and start the daemon. The remaining Docker commands assume the operator has access to the daemon.

```sh
sudo pacman -Syu --needed docker docker-compose
sudo systemctl enable --now docker
mkdir -p ~/antenna && cd ~/antenna
curl -fLO https://raw.githubusercontent.com/TeamSegmentationFault/Antenna/v0.3.0/compose.yaml
```

For a new installation, create a private `.env` file in this directory. Replace `relay.example.org` with the certificate's name and generate independent credentials once.

```sh
umask 077
cat > .env <<EOF
ANTENNA_IMAGE=ghcr.io/teamsegmentationfault/antenna:v0.3.0
ANTENNA_BASE_URL=https://relay.example.org
ANTENNA_DEVICE_ID=board-demo
ANTENNA_AGENT_TOKEN=$(openssl rand -hex 32)
ANTENNA_DEVICE_TOKEN=$(openssl rand -hex 32)
ANTENNA_DEMO_PASSWORD=
EOF
```

To enable the optional peripheral demo page, fill in `ANTENNA_DEMO_PASSWORD` with an independent password. Start the Relay from the same directory.

```sh
docker compose config --quiet
docker compose pull relay
docker compose up -d relay
docker compose logs --tail=30 relay
```

The image supports Linux AMD64 and ARM64 and includes the downloadable SDK. The container runs as UID/GID `10001:10001` and stores SQLite and object files in the `relay-data` named volume. Keep the Compose project directory or project name stable so future invocations select the same volume. The optional `ANTENNA_PORT` changes the published loopback port. If you set it, also update the Nginx upstream below.

## Configure production Nginx

Save the following `location` block as `/etc/nginx/snippets/antenna-location.conf`. Create the snippets directory if needed. A single location handles MCP, uploads, file downloads, device connections and duplex channels.

### Proxy directives

```nginx
location / {
    proxy_pass http://127.0.0.1:18080;
    proxy_http_version 1.1;
    proxy_set_header Host $http_host;
    proxy_set_header Upgrade $http_upgrade;
    proxy_set_header Connection $antenna_connection;
    proxy_buffering off;
    proxy_request_buffering off;
    proxy_read_timeout 1h;
    proxy_send_timeout 1h;
    client_max_body_size 1m;
}
```

Add the following to the existing `http` context. Set `server_name` and both certificate paths to match your installation. The `map` handles both ordinary HTTP requests and WebSocket upgrades. Keeping the original Host, including its port, also preserves same-origin checks.

```nginx
map $http_upgrade $antenna_connection {
    default upgrade;
    ''      close;
}

server {
    listen 443 ssl;
    server_name relay.example.org;

    ssl_certificate     /etc/letsencrypt/live/relay.example.org/fullchain.pem;
    ssl_certificate_key /etc/letsencrypt/live/relay.example.org/privkey.pem;
    include /etc/nginx/snippets/antenna-location.conf;
}
```

Validate and reload using your infrastructure's normal procedure. On Arch with a systemd-managed Nginx, run the following commands.

```sh
sudo nginx -t && sudo systemctl reload nginx
curl -sS -o /dev/null -w '%{http_code}\n' https://relay.example.org/mcp
```

The unauthenticated request should return `401`. A `502` points to a problem reaching the container. Check `docker compose ps`, the published loopback port and the Nginx error log.

## Run temporary Nginx for development

From a source checkout on Arch, install `nginx`, `python-cryptography` and the Docker packages above. Start the Docker daemon. Choose the host's LAN IPv4 address reachable by the board. Reuse an existing `.local/run/relay.json` and valid host certificates, or generate them with your LAN address and SSID.

```sh
python scripts/local_setup.py --provision-only --ip 192.168.1.23 --ssid 'Your Wi-Fi'
```

The command prompts for the Wi-Fi password and generates the board credentials and LAN certificates. Configure Compose with just the relay settings needed for this demo. This example uses the published image. For an image from the current checkout, first run `docker build -t antenna-relay:dev .` and `export ANTENNA_IMAGE=antenna-relay:dev` in the same shell.

```sh
umask 077
python - <<'PY'
import json
from pathlib import Path

run = Path(".local/run")
env = json.loads((run / "relay.json").read_text())
keys = ("ANTENNA_BASE_URL", "ANTENNA_AGENT_TOKEN", "ANTENNA_DEVICE_TOKEN", "ANTENNA_DEVICE_ID")
(run / "compose.env").write_text("".join(f"{key}={env[key]}\n" for key in keys))
PY
docker compose -p antenna-dev --env-file .local/run/compose.env up -d
```

The following starts a separate Nginx master with its own PID, logs and temporary files. Run it from the same checkout. Port 8443 must be available and reachable from the board. The command extracts the same proxy directives used in production from this guide.

```sh
run_dir="$PWD/.local/run"
nginx_dir="$run_dir/nginx"
mkdir -p "$nginx_dir"
awk '/^### Proxy directives$/{found=1} found && /^```nginx$/{copy=1;next} copy && /^```$/{exit} copy' \
    docs/cloud-deployment.md > "$nginx_dir/location.conf"
cat > "$nginx_dir/nginx.conf" <<EOF
pid nginx.pid;
error_log error.log;
events {}
http {
    access_log access.log;
    client_body_temp_path client_body;
    proxy_temp_path proxy_temp;
    fastcgi_temp_path fastcgi_temp;
    uwsgi_temp_path uwsgi_temp;
    scgi_temp_path scgi_temp;
    map \$http_upgrade \$antenna_connection { default upgrade; '' close; }
    server {
        listen 8443 ssl;
        server_name localhost;
        ssl_certificate "$run_dir/server.pem";
        ssl_certificate_key "$run_dir/server-key.pem";
        include location.conf;
    }
}
EOF
nginx -p "$nginx_dir/" -c nginx.conf -e stderr -t &&
    nginx -p "$nginx_dir/" -c nginx.conf -e stderr
curl --cacert "$run_dir/ca.pem" -sS -o /dev/null -w '%{http_code}\n' https://localhost:8443/mcp
```

Expect `401` from the check. MCP clients use the configured LAN origin and trust `.local/run/ca.pem`. Build the board with `-RelayProfile lan` and the generated `.local/run/provision.json`. These commands stop the demo and retain its data.

```sh
nginx -p "$nginx_dir/" -c nginx.conf -e stderr -s quit
docker compose -p antenna-dev --env-file .local/run/compose.env down
```

The Windows launcher continues to use `ANTENNA_TLS_MODE=direct` by default. It requires the certificate and key on the Relay itself. Compose explicitly selects `proxy` mode and keeps its HTTP listener behind the host's loopback port mapping.

## Connect the device and MCP client

| Firmware profile | WSS endpoint and trust | Build inputs on the Windows host |
| --- | --- | --- |
| `production` (default) | `wss://mcp.tongji.sh/v1/device/ws`, ESP-IDF public root bundle | Wi-Fi settings from `.local/run/provision.json`. Existing production device ID and device bearer token from `.local/production/relay.env`. |
| `lan` | Configured `relay_url` and PEM trust anchor from `ca_file` | One provisioning JSON with `ssid`, `password`, `device_id`, `device_token`, `relay_url` and `ca_file`. This profile also supports a separately hosted Relay with its own domain and CA. |

Both profiles verify the TLS chain, hostname and validity dates after SNTP synchronization. The production listener requires TLS 1.3. Enable `CONFIG_MBEDTLS_SSL_PROTO_TLS1_3` in an existing build directory or use a fresh directory to apply the checked-in defaults. The board needs reachable DNS and outbound WSS. In the production environment file, supply `ANTENNA_DEVICE_ID`, `ANTENNA_DEVICE_TOKEN` and, for the agent client, `ANTENNA_AGENT_TOKEN`. An explicit production `ANTENNA_BASE_URL` must match `https://mcp.tongji.sh`. Provision the board with the device credential and supply the agent credential to Codex through its environment. Keep the provisioning files and firmware binaries containing device credentials private.

In an activated ESP-IDF v6.1.1 PowerShell environment, build from the repository root. `-ProvisionFile` and `-RelayEnv` override the default input paths. Use `python -m serial.tools.list_ports -v` to identify the USB-to-UART bridge and pass its port to `-FlashPort`. The wrapper uses a separate build directory per profile.

```powershell
./scripts/firmware-build.ps1 -RelayProfile production
./scripts/firmware-build.ps1 -RelayProfile lan -ProvisionFile .local/run/provision.json
```

Set the MCP client's Streamable HTTP endpoint to the Relay's HTTPS origin or its `/mcp` path. Send the agent bearer credential. Call `list_devices` and `list_skills` or use MCP resources for discovery. A provisioned device with no accepted hello has `inventory_known: false`. An offline device retains its last confirmed inventory. Fetch the platform Skill with `get_skill` for a scoped SDK download and verify its advertised SHA-256.

For a demonstration, set `ANTENNA_DEMO_PASSWORD` to an independent secret in the Relay environment. Open `/_demo/peripherals` at the HTTPS origin and sign in as `demo`. Leave the variable empty to disable the page. SQLite stores the desired revision across restarts. Confirm the applied revision before invoking hardware. Stop the running module in the page to enable editing. GPIO assignments come from the board profile.

Follow the v2 plan for the staged rollout, including the production hardware checks. [Peripheral and recovery acceptance plan](plans/0005-native-peripherals-and-recovery.md)

Run `scripts/test-compose.sh` in a separate Compose project with its disposable volume. The smoke test attaches a simulated board under a test identity and recreates the container.

## Optional webhook delivery

Set `ANTENNA_WEBHOOK_URL` to a reachable HTTPS receiver and `ANTENNA_WEBHOOK_TOKEN` to its independent shared credential in `.env`. Apply changes with `docker compose up -d relay`. Leave both values empty to run without a receiver. The container's loopback address belongs to the container itself.

The Relay sends an authenticated JSON POST with `Idempotency-Key` set to `device_id/event_id`. The body includes `device_id`, `event_id`, `deployment_id`, `name`, `uptime_ms`, `payload` and `output_ids`. Bind the device to its authorized conversation at the receiver. Durably accept the idempotency key and associated work before replying with 2xx. A retry of the same event should return success without creating another run. The native LAN demo includes a reference receiver in `relay/cmd/webhook`.

## Back up, migrate and upgrade

Stop the Relay before copying data. Back up the **entire** mounted directory as one unit, including the SQLite database, any WAL files and `objects/`. Keep the Compose settings and credentials in a separate private backup.

```sh
umask 077
docker compose stop relay
docker compose run --rm --no-deps -T --entrypoint tar relay \
    -C /var/lib/antenna -cf - . > relay-data.tar
docker compose start relay
```

To restore, set up a **fresh, empty** Compose volume with the intended `.env`. Run the following from its project directory. For migration from the old systemd deployment, first stop the old service, archive the contents of its `ANTENNA_DATA_DIR` using `tar -C /var/lib/antenna -cf <backup-path> .`, and use that archive here. The restore runs as the container user. Request fresh short-lived file tickets after a path or operating system change.

```sh
docker compose run --rm --no-deps -T --entrypoint tar relay \
    -C /var/lib/antenna --no-same-owner -xf - < relay-data.tar
docker compose up -d relay
docker compose logs --tail=30 relay
```

To roll back, restore the previous image reference and matching Compose file, then run `docker compose pull relay` and `docker compose up -d relay`. If a release changes the on-disk format, restore its pre-upgrade backup into a fresh volume first.

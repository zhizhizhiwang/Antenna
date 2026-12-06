# Antenna

Antenna lets an MCP client deploy a native application to an ESP32-S3, interact with it while it runs, and receive physical events by webhook. The board initiates one authenticated WSS connection to a Go Relay. A downloaded module describes its own operations and continuous channels.

## Connect a board to the production Relay

The default firmware profile connects to `wss://mcp.tongji.sh/v1/device/ws`. Use an ESP32-S3-DevKitC-1 v1.1 N16R8 and an activated ESP-IDF v6.1.1 PowerShell environment. The station needs Internet access over 2.4 GHz Wi-Fi, DNS and a reachable time server.

1. Store the production Relay's existing `ANTENNA_DEVICE_ID` and `ANTENNA_DEVICE_TOKEN` in the private file `.local/production/relay.env`. Provide the corresponding `ANTENNA_AGENT_TOKEN` for MCP client acceptance. These values come from the running deployment.
2. Provide the exact hotspot `ssid` and `password` as JSON strings in `.local/run/provision.json`. Optional `ntp_server` selects a reachable time server. The production build uses the ESP-IDF public root certificate bundle.
3. Run the agent preflight and check the configured device ID. Connect the computer to the board's USB-to-UART bridge and use `python -m serial.tools.list_ports -v` to find its COM port. Replace the example `COM7` below with the identified bridge port.

   ```powershell
   python scripts/test_agent.py --env-file .local/production/relay.env --preflight
   ./scripts/firmware-build.ps1
   ./scripts/firmware-build.ps1 -FlashPort COM7
   ```

Connect the MCP client at `https://mcp.tongji.sh` or `https://mcp.tongji.sh/mcp` with an agent bearer credential. Call `list_devices` and `list_skills`, then `inspect_device` for the current board and its confirmed wiring. MCP resources expose the same snapshots and skill text. Match the online board's boot ID to the USB-to-UART serial log. [Production acceptance](docs/plans/0003-production-board-acceptance.md)

## Deploy the Relay on Linux

Run the published Relay image with Docker Compose behind a host Nginx. The image supports AMD64 and ARM64 and includes the SDK used by MCP clients. [Upgrade an existing Relay to v0.3.0](docs/cloud-deployment.md#upgrade-an-existing-relay) · [New installation and Nginx setup](docs/cloud-deployment.md#install-a-new-production-relay-on-arch-linux)

## Run the Windows LAN demo

Use an ESP32-S3-DevKitC-1 v1.1 N16R8, ESP-IDF v6.1.1, Go 1.25 or newer and a C compiler for SQLite. Activate the ESP-IDF PowerShell environment. The local setup script uses Python's `cryptography` package. The board test also uses `requests` and `websockets` with its synchronous client API.

1. Put the board and laptop on a reachable network. An iPhone hotspot needs 2.4 GHz for this board; enable Maximize Compatibility. Check the laptop's actual hotspot-facing IPv4 address with `ipconfig`. USB tethering and Wi-Fi can obtain different addresses.
2. From the repository root, generate the LAN CA, server certificate, independent bearer credentials, local firmware provisioning, and downloadable SDK. Enter the exact SSID including Unicode punctuation. The password prompt hides input.

   ```powershell
   python scripts/local_setup.py --ip <laptop-hotspot-ip> --ssid '<exact hotspot SSID>'
   ```

3. Start these services in separate terminals. The Relay listens on TCP 8443. The local event receiver listens on loopback port 8181. Each launcher builds its executable before starting it.

   ```powershell
   python scripts/run_local.py relay
   python scripts/run_local.py webhook
   ```

4. Select the LAN profile to use the local Relay URL, device credential and CA from the private provisioning file. The build uses `build/firmware-lan/sdkconfig` and the checked-in N16R8 defaults. Flashing replaces the application on the selected board. At boot it obtains network time before opening WSS. On an isolated LAN, set `ntp_server` in the private provisioning file to a reachable NTP server.

   ```powershell
   ./scripts/firmware-build.ps1 -RelayProfile lan
   ./scripts/firmware-build.ps1 -RelayProfile lan -FlashPort COM7
   ```

5. Inspect the board using MCP and run the hardware acceptance suite. The suite downloads the SDK through its scoped attachment, builds both modules, writes them to the board, and leaves the final module running. Press and release BOOT on the running board to deliver a physical event.

   ```powershell
   python scripts/test_board.py --inspect
   python scripts/test_board.py --deployments 20
   ```

The local launcher reads `.local/run/relay.json`. Configure your MCP client's Streamable HTTP endpoint as the configured HTTPS origin followed by `/mcp`, send `Authorization: Bearer <ANTENNA_AGENT_TOKEN>`, and trust `.local/run/ca.pem`. Keep the private provisioning directory on this computer. If the host address changes, repeat setup for the new address, restart the Relay, and rebuild and flash the board. Existing local tokens and the CA key are reused.

## Using the running module

Discover GPIO bindings, build profile and operations with `inspect_device`. Read the platform and peripheral skills using the returned IDs. Use `prepare_upload` and an authenticated raw HTTP PUT to transfer an ELF or binary input. Use `deploy_module` or `invoke_module`, then poll `get_job`. Fetch referenced outputs with `read_output`. The v3 SDK adds LEDC and ADC1 to the existing SPI, GPIO, RMT and USB support. The SG90 and joystick examples expose pulse width, release and joystick sampling. [Wiring and acceptance](docs/plans/0006-native-controls-and-status.md)

After 30 healthy seconds or clean completion a module becomes eligible for local boot recovery. Inspect the latest snapshot before using `stop_module`, `rollback_module` or `reboot_device`. A manual stop keeps the module disabled across reboot. An attributed module crash leaves the base firmware online for diagnosis and manual recovery. [Device protocol](docs/specs/device-protocol-v2.md)

Open the example's `board_io` duplex channel and supply its token as a bearer header when connecting to the returned WSS URL. A three-byte RGB payload controls the LED. The board streams real button state with its uptime. The onboard BOOT button on GPIO0 and RGB LED on GPIO38 are always present. Optional peripherals appear after the board confirms the operator's selection.

The running application continues locally while the Relay is disconnected. After reconnect, inspect the board for its latest boot and activation IDs before issuing commands.

The onboard RGB LED is white at idle and flashes yellow while the resident firmware receives an ELF. It turns green at application entry. Applications may change the color until they stop, when the firmware restores white.

For a wired LAN demo, run `python scripts/test_peripherals.py screen` to draw the reference pattern or `python scripts/test_peripherals.py media` to capture an image, record audio and play a short tone. These tests use the local demo password, select the peripherals and replace the current module. Each build command accepts `--cc` for a compiler outside PATH.

Use **−21 dB** speaker hardware gain for CAM12 demos on this board. Run `python scripts/test_audio_sweep.py --volume-db -21` for the 30-second speaker test. For speech, run `python scripts/test_microphone.py prepare` and then `python scripts/test_microphone.py record`. The WAV is saved under the ignored local run directory.

## Development and deployment

- [Device wire protocol](docs/specs/device-protocol-v2.md)
- [Native modules and declared peripherals](docs/adrs/0003-native-modules-and-declared-inventory.md)
- [Relay container and TLS termination](docs/adrs/0002-compose-relay.md)
- [Peripheral and recovery acceptance plan](docs/plans/0005-native-peripherals-and-recovery.md)
- [Module authoring guide](sdk/README.md)
- [Changelog](CHANGELOG.md)

Run `go test -race ./...` and `go vet ./...` in `relay/`. The tests exercise an actual HTTPS MCP client and WSS peer, SQLite persistence, event retry, transfer integrity, and scoped credentials. The board test records physical measurements in `.local/run/board-results.json`.

To exercise the distributed image locally, build it with `docker build -t antenna-relay:dev .` and run `ANTENNA_IMAGE=antenna-relay:dev bash scripts/test-compose.sh` from the repository root with Docker Compose, Go, OpenSSL, Python and Nginx installed. The test creates a temporary proxy and data volume.

For a release, move the Unreleased entries to a dated `## X.Y.Z - YYYY-MM-DD` changelog section with a one-paragraph summary. Update the default version in the Relay, Dockerfile, Compose file and deployment guide, then push the corresponding `vX.Y.Z` tag. GitHub Actions verifies each native image, publishes the multi-platform image to GHCR and creates the release with the summary and deployment link.

## License

Antenna is licensed under the Apache License, Version 2.0. The downloadable SDK includes a copy. See [LICENSE](LICENSE).


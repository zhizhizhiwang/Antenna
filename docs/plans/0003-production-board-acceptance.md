# Production firmware and Codex MCP acceptance

This document records the v1 acceptance procedure. V2 boards restore a healthy module after reset and use fresh activation IDs. [V2 acceptance plan](0005-native-peripherals-and-recovery.md)

## Firmware and device identity

Build the ESP32-S3-DevKitC-1 v1.1 N16R8 firmware against ESP-IDF v6.1.1. The production profile uses station mode, the public certificate bundle, SNTP and `wss://mcp.tongji.sh/v1/device/ws`. The LAN profile uses the configured PEM and Relay URL. Preserve the N16R8 performance settings in both builds. Check that each profile selects its own build directory and trust source.

On the Windows host, place the existing production `ANTENNA_DEVICE_ID`, `ANTENNA_DEVICE_TOKEN` and `ANTENNA_AGENT_TOKEN` in `.local/production/relay.env`. Supply the hotspot SSID and password in `.local/run/provision.json`. The board build consumes the device credential. The acceptance client authenticates with the agent credential.

## Production preflight and flashing

Use an authenticated Codex CLI and activate the ESP-IDF v6.1.1 PowerShell environment so the Xtensa compiler is visible. On a clean host, install the acceptance dependencies in a Python 3.11+ virtual environment. The byte-transfer helper uses the synchronous WebSocket client with explicit proxy selection. The versions below match the test host. For the native Codex HTTPS connection, the launcher sets `CODEX_CA_CERTIFICATE` to the configured `SSL_CERT_FILE` or the public CA bundle supplied by `certifi` when Codex has no explicit certificate setting.

```powershell
python -m pip install "mcp==1.30.0" "requests==2.34.2" "websockets==17.4" certifi
```

1. The preflight asks Codex to discover the nine native tools, call `inspect_device`, and read the SDK archive digest from the platform skill. Reading that skill creates a short-lived download ticket. The preflight records the board as online, offline or unseen.

   ```powershell
   python scripts/test_agent.py --env-file .local/production/relay.env --preflight
   ```

2. Check the production binding against the intended physical board before changing its firmware. A fresh authenticated device connection replaces an existing connection under the same ID. Resolve any conflicting live binding with the operator. An unseen ID has no snapshot. An offline board may report its previous boot ID and deployment.
3. Flash the identified board, observe the new boot ID over USB, then call `inspect_device`. Require `online: true`, the same boot ID, ESP32-S3 as the target, and the expected BOOT (GPIO0) and RGB (GPIO38) bindings. Verify the base firmware reports an empty active deployment.

   ```powershell
   ./scripts/firmware-build.ps1 -RelayProfile production -FlashPort COM6
   ```

## Live agent run

This run writes two ELF artifacts, replaces the running module, changes the physical LED and creates lasting job and object records in the production Relay. Start it on the board checked above. The test uses a transient Codex session with the production Relay configured as a Streamable HTTP MCP server. The agent token is referenced by environment variable. The native Relay tools handle device discovery, skills, job creation and results. [Codex MCP configuration](https://developers.openai.com/codex/mcp)

The local MCP helper transfers ticketed HTTP/WSS bytes and provides the agent with a workspace when its shell is unavailable. With the selected Xtensa compiler, the helper can read sources from the downloaded SDK, apply the agent's C source edits, compile the module and create the 72 KiB input. Codex supplies the implementation of the new operation and receives compiler diagnostics for any edits it needs to make.

```powershell
$compiler = (Get-Command xtensa-esp32s3-elf-gcc.exe).Source
$expectedBoot = Read-Host 'Current boot ID from USB'
python scripts/test_agent.py --env-file .local/production/relay.env --cc "$compiler" --expect-boot $expectedBoot
```

Use `--codex <path>` if the Codex executable is outside PATH. An optional `--run-dir <fresh-directory>` selects a private workspace for source, build artifacts and receipts. Treat raw tool responses containing short-lived transfer credentials as private.

| Check | Evidence required |
| --- | --- |
| Discover and build | Codex inspects the actual device, fetches the indicated platform and device skills, obtains the SDK using its download ticket and verifies its digest before compiling. |
| Baseline deployment | Upload the baseline module with verified size, target, ABI and digest. Supply the observed inventory revision and current deployment to `deploy_module`, poll `get_job`, and inspect its published operations. |
| Hot replacement | Author a new operation `rotate_rgb`, rebuild and deploy. Confirm the boot ID stays the same, the artifact hashes and deployment IDs differ, and only the new deployment advertises the operation. |
| Device readback | Apply RGB `[3, 7, 11]`, invoke `rotate_rgb`, then call `sample_once` independently. Require `[7, 11, 3]` from the device readback. |
| Binary input and output | Upload a 73,728-byte input. Invoke `echo_blob`, read its output, download the complete bytes using the issued credential, and compare length and SHA-256 to the input. |
| Duplex and control | Open one `board_io` channel, send a three-byte RGB frame and decode a five-byte BOOT sample. Complete an MCP command and verify its result while the channel is open. Take a second live BOOT sample, then use the native `close_channel` tool with the original channel ID. |
| Final state | Reset the board using EN. Match the new USB boot ID to a fresh online production snapshot with `active_deployment: null`. |

After the EN reset, copy the new `boot_id` from the serial log. Run the independent final-state check with that exact UUID.

```powershell
$bootId = Read-Host 'New USB boot ID'
python scripts/test_board.py --verify-production-boot $bootId --wait-seconds 60
```

Retain the run's source, SDK/ELF digests, job and deployment IDs, before/after boot IDs, object checks and channel observations. Record outcomes only after observing the corresponding receipts. For an ambiguous side-effecting call, inspect `get_job` and the latest device snapshot before deciding whether another action is needed.

## Bench observations on 2026-12-06 (Asia/Shanghai)

Production Relay 0.1.1 advertised all nine MCP tools. Before the first authenticated device hello, Codex received `DEVICE_NOT_FOUND` for the board and obtained the platform SDK digest through `get_skill`. An independent authenticated download of the 11,150-byte archive matched SHA-256 `e462b66cd3e4cc461acda95e830acf8e9732920a50a0517ea3dc72fdc93aa71e`.

The ESP32-S3 N16R8 joined the iPhone hotspot in station mode and synchronized its clock. The first image's TLS 1.2 handshake failed before WebSocket upgrade. A host handshake using the same production hostname confirmed a protocol-version alert with TLS 1.2 and a successful certificate-verified TLS 1.3 connection. The firmware defaults now enable TLS 1.3, and the production build checks the setting.

The final production image was 1,051,984 bytes, SHA-256 `55188690fc01d707372fb18e1440276ec040f3ed9b76b3f9fbc8d6e1e40536fc`. It obtained an IP at 2.922 s, synchronized at 4.231 s and received the authenticated Relay welcome at 6.347 s. Serial and MCP reported boot `d91e15bd-3d66-462e-b1e9-255368e66379` on `board-demo`, GPIO0 and GPIO38, and an empty active deployment. The LAN profile also compiled (983,488 bytes), and a binary inspection confirmed that each image contained its own device credential and neither contained the agent credential.

The board reported a 240 MHz CPU, 16 MiB flash and 8 MiB PSRAM. The production build selected 80 MHz QIO flash, 80 MHz octal PSRAM, compiler performance optimization and ELF execution from PSRAM.

An ephemeral Codex session called all nine production MCP tools. It read the platform and both peripheral skills, downloaded the SDK and built its baseline. The agent then supplied C edits that declared `rotate_rgb` and called the LED driver with the previous green, blue and red components. Both deployment jobs succeeded on the same USB boot.

| Image | Size | SHA-256 | Production deployment |
| --- | ---: | --- | --- |
| SDK baseline | 5,292 B | `b093e234d98e906a76c8875cffec9d9711d4b90be81e0fc6f1a638e0a470bdfc` | `dep-a4b9a27c-79d3-4ec8-a0b3-0440dfc22b2d` |
| Agent-authored module | 5,620 B | `e94dfcbf60c6e4ff12f39ac133a09493d65cdeb99a8c1c1d4aad72b141b570d1` | `dep-05b642d4-bf64-4e17-93f5-2da0e5a23f5f` |

After `set_rgb(3, 7, 11)`, the agent invoked `rotate_rgb`. A separate `sample_once` job (`job-dc003964-fee5-4f31-b426-783c71dc1dd7`) returned `[7, 11, 3]`. The 73,728-byte echo job returned output `out-d83e93d2-f8c5-441c-ad51-0ec4dba9e937`. Its ticketed download matched the input byte-for-byte and by SHA-256 (`f999e934c09185be547dbde8fc11f2c4e80bdb7b9f70e559f3bdde89464791a5`).

On channel `813498c0-e968-4372-afe1-e8d7d3fd8b41` the agent sent RGB `[4, 9, 3]` and received five-byte BOOT samples `000c0fec00` and `000c24b000`. Between those frames, the independent MCP job `job-0e7e75ec-fec4-4334-8f24-a02b0f4ec80b` returned the requested color. The native `close_channel` call acknowledged closure of the same channel. The launcher verified the durable jobs, uploaded artifacts and downloaded bytes before exiting successfully. The private run directory `.local/production/e2e/20261205T184915Z-7e3c2cab46/` contains `rotate.c`, both ELFs and the redacted `evidence.json`.

A final hardware reset via the COM6 EN line produced USB boot ID `38059bfd-1899-44f2-abdc-996dd18cfee6`. The board received its production welcome at 11.216 s. An independent `--verify-production-boot` call matched that UUID and returned `online: true` and `active_deployment: null` for `board-demo`.

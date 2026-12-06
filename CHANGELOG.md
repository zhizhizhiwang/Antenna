# Changelog

## Unreleased

## 0.3.0 - 2026-12-06

Agents can drive an SG90 servo and read a passive XY joystick using the v3 native SDK. The DevKit's RGB LED shows the application lifecycle, and the Relay continues to serve older boards and their original SDKs.

### Added

- Independent servo and joystick declarations with fixed wiring, versioned Skills and native SDK examples. The demo page uses the board's reported peripheral capabilities.
- A white idle light, yellow blink during resident-owned ELF transfers and green at application entry. Applications can override the light until they stop.

### Changed

- New ESP32-S3 firmware accepts both v2 and v3 modules, including previously qualified v2 modules restored from Flash. The v3 profile adds LEDC PWM and ADC oneshot imports while retaining host ABI v2.

## 0.2.1 - 2026-12-06

Operators can again stop the running module and save peripheral selections from a browser. Existing v0.2.0 installations need only update the Relay image.

### Fixed

- The peripheral demo page now sends a referrer policy that preserves the browser's origin on same-origin form submissions. The Relay still checks the origin and CSRF token before each operation.

### Changed

- The deployment guide covers in-place upgrades from v0.1.2 and v0.2.0, including the image pin, optional demo password and running version checks.

## 0.2.0 - 2026-12-06

Agents can discover boards and Skills from the Relay's HTTPS origin, build native modules on Linux, macOS or Windows, and drive an ST7789 display and CAM12 camera, microphone and speaker. The ESP32-S3 can restart a healthy module offline and report the cause of a module crash.

### Added

- Agents can connect at the HTTPS origin, list devices and Skills, and read device snapshots and versioned Skill text using MCP resources.
- A password-protected demo page persists optional peripheral declarations. The board confirms its applied inventory revision after boot, reconnect and edits. The onboard button and RGB LED are always present.
- Added fixed wiring and native-module Skills for a 240 × 320 ST7789 SPI panel and a composite CAM12 USB camera, microphone and speaker. The SDK includes a panel test pattern, a USB descriptor reader and a module for UVC still images and UAC1 PCM recording and playback.
- The CAM12 example supports background speech recording and WAV playback, reports frame counts and dropped packets, and exposes the speaker's hardware gain and mute controls. The demo guide uses −21 dB speaker gain on the tested board.
- The v2 SDK supports agent-owned native drivers, multi-source modules and debug ELFs. The platform Skill links directly to Espressif's compiler for Linux, macOS and Windows. Existing v1 boards can still download their SDK.
- New firmware qualifies healthy modules for two Flash slots and restores the current module on an ordinary boot. Guarded module stop, board reboot and manual rollback expose their progress as jobs. Board and job diagnostics identify the relevant deployment.

## 0.1.2 - 2026-12-06

Agents can now build ESP32-S3 modules on AMD64 and ARM64 Linux using Espressif's standalone Xtensa toolchain. The board firmware connects to the production Relay over TLS 1.3, and a native Codex acceptance workflow exercises module deployment, binary transfers and duplex control on a physical board.

### Changed

- The platform Skill and SDK guide now target Espressif's standalone Xtensa toolchain for module builds on Linux AMD64 and ARM64. They include the official archive checksums and a build recipe that runs without root privileges.
- ESP32-S3 firmware builds default to the public Relay at `mcp.tongji.sh`, negotiate TLS 1.3 and validate its certificate with the ESP-IDF root bundle. Select `-RelayProfile lan` to build with a local Relay URL and CA.

### Added

- A production acceptance workflow for Codex to discover a connected board over MCP, build and deploy a custom RGB operation, verify its device readback, and exercise bulk data and a duplex channel.

## 0.1.1 - 2026-12-06

Deploy the Relay with Docker Compose behind Nginx on AMD64 or ARM64. The published image includes the module SDK.

### Added

- An AMD64 and ARM64 Relay image with bundled skills and SDK, published to GHCR by GitHub Actions on version tags.
- Docker Compose deployment with a persistent data volume and an explicit proxy listener for host Nginx. The Arch Linux guide includes production and temporary development configurations.
- A Go Relay with nine Streamable HTTP MCP tools for device discovery, build skills, module deployment, runtime calls, binary objects and duplex channels.
- ESP32-S3-DevKitC-1 v1.1 N16R8 firmware with Wi-Fi station mode, authenticated WSS, GPIO inventory and hot replacement of resident Xtensa ELF modules.
- Persistent jobs, device reconnection and reconciliation, scoped transfer tickets, and authenticated webhook delivery with retries and event deduplication.
- A downloadable C module SDK, two BOOT/RGB examples and a digest-pinned ESP-IDF v6.1.1 container recipe.
- LAN provisioning, hardware acceptance tools, measured performance results, and a Linux deployment guide.

### Security

- The board synchronizes its clock and checks the Relay certificate's trust chain, hostname and validity dates. Agent, device and webhook credentials have separate roles.
- Local credentials, private keys, event data, build measurements and design notes under `.local/` are excluded from Git.

### Licensing

- The project and its downloadable SDK are distributed under the Apache License, Version 2.0.


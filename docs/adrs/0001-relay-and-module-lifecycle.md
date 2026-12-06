# ADR 0001. Relay topology and module lifecycle

Accepted on 2026-12-05.

## Context

A trusted agent must reprogram one ESP32-S3-DevKitC-1 v1.1 N16R8 and exchange commands, samples and events with the running program. The development laptop and board share an iPhone hotspot. The existing MVP demonstrated native Xtensa ELF execution on this hardware using ESP-IDF v6.1.1 and elf_loader 2.1.0.

## Decisions

ADR 0003 supersedes the original cold-boot and peripheral ownership decisions below for host ABI v2. [Native modules and declared peripherals](0003-native-modules-and-declared-inventory.md)

- Run a Go Relay with Streamable HTTP MCP, SQLite and a persistent object directory. The device initiates WSS to the configured Relay. Public deployments supply an externally reachable HTTPS origin.
- Authenticate the agent and device independently. The development board verifies a private LAN CA and the Relay address. Scope transfer credentials to the object or channel and its expiry.
- Keep a successfully registered ELF and its callbacks resident in PSRAM until replacement. A cold boot brings up the base firmware with a new boot ID. The agent can redeploy an immutable artifact after reconnect.
- Run hardware logic in a versioned C module. The firmware owns peripheral resources and schedules callbacks. The BOOT button and onboard RGB LED are the inventory for this assembly.
- Persist events and dispatch records together. Deliver an authenticated webhook at least once with a stable event ID. The receiving host records that ID before acknowledging delivery.
- Build the module with the installed matching Windows toolchain for board acceptance. Publish a portable SDK and a pinned Linux container recipe as a separate reproduction path.

## Consequences

A network interruption leaves local module execution intact. A reset releases the active deployment. A missing reply after a side effect requires reconciliation. Native modules share the board's address space and are intended for trusted authors. Clients consume a bounded stream separately from reliable command and event delivery.


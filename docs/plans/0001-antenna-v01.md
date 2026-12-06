# Antenna v0.1 implementation and acceptance plan

## Deliverables

Deliver the Go Relay, ESP-IDF base firmware, a downloadable versioned module SDK, two example applications, hardware skills, and LAN and cloud operating instructions. Use the onboard BOOT input on GPIO0 and RGB data on GPIO38. This board is the v1.1 assembly.

## Execution

1. Provision independent agent and board credentials and a LAN CA. Connect the board in station mode. Verify a complete authenticated inventory on first connection and reconnection.
2. Port the verified Xtensa ELF admission and loading conventions. Separate the lifetime of registered callbacks from the initialization call. Upload, deploy and invoke an actual freshly compiled example over WSS.
3. Add conditional replacement, persistent jobs and recovery, one-shot binary objects, authenticated webhook dispatch and bounded duplex channels. Ship a second module with a new operation.
4. Start from 240 MHz dual core, 16 MiB QIO flash at 80 MHz, 8 MiB octal PSRAM at 80 MHz and performance optimization. Verify effective settings at build and boot. Keep DMA buffers and task stacks in internal memory.
5. Document the board protocol, fixed build profile, operating procedures and measured results. Use focused Conventional Commits for each subsystem.

## Acceptance

- Discover the real board from MCP and inspect both bindings. Query and change a running module, verify actual state, then deploy a different ELF with a new operation while the boot ID remains stable.
- Reject a mismatched ABI before stopping the old module. Reconcile lost replies using the active deployment. A cold boot starts the base firmware.
- Round trip a binary object and validate the digest. Drive RGB through a duplex channel while receiving button samples and invoking a control operation. Exercise slow consumers, disconnect and replacement.
- Press BOOT after the initiating tool call finishes. Receive the event at a local authenticated webhook and demonstrate deduplication and retry.
- Alternate at least 20 deployments, record transfer throughput, loading time, idle and streaming command p50/p95, and internal heap watermarks. Record actual observations separately from unexecuted tests.
- Use the local ESP-IDF toolchain for board acceptance. Provide the official container digest and a Linux deployment guide. Actual cloud hosting is a subsequent deployment choice.


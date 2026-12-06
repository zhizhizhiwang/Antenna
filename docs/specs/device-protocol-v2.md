# ESP32-S3 v2 capabilities on the v1 device transport

The authenticated device WebSocket retains its existing framing and version. Each hello advertises the target, host ABI, build profile and supported features. The ESP32-S3 firmware for build profile `antenna-s3-build@3` implements `antenna-host@2` and accepts ELFs built with the v2 or v3 SDK. Older v2 boards accept only v2 ELFs. The Relay checks this compatibility at upload, deployment and recovery of a persisted activation. The original SDK remains available under its versioned Skill.

| Message | Purpose |
| --- | --- |
| `hello`, `device.status` | Supply confirmed inventory and runtime state, including `active_deployment`, `previous_deployment`, `persistence` and `last_crash`. A new boot supplies a fresh boot ID. |
| `inventory.apply` | Relay sends a monotonic `inventory_revision` and the full selected `peripheral_ids`. The board supplies the fixed wiring. |
| `inventory.result` | Board returns the revision and the applied `peripherals`, or an error. A newer pending desired revision remains pending until confirmed. |
| `module.stop`, `module.rollback`, `device.reboot` | Guarded operational jobs carry `expected_boot_id`, nullable `expected_active` and request identity. Rollback also checks `expected_previous` and receives a fresh deployment ID. |
| `module.result` | Operational acknowledgment. A reboot completes after a different boot ID is reported. If the reboot interrupts delivery of its ordinary acknowledgment, the next hello can supply `last_control` matching the request ID, job ID and originating boot ID. |
| `job.diagnostic` | A bounded diagnostic for a job carries `job_id`, `level`, `message` and `uptime_ms`. A recent fault snapshot is also available after reconnect. |

## Inventory and discovery

GPIO0 BOOT and GPIO38 RGB are mandatory. The optional IDs are `st7789_gmt020`, `cam12_usb`, `servo_sg90` and `joystick_xy`. The hello's `supported_peripheral_ids` lists the IDs the firmware can configure. The confirmed `peripherals` list reports the operator's applied selection. For older firmware that omits the capability list, the Relay uses the four original IDs. The first board boot has only mandatory peripherals. The Relay records desired state in SQLite and the device restores the last confirmed selection locally while disconnected. The demo page locks editing during module execution. A stale edit fails without replacing a newer selection.

Authenticated MCP clients discover device snapshots at `antenna://devices/<device_id>` and versioned Skill text at `antenna://skills/<category>/<name>@<version>`. `list_devices` includes the provisioned ID before its first connection. Use `get_skill` to obtain transferable attachment credentials.

## Module qualification

The device runs its application worker before joining Wi-Fi. A candidate qualifies after 30 healthy seconds or explicit successful application completion. The Flash update protects the incumbent verified image, checks the new written bytes and commits the catalog transition. The two-slot capacity can leave one healthy image if power fails during the oldest-slot overwrite.

Reboot and rollback create a fresh activation identity. Channels and invocations bind to their activation. A module-attributed crash quarantines the faulty version and returns to the base firmware. A deliberate stop disables automatic restart until a deployment or explicit rollback. Build with the SDK's `--debug` option to retain a matching executable for translating module addresses.

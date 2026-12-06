# Antenna v0.1 acceptance observations

## Bench

The board is an ESP32-S3-DevKitC-1 v1.1 N16R8 with the onboard BOOT input at GPIO0 and RGB data at GPIO38. The Windows host uses the ESP-IDF v6.1.1 Xtensa toolchain. The generated firmware configuration enables 240 MHz CPU operation, 16 MiB quad flash at 80 MHz, octal PSRAM at 80 MHz, compiler performance optimization and ELF execution from PSRAM.

On December 6, 2026 (Asia/Shanghai), the flashed firmware joined the iPhone hotspot in station mode. DHCP assigned the board `172.20.10.14/28` with gateway `172.20.10.1`. The board established authenticated WSS to `172.20.10.6:8443`, the computer's iPhone USB adapter address. The Wi-Fi receive block-ack window was 32 and the lwIP TCP receive window was 65,535 bytes.

## Host and protocol checks

The native ESP-IDF compiler built both SDK examples. The baseline image is 5,292 bytes and the extended image is 5,644 bytes. Both carry the compatibility marker and target Xtensa as ELF32 little-endian shared objects.

The Go regression used the official MCP SDK over HTTPS and a simulated board on a separate TLS WebSocket. Three race-enabled runs passed. The suite exercised chunk offsets and bytes, a lost deployment acknowledgement reconciled on reconnect, an uncertain invocation retained without replay, duplicate request IDs and mismatched credentials. Duplicate physical-event messages produced two device acknowledgements and one durable event. A webhook returned 503 on its first attempt, then received the same idempotency key and payload on the successful retry.

A delayed stream consumer retained the newest eight of 32 telemetry frames. The client sent a binary input through the same channel, and the next boot invalidated earlier channel credentials and invocation targets.

## Final firmware acceptance

The final flashed image had SHA-256 `1a5082020de1cbffced7639edc43d0d7ae554f3aba68e94a2204b1b0066f95ae` and enabled `CONFIG_MBEDTLS_HAVE_TIME_DATE`. The board obtained time over SNTP and received the authenticated Relay welcome 6.751 s after boot. The following measurements come from a complete rerun on this image.

The test substituted an expired server leaf signed by the same trusted CA, with the same IP identity and public key. The board reported an X.509 verification failure. The test server received the peer's TLS `certificate expired` alert. Restoring the valid leaf brought the same boot and deployment back online within 5.91 s.

The distributed SDK archive includes the canonical Apache License, Version 2.0. Its SHA-256 is `b2f38c5850a190821b6b7e030deb6b8dc16219fc017f641cf4c708ffad4dbe8b`. An authenticated download and clean rebuild reproduced both hardware-tested module hashes.

All 20 alternating deployments completed with distinct IDs and the same boot ID, `46928dd5-0b14-4282-9379-f9bf0d263439`. The extended module remained active as `dep-e0bbc5ed-e968-44a1-804e-a9fb48a2b8db`. The SDK was downloaded through MCP's attachment ticket and built during the test. The archive used for both physical runs had SHA-256 `b6a836f2a0649a59c382518cc4110e901572512ab35e3e96e85a328ce3a7add0`.

| Measurement | p50 | p95 | Samples |
| --- | ---: | ---: | ---: |
| Relay-to-board verified ELF transfer | 206.5 ms | 327 ms | 20 |
| Relay dispatch to module activation acknowledgement | 44 ms | 98 ms | 20 |
| Board-side loading and activation | 7 ms | 7 ms | 20 |
| Idle MCP command to completed result | 104.9 ms | 131.2 ms | 20 |
| MCP command to completed result during duplex streaming | 98.0 ms | 132.8 ms | 20 |

Small-ELF aggregate throughput was 24.70 KiB/s. The internal heap low watermark reported across the activations reached 142,496 bytes. Post-activation internal free memory ranged from 193,895 to 195,655 bytes and the largest free internal block ranged from 120,832 to 122,880 bytes.

The incompatible ABI check preserved the active deployment. The running module accepted a 100 ms sample period, returned BOOT state in five-byte channel frames, applied the three incoming RGB bytes, and reported the applied values through an independent MCP call. The extended module inverted the requested RGB values to `[3,5,7]`. The 73,728-byte binary echo took 1.459 s from input upload through result download. The 1,048,576-byte limit test took 10.732 s over the same path. Both returned identical bytes and SHA-256 values to their inputs. Local evidence is in `.local/run/board-results.json` and `.local/run/boundary-results.json`.

## Initial hardware run

The test discovered all nine MCP tools, read both onboard peripheral skills, downloaded the SDK through its scoped ticket, verified the ZIP's SHA-256 and compiled its two examples with ESP-IDF v6.1.1 for Windows. The board loaded the resulting ELF files 20 times in alternation. All 20 deployment IDs were distinct, and the boot ID stayed `443239b9-b018-4e48-ae96-c8eba26272a3`. The final deployment was `dep-d4ffc8ab-564c-4bac-a8be-c9937ea8f787`.

| Measurement | p50 | p95 | Observations |
| --- | ---: | ---: | --- |
| Module transfer | 245 ms | 676 ms | 20 transfers of 5,292 or 5,644 bytes, including the board's acceptance and verification replies |
| Module activation | 72.5 ms | 228 ms | Relay dispatch to receipt of the board's initialization result |
| Board-side load and activation | 7 ms | 7 ms | Per-deployment device timer, observed range 6–7 ms |
| Idle `sample_once` | 89.2 ms | 127.2 ms | 20 MCP submissions to completed job readback |
| Streaming `sample_once` | 104.1 ms | 140.5 ms | 20 calls during a live duplex channel with a 100 ms sample interval |

Aggregate small-ELF throughput was 16.15 KiB/s, calculated from total module bytes divided by total transfer time. The first activation reported a 163,660-byte internal heap low watermark. The lowest watermark across the run was 136,196 bytes. Free internal heap after activation ranged from 194,031 to 195,759 bytes. The largest free internal block remained between 120,832 and 122,880 bytes.

The baseline applied a new 100 ms sample interval and reported it on a second call. An incompatible ABI declaration was rejected and the active deployment ID stayed the same. A 73,728-byte input completed an upload, board invocation, output upload and authenticated result download in 1,537 ms. Byte comparison and SHA-256 matched the input. The duplex client sent RGB `[4,9,3]`, received a five-byte BOOT frame and confirmed the RGB values by calling the module. Only the extended module advertised `invert_color`; it changed `[252,250,248]` to `[3,5,7]`. The LED confirmation used the module's readback after a successful RMT transfer.

The same running module then echoed the full advertised 1,048,576-byte object limit. Upload through authenticated output download took 12.054 s. A byte-for-byte comparison and SHA-256 check succeeded and the deployment and boot IDs stayed unchanged. The 1 MiB payload SHA-256 was `fbbab289f7f94b25736c58be46a994c441fd02552cc6022352e3d86d2fab7c83`.

The tested SDK archive SHA-256 was `b6a836f2a0649a59c382518cc4110e901572512ab35e3e96e85a328ce3a7add0`. The 73,728-byte payload SHA-256 was `f999e934c09185be547dbde8fc11f2c4e80bdb7b9f70e559f3bdde89464791a5`. First-run data is stored locally in `.local/run/board-results-initial.json` and `.local/run/boundary-results-initial.json`. The container digest was verified against Docker Hub. The physical run used the native Windows compiler.

## Physical events and recovery on the initial firmware

The operator pressed BOOT seven times with the local webhook receiver stopped. The Relay persisted seven distinct `button_pressed` events. Restarting the Relay preserved all seven pending records. The running board reauthenticated within 3.06 seconds, with its original boot ID and deployment intact.

After the receiver restarted, each event was delivered and each idempotency key had one stored receipt. Replaying the first actual event with its original key returned HTTP 204. The receipt count stayed at seven.

The operator power-cycled the board's USB connection. MCP first returned an offline snapshot with the previous deployment. A fresh authenticated hello reported boot ID `10d589fd-8f10-42b9-8eac-a4c726a6273e` and an empty active deployment. The Relay redeployed the existing extended artifact without another upload. The new module accepted an RGB command and returned the requested components (3, 8, 0).

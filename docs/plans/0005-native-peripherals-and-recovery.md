# Discoverable MCP and persistent native modules

1. Upgrade the Relay first. Open the HTTPS origin in a browser and as an MCP endpoint. Check authenticated resource and tool discovery, the older board profile and a ticketed SDK download.
2. On a DevKitC-1 v1.1 N16R8, use the USB-to-UART bridge for flashing. Reserve native USB D−/D+ on GPIO19/20. Flash the matching v2 partition table and firmware. Check the new boot ID over serial and the device link.
3. With an idle board, select the screen or camera on the operator page, save and verify that the device applies the desired revision. Repeat across Relay restart, disconnected board and conflicting edits. Verify the active module locks edits and manual stop unlocks them.
4. Have an agent fetch a platform SDK and build a native module. Check the GPIO/RMT examples, SPI display bars and the active USB configuration returned by the S3. Test capture, recording and playback on the descriptors actually observed. Record physical and operator observations separately.
5. Test a healthy deployment, early clean completion, normal reboot without the network, a guarded stop across reboot and explicit rollback. Verify a faulty application is quarantined. Exercise interrupted Flash writes on a test unit with a controllable supply, including loss before and after metadata commit.
6. Deploy the production Relay using the operator's existing Compose process. After the matching firmware comes online, repeat discovery and the physical checks against the production origin.

## Development board observations on 2026-12-06

- The Windows host flashed the DevKitC through its CP210x USB-to-UART bridge. The S3 joined the iPhone hotspot and connected to the LAN Relay over verified TLS.
- The operator page enabled the panel and the board acknowledged the wiring. A native ELF transmitted 153,600 bytes to the panel. After correcting a wiring error and reinitializing the ST7789, the operator observed the three colour bands and white orientation mark.
- The S3 read the CAM12's 484-byte configuration over its native USB host. It exposed five interfaces, MJPEG video and mono PCM16 capture and playback at 16 kHz. The configuration descriptor SHA-256 was `629767f47fedb7ab3faf54f290e439b24f04be0e137f345973e035b1cc0e60f8`.
- A standalone agent module on the S3 captured a JPEG. The acceptance client decoded it to 480 × 320 RGB. A half-second WAV contained 8,000 frames, 3,759 nonzero samples and a peak absolute amplitude of 8,355. The S3 completed all 8,000 samples of a separate 660 Hz test tone through the speaker endpoint.
- Standalone builds of the display and camera probe matched byte for byte on Windows x64 and Arch Linux x64.
- The speaker's feature unit reported a minimum gain of −37 dB on the tested module. At −18 dB the operator confirmed a continuous 30-second sweep from 0 to 8 kHz. After Flash qualification, USB reported all 480,000 mono samples played with zero dropped packets.
- A 1.5-second 441 Hz tone at −23 dB completed with all 24,000 frames and zero dropped packets. The operator found −18 dB too loud and −23 dB slightly quiet, and selected −21 dB for future demos.
- The microphone produced a complete 12-second speech WAV with 192,000 mono PCM16 frames and zero dropped packets. The operator's speech, transcript, images and provisioning material remain in local acceptance artifacts.
- A confirmed ELF restored with a fresh activation after reboot. A new input bound to that activation produced a 73,728-byte echo with matching SHA-256, followed by a successful manual rollback and a stop that survived another reboot.
- A one-shot module returned 12,288 verified bytes and completed cleanly. On a subsequent boot its entry point ran at 72 ms, Wi-Fi initialized at 78 ms, and the first WSS connection completed at 7,711 ms. A deliberate fault was associated with the original job, artifact and deployment. The saved PC resolved to the fault fixture's source line. The base firmware waited for a manual rollback, which restored a healthy application.
- The catalog failure-injection test exercised 14 interruption points using two full 1 MiB images. The test uses the firmware storage algorithm with simulated Flash and NVS. Intentional physical power cuts during programming were not part of the board run.

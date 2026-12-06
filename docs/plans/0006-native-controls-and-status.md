# SG90, joystick and RGB status acceptance

Use the ESP32-S3-DevKitC-1 v1.1 N16R8. The five new signal and supply pins are adjacent on the header. Each optional device also needs ground.

| Peripheral lead | DevKit connection | Behavior |
| --- | --- | --- |
| SG90 signal | GPIO16 | 50 Hz hardware PWM, 1000–2000 µs pulses |
| SG90 supply and ground | Rated servo supply and common GND | Size the supply for the connected servo, including its stall current |
| Joystick VRx | GPIO6 | ADC1 channel 5 |
| Joystick VRy | GPIO7 | ADC1 channel 6 |
| Joystick SW | GPIO15 | Active low, internal pull-up during sampling |
| Joystick supply (often marked +5V) | GPIO17 | Switched 3.3 V for the passive double-potentiometer module |
| Joystick GND | GND | Shared return |

The joystick power arrangement is specific to two passive 10 kΩ potentiometers and a switch. At 3.3 V the potentiometers together draw about 0.66 mA. The example waits for the rail to settle before reading the two 12-bit channels, then disables the switch pull-up and lowers the rail. Use only 3.3 V on the ADC pins.

1. Upgrade the Relay, then flash the production firmware using private provisioning. A native USB Serial/JTAG cable uses GPIO19/20. Disconnect CAM12 for this path. Use the UART bridge when the camera occupies those pins.
2. Inspect the new boot ID, `antenna-host@2` and `antenna-s3-build@3`. Stop any running application with its observed boot and deployment IDs. On the demo page select the physically connected peripherals and wait for the board to confirm the revision.
3. With the servo unloaded, run the SDK example. Check for a small motion near the center followed by release. A successful operation confirms the board programmed PWM. Physical motion requires observation.
4. Rest the joystick at center, move both axes through their travel, then press and release the switch during sampling. Record the observed ranges and both switch states. Orientation depends on how the module is mounted.
5. Check white at idle, yellow during an ELF transfer from idle, green when the example starts and white again after stop. A short transfer may produce only one visible yellow frame. To check application ownership, change the LED through the RGB example and verify that the application color holds until stop.

Run the production hardware test from an activated toolchain with `python scripts/test_controls.py --expect-boot <boot-uuid>`. The test obtains the SDK through MCP, builds both examples, commands the servo at 1500, 1450, 1550 and 1500 µs, releases PWM, then samples the joystick for 30 seconds. It stops each example after the test. Use the positional argument `servo` or `joystick` to repeat one test. The capture directory printed at startup contains the sampled values and their elapsed times.

## Production board results, 2026-12-06

The N16R8 DevKit was flashed with v0.3.0 over USB Serial/JTAG. A watchdog reset started the application after the initial RTS reset left the chip in download mode. The serial boot ID matched the first authenticated production snapshot. A Codex client discovered 14 MCP tools and obtained the SDK attachment metadata. The hardware test downloaded and verified the archive. The board confirmed the display, servo and joystick selection with the camera unplugged.

| Check | Board or operator observation |
| --- | --- |
| Passive joystick | 88 samples in a 65-second window. Both axes reached 0 and 4095. The switch was pressed in 7 samples and released in 81. The final released sample read X = 1947 and Y = 1889. |
| SG90 | The operator observed two distinct movements with the replacement servo. GPIO16 input feedback recorded 20 PWM cycles across the 1500, 1450, 1550 and 1500 µs commands. The measured period bounds were 19,996–20,004 µs. The test commanded neutral, released PWM and stopped the module. |
| RGB lifecycle and v2 compatibility | Starting from idle white, the board loaded a v2 ELF on the v3 firmware, verified all 96 KiB of application data and ran its RGB operation. The operator saw flashing yellow during transfer, green at entry, purple under application control and white again after stop. |

The previously installed camera module returned a stop error with the camera disconnected. The resident firmware restarted and came back idle with automatic module startup disabled. During a separate 320 KiB payload test the device link disconnected once and resumed with the same boot ID. A second 320 KiB test completed in 3.7 seconds, verified all 327,680 payload bytes on the board and stopped cleanly. The cause of the first disconnect remains undetermined.

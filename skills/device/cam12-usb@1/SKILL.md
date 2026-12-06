# CAM12-720P-V2 · camera, microphone and speaker

The operator declares the four-wire CAM12 assembly as a single peripheral. The S3 is the USB host. Connect D− to GPIO19, D+ to GPIO20, GND to the common ground and VBUS to a verified 5 V downstream supply. The speaker and microphone connect to the camera board. Use the DevKitC USB-to-UART bridge for flashing and logs. Confirm the camera cable's pin labels or pinout before applying power. [S3 USB hardware design](https://docs.espressif.com/projects/esp-hardware-design-guidelines/en/latest/esp32s3/schematic-checklist.html) · [DevKitC schematic](https://dl.espressif.com/dl/schematics/SCH_ESP32-S3-DevKitC-1_V1.1_20221130.pdf)

Build `python build.py peripherals/cam12_probe.c` from the SDK and invoke `read_descriptors` after USB attachment. It returns VID/PID, interface count and the complete active configuration descriptor. On the tested CAM12 board the S3 observed five interfaces, UVC 1.0 MJPEG on bulk IN endpoint 0x81, and UAC1 mono 16-bit PCM at 16 kHz on microphone IN 0x82 and speaker OUT 0x03. The S3 operates at full speed. Select modes from the descriptors for the connected unit.

Build `python build.py --debug peripherals/cam12_media.c`, deploy and call `media_info`. Use `capture_photo` for one image, `record_audio` with `{"duration_ms":500}` for a short WAV, or `play_audio` with a matching PCM WAV uploaded as a deployment input. Use `read_output` for returned media. Small images appear as MCP image content, and large results supply a download ticket.

For playback on the demo board, use the operator's preferred speaker hardware gain of **−21 dB**. Call `set_speaker_level` with `{"volume_db256":-5376}` and confirm the value with `get_speaker_level`. USB Audio Class expresses gain in units of 1/256 dB.

For longer playback upload the verified WAV, call `start_playback` with its input ID, and poll `playback_status` until completion. Wait for the board's persistence state to become `confirmed` before timing a continuous sweep. Flash programming can delay servicing isochronous USB transfers. Check the completed frame count and dropped packets.

For speech, call `start_recording` with `{"duration_ms":12000}`, poll `recording_status` and fetch the WAV with `read_recording` and `read_output`. The module retains one completed recording in PSRAM until the next recording or unload. Process the returned PCM on the agent host. The device reports the number of captured frames and isochronous packet losses.

On the matching rear layout with the four-pin USB socket at the lower right, the lower-left two-pin socket is labelled OUT+ / OUT− for the speaker. The microphone uses the upper-right socket. Check the markings on the actual assembly before applying power. [Rear silkscreen photo](https://i.ebayimg.com/images/g/QYMAAeSwvuBqs4tb/s-l1600.webp)

| Operation | Negotiation and evidence |
| --- | --- |
| Single image | For UVC, choose an advertised MJPEG frame and interval, probe/commit the negotiated settings and select the matching streaming alternate setting. Accumulate payloads for one complete frame within `max_blob_bytes`, reject frame errors and return it through `antenna_output("image/jpeg", ...)`. Download via `read_output` and decode the actual JPEG. |
| Short recording | For USB Audio, choose a supported PCM format on an audio streaming IN endpoint. Capture a bounded interval, record the negotiated rate, channels, width and actual sample count, then return a WAV file as `audio/wav`. Play back the recording or measure a known sound. |
| Short playback | Upload a short PCM test clip as a deployment input. Use a supported OUT alternate setting and honour the endpoint's synchronization requirements. Start at low volume. Report actual submitted samples and confirm the tone at the external speaker. |

Package device-specific drivers in the module. Service USB events without blocking Antenna's callback worker, bound transfer waits, and drain/cancel transfers before releasing each claimed interface on stop or unplug. Return a diagnostic with the observed descriptors if a function lacks a compatible interface. The CAM12 silkscreen alone does not specify a class, format or sample rate. [Espressif UVC host](https://components.espressif.com/components/espressif/usb_host_uvc) · [Espressif UAC host](https://components.espressif.com/components/espressif/usb_host_uac)

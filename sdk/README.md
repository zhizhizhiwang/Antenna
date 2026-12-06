# Antenna ESP32-S3 module SDK v3

This kit targets `antenna-host@2` and `antenna-s3-build@3` on an ESP32-S3. Inspect the board for its target, host ABI and current build profile. Profile 3 includes native LEDC PWM and ADC one-shot drivers. A profile 3 board also accepts profile 2 artifacts built with the same host ABI. When uploading a profile 2 artifact, pass `build_profile: "antenna-s3-build@2"` to match the ELF. An older board can use the frozen SDK associated with its own profile.

## Build

Install Espressif's Xtensa toolchain and add `xtensa-esp-elf/bin` to PATH. With an ESP-IDF v6.1.1 checkout, use `python tools/idf_tools.py install xtensa-esp-elf@esp-15.2.0_20251204`. Standalone Linux, macOS and Windows hosts can extract the official archive for their architecture. The platform Skill lists the asset and SHA-256 for each host. [Official tool installation](https://docs.espressif.com/projects/esp-idf/en/v6.1.1/esp32s3/api-guides/tools/idf-tools.html) · [Pinned Espressif manifest](https://github.com/espressif/esp-idf/blob/v6.1.1/tools/tools.json#L169-L241)

```text
python build.py examples/button_rgb.c
python build.py peripherals/st7789.c
python build.py peripherals/cam12_probe.c
python build.py peripherals/sg90.c
python build.py peripherals/joystick.c
```

Use `--cc` for a compiler outside PATH. To link sources together and retain debug information use `python build.py --name my_app --debug main.c driver.c`. Upload the stripped `.app.elf` from the output directory and keep its matching `.debug.elf` locally. Check the device-reported compatibility tuple, byte count and SHA-256 with `prepare_upload`. Deploy using the observed active deployment and inventory revision.

## Write a module

Include `antenna_host.h` and register a callback table and manifest in `app_main`. The worker serializes module callbacks. Read invocation inputs while the handler is running. Use `antenna_output` for binary results, `antenna_emit` for events and `antenna_channel_send` for frames. Native worker tasks can communicate back to this thread using queues. `antenna_finish()` requests normal completion after the current callback returns.

Use the matching IDF declarations and the exported symbols in `exports.def`. Application code can also implement its own drivers, access SoC registers, or link compatible PIC sources into the ELF. PSRAM-resident module code requires the flash cache and cannot serve an interrupt that must run while caches are disabled. Release peripherals, wait for DMA and join worker tasks in `stop`. Returning a failure requests controlled recovery.

A new module qualifies for Flash after 30 seconds of healthy execution or its own successful completion. An ordinary restart can restore it offline. An explicit stop suppresses restoration, and an attributed module crash leaves the base firmware available for diagnosis and manual rollback.

## Exercise the samples

| Operation | Arguments | Result |
| --- | --- | --- |
| `sample_once` | `{}` | Physical BOOT level as a `pressed` boolean, board uptime in milliseconds, effective sampling period, and last applied RGB values. |
| `set_period` | `{"period_ms":500}` | Applies 100 to 60000 ms and returns the state. The default is 250 ms. |
| `set_rgb` | `{"red":8,"green":12,"blue":16}` | Applies 0 to 255 per channel and returns the state after the RMT transfer. |
| `echo_blob` | `{}`, one uploaded input ID | Binary output with identical contents, and a JSON `size_bytes` count. |
| `invert_color` | `{}` | The plus sample computes 255 minus each RGB channel, applies it and returns the state. |

Both samples emit `button_pressed` with `{"pressed":true}` after a new physical BOOT press has remained stable for at least 40 ms. Release the button before pressing it again.

For a confirmed `servo_sg90`, the `sg90` sample starts with GPIO16 low. Call `set_pulse_us` with `{"pulse_us":1500}` to start 50 Hz PWM, or `release` with `{}` to stop it. The supported range is 1000 to 2000 µs. For a confirmed `joystick_xy`, call `read_joystick` with `{}`. It powers the passive joystick briefly from GPIO17, samples ADC1 on GPIO6 and GPIO7 and reads the active-low switch on GPIO15. The result contains `x_raw`, `y_raw` and `pressed`.

On the `board_io` duplex channel, send exactly three unsigned bytes in red, green, blue order. Each outgoing sample contains five bytes, a four-byte big-endian unsigned board uptime in milliseconds followed by a single debounced BOOT byte (0 released, 1 pressed). Sampling starts on the first tick after opening the channel and follows the current period. Reliable events and commands use the device control path.

The loader relocates the compiled module and resolves its host symbols when the board activates it. [ESP ELF Loader 2.1.0 reference](https://components.espressif.com/components/espressif/elf_loader/versions/2.1.0/readme)

## Docker build appendix

From the extracted SDK root, the pinned ESP-IDF v6.1.1 image can build both bundled samples into the mounted `build/` directory. [Espressif container guide](https://docs.espressif.com/projects/esp-idf/en/v6.1.1/esp32s3/api-guides/tools/idf-docker-image.html)

```sh
docker run --rm -v "$PWD:/sdk" -w /sdk \
  espressif/idf:v6.1.1@sha256:2b4f966c37eaedc19542b0637a5f850b2eff9478d8e858192aa0073d92c2dc91 \
  python build.py
```

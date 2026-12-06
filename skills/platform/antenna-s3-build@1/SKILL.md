# Build and deploy an Antenna module

Build profile `antenna-s3-build@1` targets the Xtensa ESP32-S3 and C ABI `antenna-host@1`. The base firmware uses ESP-IDF v6.1.1 and Espressif elf_loader 2.1.0. Download the SDK attachment with its bearer download token, verify the returned SHA-256, and extract it to a fresh directory.

## Install and build

Use Espressif's native Xtensa compiler for ESP-IDF v6.1.1. In the IDF checkout, run `python tools/idf_tools.py install xtensa-esp-elf@esp-15.2.0_20251204`. For a standalone Linux, macOS or Windows host, extract the official host archive, verify the manifest SHA-256, and add its bin directory to PATH. From the extracted v1 SDK run `python build.py examples/button_rgb.c`. [Official tool installation](https://docs.espressif.com/projects/esp-idf/en/v6.1.1/esp32s3/api-guides/tools/idf-tools.html) · [Pinned asset manifest](https://github.com/espressif/esp-idf/blob/v6.1.1/tools/tools.json#L169-L241)

## Deploy and invoke

Start with `examples/button_rgb.c`. The SDK supplies the exported declarations in `include/antenna_host.h`, the compatibility marker, and the Xtensa PIC linker options. Register a manifest and a callback table from `app_main`. Keep callbacks bounded. Schedule periodic work in `tick`. All borrowed input buffers expire when the handler returns.

1. Call `inspect_device` and confirm the target, build profile, ABI and wiring. Follow each peripheral skill for its physical interface.
2. Call `prepare_upload` with kind `elf`, the actual byte count, SHA-256, media type and device compatibility values. PUT the raw ELF using the returned upload token. Save the resulting artifact ID.
3. Call `deploy_module` with the observed active deployment (JSON null on the first installation), inventory revision and a unique request ID. Poll `get_job` until terminal. Read the returned operation schemas and named channels.
4. Use `invoke_module` and `get_job` to send JSON and read results. To pass arbitrary bytes, prepare an `input` upload for this deployment, PUT the data and supply its ID with the invocation. Retrieve completed output IDs with `read_output`.
5. The examples declare the duplex `board_io` channel. Open it, connect with the returned bearer token, and send binary messages of three bytes in red, green, blue order. The board emits five-byte samples containing a big-endian uptime in milliseconds and one BOOT state byte. Close the channel when finished.

A complete example also emits `button_pressed` on a debounced edge. The second source adds the `invert_color` operation. Compare deployment IDs and artifact digests after replacing the running application.


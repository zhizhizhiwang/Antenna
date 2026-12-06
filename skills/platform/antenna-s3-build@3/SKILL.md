# Build an ESP32-S3 module

Use this Skill for a board reporting `antenna-s3-build@3` and `antenna-host@2`. Read its confirmed inventory and fetch this Skill with `get_skill` for the scoped SDK download. Check the attachment's SHA-256 before extracting it.

## Install the compiler

Use Espressif's [getting started guide](https://docs.espressif.com/projects/esp-idf/en/v6.1.1/esp32s3/get-started/index.html). In an ESP-IDF v6.1.1 checkout, the official installer can install just the matching compiler:

```text
python tools/idf_tools.py install xtensa-esp-elf@esp-15.2.0_20251204
```

Activate the IDF environment or add the installed `xtensa-esp-elf/bin` directory to PATH. In a standalone sandbox, download and extract the official archive for the host and add the same directory to PATH. These checksums come from the [v6.1.1 tools manifest](https://github.com/espressif/esp-idf/blob/v6.1.1/tools/tools.json#L169-L241).

| Host | Espressif archive | SHA-256 |
| --- | --- | --- |
| Linux x64 | [tar.xz](https://github.com/espressif/crosstool-NG/releases/download/esp-15.2.0_20251204/xtensa-esp-elf-15.2.0_20251204-x86_64-linux-gnu.tar.xz) | `3d50f5cd5f173acfd524e07c1cd69bc99585731a415ca2e5bce879997fe602b8` |
| Linux ARM64 | [tar.xz](https://github.com/espressif/crosstool-NG/releases/download/esp-15.2.0_20251204/xtensa-esp-elf-15.2.0_20251204-aarch64-linux-gnu.tar.xz) | `c8a8255009803036ba3def98a97a7134ee5a8ac5db048425e126fcf07f27ce1c` |
| macOS Intel | [tar.xz](https://github.com/espressif/crosstool-NG/releases/download/esp-15.2.0_20251204/xtensa-esp-elf-15.2.0_20251204-x86_64-apple-darwin.tar.xz) | `96da1fcf01e2ac89819d1e336ca9e27762c35ea120627b89de8fd482f42c54f8` |
| macOS Apple Silicon | [tar.xz](https://github.com/espressif/crosstool-NG/releases/download/esp-15.2.0_20251204/xtensa-esp-elf-15.2.0_20251204-aarch64-apple-darwin.tar.xz) | `68d3fb1e75c6bb1b88c6a2c74977abd51efd09b560a99149bafdcf403cb21941` |
| Windows x64 | [zip](https://github.com/espressif/crosstool-NG/releases/download/esp-15.2.0_20251204/xtensa-esp-elf-15.2.0_20251204-x86_64-w64-mingw32.zip) | `efa1e337b5f64239674bf755b767969cbba7f4e66fe7c6ab8d19b650f56012a9` |

## Build and operate

From the extracted SDK, run `python build.py --debug examples/button_rgb.c`. The optional `peripherals/sg90.c` and `peripherals/joystick.c` examples use native LEDC PWM and one-shot ADC. Build the matching sample only for confirmed wiring. Keep the local `.debug.elf` for crash symbolization. Upload the deployable `build/button_rgb.app.elf` with `prepare_upload`, then call `deploy_module` with the reported ABI, inventory revision and expected active deployment as required by each tool. Poll `get_job`. A fresh `inspect_device` returns the available operations and channels.

Use the shipped IDF headers, native symbol catalog and the pin map in the device Skill to implement drivers directly. Drain transfers, release peripherals and stop worker tasks in the module stop callback. The Antenna register, result, event and channel APIs run on the serialized module worker. To end a one-shot program, call `antenna_finish()` after registration or from an application callback. A successful return from `app_main` following registration starts a resident module.

Use `invoke_module` for a single operation. Binary inputs use scoped uploads, and completed outputs use `read_output`. Continuous traffic uses a named channel. Use `get_job` for device diagnostics and `inspect_device` after reconnect to obtain the current boot and deployment IDs.

# DevKitC-1 addressable RGB LED

This assembly has one addressable RGB LED driven by a single data signal on GPIO38. Verify the binding from `inspect_device`. Firmware owns the RMT resource and translates logical RGB into the LED's wire order. Call `antenna_led_set(red, green, blue)` with one byte per component and check its return value. For an initial visual test use RGB (8, 0, 0). The example module also accepts a three-byte RGB frame on the duplex channel.

See the [v1.1 board schematic and pin table](https://docs.espressif.com/projects/esp-dev-kits/en/latest/esp32s3/esp32-s3-devkitc-1/user_guide_v1.1.html).


# DevKitC-1 BOOT pushbutton

On the selected ESP32-S3-DevKitC-1 v1.1 assembly, the normally open BOOT button pulls GPIO0 low when pressed. Read its GPIO from the device inventory. During normal operation `antenna_button_pressed()` returns 1 when pressed and 0 when released. The SDK sample requires a stable transition for 40 ms before emitting `button_pressed`. Release the button before resetting or flashing so the strapping input permits a normal boot.

See the [Espressif board guide](https://docs.espressif.com/projects/esp-dev-kits/en/latest/esp32s3/esp32-s3-devkitc-1/user_guide_v1.1.html).


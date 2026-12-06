# DevKitC-1 BOOT button

The onboard button pulls GPIO0 low. Configure it as an input with a pull-up using the native IDF GPIO driver. Read `gpio_get_level(GPIO_NUM_0) == 0`. The SDK button example debounces the signal for 40 ms before emitting `button_pressed`. Release BOOT during reset to start the application. [DevKitC-1 v1.1 guide](https://docs.espressif.com/projects/esp-dev-kits/en/latest/esp32s3/esp32-s3-devkitc-1/user_guide_v1.1.html)

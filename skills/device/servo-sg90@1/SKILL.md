# SG90 servo on GPIO16

Use this sample when `inspect_device` lists `servo_sg90` with `binding.signals.pwm.gpio` equal to 16 and build profile `antenna-s3-build@3`. Connect the servo signal to GPIO16. Connect its supply to the specified servo power source and tie its ground to board ground. The original SG90 analog is rated at 4.8 V. [Tower Pro SG90 analog](https://towerpro.com.tw/product/sg90-analog/)

Build `python build.py peripherals/sg90.c` from the downloaded platform SDK. The module leaves the signal low when deployed or restored. For an explicit motion request, invoke `set_pulse_us` with `{"pulse_us":1500}`. The native LEDC timer generates 50 Hz pulses on GPIO16 using 14-bit resolution. The sample accepts integer widths from 1000 through 2000 µs. The returned width records the command. Shaft angle depends on the servo and linkage.

Invoke `release` with `{}` to stop pulses and leave GPIO16 low. The module's stop callback also releases its LEDC channel and timer. The servo supply stays energized while wired. [ESP-IDF LEDC API](https://docs.espressif.com/projects/esp-idf/en/v6.1.1/esp32s3/api-reference/peripherals/ledc.html)

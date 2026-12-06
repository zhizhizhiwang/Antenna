# Two-axis analog joystick

Use this sample when `inspect_device` lists `joystick_xy` with build profile `antenna-s3-build@3`. The sample targets a passive two-potentiometer joystick with a momentary contact to ground.

| Joystick pin | ESP32-S3 connection |
| --- | --- |
| VCC | GPIO17, switched 3.3 V supply for this low-current module |
| GND | Board ground |
| VRx | GPIO6, ADC1 channel 5 |
| VRy | GPIO7, ADC1 channel 6 |
| SW | GPIO15, active low with internal pull-up during sampling |

Build `python build.py peripherals/joystick.c` from the platform SDK. Deploy it and invoke `read_joystick` with `{}`. Each call drives GPIO17 high, enables the switch pull-up, waits 5 ms for the supply and axes to settle and reads both ADC channels and the switch. It then disables the pull-up and drives GPIO17 low. The module holds the supply low when idle and on stop. Use a single supply connection for this wiring.

The result contains `x_raw` and `y_raw` as 12-bit ADC counts (0–4095) and `pressed` as a boolean. Observe the resting position and each direction on the connected unit to establish its center, travel and polarity. ADC attenuation is 12 dB. Readings near the ends of travel can clip. [ESP-IDF ADC one-shot driver](https://docs.espressif.com/projects/esp-idf/en/v6.1.1/esp32s3/api-reference/peripherals/adc/adc_oneshot.html)

# Native controls and board status LED

The board reports a servo and a joystick independently through its declared inventory. Their versioned Skills describe fixed wiring and the corresponding native SDK examples. The servo uses LEDC hardware PWM. The joystick uses ADC1, which is available while Wi-Fi is active. GPIO17 switches the supply to the passive joystick so its potentiometer outputs stay unpowered during reset. A servo uses a rated power supply with a ground shared by the board.

The additional ADC and PWM imports require a new build profile. Profile v3 retains host ABI v2 and all v2 imports. The Relay serves the frozen v2 SDK to older boards. New firmware accepts existing v2 applications during upload, hot replacement and boot recovery. This permits an in-place upgrade with the existing Flash catalog.

The resident firmware writes white to GPIO38 when idle. During an ELF transfer it alternates yellow and off every 250 ms while it owns the LED. Just before starting an application it writes green and releases RMT. The LED retains its last color until either the application changes it or the application exits. During a hot replacement, the running application keeps ownership until it stops. Promotion to persistent storage occurs independently of this indicator. The ROM downloader runs before this feature is available.

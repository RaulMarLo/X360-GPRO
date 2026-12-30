# wheelprobe

Diagnostic DashLaunch plugin for the Xbox 360 (kernel 17559). It records how a
Logitech wheel plugged straight into the console looks to the USB stack, and
whether the wheel's motor endpoint can be opened. It never sends anything to
the motor and does not act as a controller.

The log is `wheelprobe.log` in the root of the USB drive, or of the internal
drive when there is no USB drive.

- `plugin/`: the plugin. `probe.cpp` is the logic, `main.cpp` the hooks.
- `tests/`: runs `probe.cpp` on a PC against a simulated wheel.
- `tools/build.sh`: Linux build; GitHub Actions runs it on every push.

Based on [hiddriver360](https://github.com/EinTim23/hiddriver360) by EinTim23
and [hidforge360](https://github.com/lucasmaraia/hidforge360) by lucasmaraia;
built with [xenon-forge](https://github.com/landaire/xenon-forge). The Detours
class is by iMoD1998. Wheel details come from
[logitech-trueforce-linux-driver](https://github.com/mescon/logitech-trueforce-linux-driver).

License: GPL-3.0.

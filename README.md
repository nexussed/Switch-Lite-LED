# Notification LED (Switch Lite)

Atmosphère sysmodule and **Tesla / Ultrahand** overlay (**Notification LED**) for automatic control of the Nintendo Switch Lite notification LED.

Based on [marcinsz89/lite-led](https://github.com/marcinsz89/lite-led) (`0x35000065`), redesigned with fixed 250 Hz (`4.0 ms`) symmetric precision GPIO PWM, perceptually linear exponential-cosine fade animations, zero-CPU idle sleep, and a clean overlay with live brightness preview.

## Compatibility

- **Console:** Nintendo Switch Lite (`Hoag`) running Atmosphère
- **Overlay menus:** Compatible with both **Tesla Menu** and **Ultrahand Overlay**

## Behavior

| State | LED Animation |
| --- | --- |
| **Cold Boot** | Smooth fade-in and fade-out (~2.2 s) |
| **Charging (< 100%)** | Steady solid glow at selected brightness |
| **Charged (100%, plugged in)** | Off (charging complete) |
| **Low Battery (<= 20%)** | Gentle smooth blink (1.0 s smooth pulse + 1.4 s pause) |
| **Critical Battery (<= 10%)** | Faster smooth blink (0.6 s smooth pulse + 0.3 s pause) |
| **Normal (> 20%, unplugged)** | Off (0% CPU idle) |
| **Screen Off / Sleep / Disabled** | Off (0% CPU idle) |

## Overlay (`Notification LED`)

Works in **Tesla Menu** and **Ultrahand Overlay**:

- **Enabled** toggle (`On` / `Off`)
- **Brightness** slider (`50%`–`100%`, 5% steps) with live 2-second LED preview
- Live sysmodule, battery, and LED state display

Settings are saved to `sdmc:/config/notification-led/config.ini`.

## Installation

Extract `notification-led-sd.zip` to the root of your SD card:

- `atmosphere/contents/0100000000000895/exefs.nsp`
- `atmosphere/contents/0100000000000895/toolbox.json`
- `atmosphere/contents/0100000000000895/flags/boot2.flag`
- `switch/.overlays/notification-led.ovl`

If upgrading from `lite-led`, delete the old `switch/.overlays/lite-led.ovl` and reboot the console.

## Build

Requires `devkitPro` (`devkitA64` + `libnx`):

```bash
export DEVKITPRO=/opt/devkitpro
./build-and-package.sh
```

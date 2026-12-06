# FM Tuner for Flipper Zero

A low-noise FM radio app for the Flipper Zero that controls a cheap **TEA5767** FM module over I²C.
Audio comes out of the module's own headphone jack.

| Radio | Menu | Settings |
|:-----:|:----:|:--------:|
| ![Radio screen](images/screenshot_radio.png) | ![Menu](images/screenshot_menu.png) | ![Settings](images/screenshot_settings.png) |

## Features

- Tune in 100 or 50 kHz steps across 87.5–108 MHz
- Click-free automatic seek
- Band scanner with a signal-strength spectrum and peak markers
- Direct frequency input
- Favorites with custom names, saved to the SD card
- Imports stations from the *FM Radio Plus* app (`apps_data/fm_radio_plus/stations.txt`)
- Antenna alignment helper (15 s live signal meter)
- Clean-audio settings: Auto-Mono / Mono / Stereo, high cut, stereo noise cancelling, soft mute, Hi/Lo injection (auto or manual), fine offset, de-emphasis (50 µs EU / 75 µs US)
- Remembers the last frequency and all settings
- Optional: keep the radio playing after exiting the app
- USB CLI command `fmt` for diagnostics

## Hardware

- Flipper Zero
- TEA5767 FM module (the common blue breakout board with antenna and headphone jacks)
- 4 male–female jumper wires (male into the Flipper's GPIO header, female onto the module's pins)

### Wiring

| TEA5767 | Flipper Zero |
|---------|--------------|
| VCC     | Pin 9 (3V3)  |
| GND     | Pin 8 (GND)  |
| SDA     | Pin 15 (C1)  |
| SCL     | Pin 16 (C0)  |

> **Use 3V3, not 5V.** The Flipper's 5V boost converter on pin 1 puts noise on the whole FM band.
> 5V is still available under *Settings → Power Pin* if your module needs it.

Plug the telescopic antenna into the jack with the antenna symbol and your headphones into the one with the speaker symbol.

## Installation

1. Download `fm_tuner.fap` from the [Releases](../../releases) page.
2. Copy it to `SD Card/apps/GPIO/` (with qFlipper or the Flipper mobile app).
3. Start it under **Apps → GPIO → FM Tuner**.

Built against the latest official firmware (API 87.1). If you see *API mismatch*, build it for your firmware (see below).

## Controls

### Radio screen

| Button | Action |
|--------|--------|
| ◀ ▶ | Tune down / up one step |
| Hold ◀ ▶ | Seek down / up |
| ▲ ▼ | Next / previous favorite (±1 MHz if there are none) |
| OK | Open menu |
| Hold OK | Save current frequency as favorite (or rename it) |
| Hold ▲ | Cycle Auto-Mono → Mono → Stereo |
| Hold ▼ | Start band scanner |
| Hold Back | Switch power pin 3V3 / 5V |
| Back | Exit |

### Menu

- **Favorites**: OK plays, ▶ renames, hold OK deletes
- **Enter Frequency**: ◀ ▶ select digit, ▲ ▼ change value, OK tunes
- **Band Scanner (Spectrum)**: ▲ ▼ jump between peaks, OK plays
- **Mute On/Off**
- **Align Antenna (15s)**
- **Sound & Settings**

## Building from source

With [ufbt](https://github.com/flipperdevices/flipperzero-ufbt):

```sh
pip install ufbt
cd flipper-fm-tuner
ufbt            # builds dist/fm_tuner.fap
ufbt launch     # builds, installs and starts it on a connected Flipper
```

For other firmwares (Momentum, Unleashed, …) point ufbt at that firmware's SDK, e.g. `ufbt update --index-url=<sdk-url>`.

## Files on the SD card

| Path | Content |
|------|---------|
| `apps_data/fm_tuner/favorites.txt` | Favorites, one `frequency\|name` per line |
| `apps_data/fm_tuner/settings.txt` | All settings |
| `apps_data/fm_tuner/last.txt` | Last frequency and mode |

## License

[MIT](LICENSE)

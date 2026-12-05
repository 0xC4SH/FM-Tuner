# FM Tuner for Flipper Zero

A FM radio app for the Flipper Zero that controls a cheap **TEA5767** FM module over I²C.
Audio comes out of the module's headphone jack.

## Features
- Tuning in 0.1 MHz steps and automatic seek (87.5–108 MHz)
- Band scan with a signal-strength graph that jumps to the strongest station
- Favorites with custom names, saved to the SD card
- Remembers the last frequency and settings
- Mono by default, with soft mute and high cut for cleaner sound on weak stations
- Hi/Lo injection switch to avoid interference from neighbouring stations

## Wiring
| TEA5767 | Flipper Zero |
|---------|--------------|
| VCC     | Pin 9 (3V3)  |
| GND     | Pin 8 (GND)  |
| SDA     | Pin 15 (C1)  |
| SCL     | Pin 16 (C0)  |

> Use 3V3, not 5V. The Flipper's 5V boost converter adds noise across the whole FM band.

## Controls
| Button | Action |
|--------|--------|
| ◀ ▶ | −/+ 0.1 MHz |
| hold ◀ ▶ | Seek down/up |
| ▲ ▼ | Previous/next favorite |
| OK | Open favorites list |
| hold OK | Add or remove favorite |
| hold ▼ | Band scan |
| hold ▲ | Cycle Mono/Stereo and Hi/Lo |

## Install
Copy `fm_tuner.fap` to `SD Card/apps/GPIO/` and start it under **Apps → GPIO → FM Tuner**.
Built against the official firmware 1.5.1.

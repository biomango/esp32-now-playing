# esp32-now-playing

Show what your PC is playing (album art, title, artist) on a Waveshare
ESP32-S3-Touch-AMOLED-1.75 (466x466 round CO5300). When nothing is playing, the
screen shows your Antigravity / Gemini quota (from `agy usage --json`).

Everything is built by GitHub Actions and published on the
[Releases](../../releases) page:

| File | What it is |
|---|---|
| `NowPlaying-firmware.bin` | Merged firmware image for the ESP32-S3 |
| `NowPlayingPC.exe` | Windows companion app (no Python needed) |

## Install

1. **Flash the firmware** (merged image, flash at offset `0x0`). Easiest is the
   browser tool <https://espressif.github.io/esptool-js/>: connect, set address
   `0x0`, pick `NowPlaying-firmware.bin`, Program. Or:
   `esptool.py --chip esp32s3 write_flash 0x0 NowPlaying-firmware.bin`
2. **Run the PC app**: double-click `NowPlayingPC.exe` (auto-detects the
   ESP32-S3 port and reconnects automatically). You can still pass a port
   manually if needed: `NowPlayingPC.exe COM5`.
3. For the quota screen, install the Antigravity CLI (v1.5.22+, `agy` on PATH)
   and sign in once.

## Building locally

- Firmware: Arduino IDE/arduino-cli, board `ESP32S3 Dev Module`, USB Mode
  `Hardware CDC and JTAG`, USB CDC On Boot enabled, PSRAM OPI, libraries
  "GFX Library for Arduino", U8g2 and XPowersLib. Sketch: `NowPlaying/`.
- PC app: `pip install -r pc/requirements.txt && python pc/now_playing.py`

## Protocol (USB serial)

`0xAA 0x55 | type | length (uint32 LE) | payload`. Types: 1 text
(`title\nartist`), 2 album art (260x260 RGB565 LE), 3 clear art, 4 quota lines
(`label|percent_left|reset`), 5 playing state (1 byte).

Windows only for now (uses the system media session API). Pins and driver are
the same as the TamaPoke project.

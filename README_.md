# Vulpdex

![Vulpdex](docs/vulpdex-logo.png)

Vulpdex is a self-contained ESP32-C3 Spotify jukebox. An RFID cartridge sits on a
PN532 reader, the firmware maps it to a Spotify playlist or command, and playback
runs on a Spotify Connect device. The box owns its web interface, display, LED
strip, buttons and configuration. Home Assistant is optional through MQTT.

The original ESPHome plus Home Assistant implementation has been removed. The
active firmware and its documentation live in `firmware/`.

## Repository

| Path | Contents |
|---|---|
| `firmware/` | PlatformIO firmware, tools, `README_.md`, `STEPLOG_.md` |
| `docs/` | Architecture, implementation plan, Spotify setup, logo |
| `hardware/` | Wiring, bill of materials, 3D models |
| `backups/` | Saved device configuration |

## Hardware connections

| Signal | GPIO |
|---|---|
| OLED SDA / SCL, I2C 400 kHz, address 0x3C | 4 / 5 |
| PN532 SCK / MOSI / MISO / CS, SPI 1 MHz, mode 0 | 6 / 7 / 20 / 10 |
| Play/Stop button | 0 |
| Backward button | 1 |
| Forward button | 2 (strapping) |
| Random button | 3 |
| Repeat button | 8 (strapping, may drive an onboard RGB LED) |
| LED strip DIN, 15 pixels, WS2812, GRB | 21 |
| USB serial/JTAG | 18 / 19 |

GPIO9 BOOT is unused. Five buttons, active low, internal pull-ups. Do not hold
Forward or Repeat during power-up. The PN532 runs from 5 V with DIP switch 1 off
and switch 2 on for SPI. The strip has its own 5 V supply and a ground common
with the board.

Wiring details, diagrams and the level shifter for the strip are in
[`hardware/wiring/README_.md`](hardware/wiring/README_.md). The bill of materials
is in [`hardware/bom/README_.md`](hardware/bom/README_.md).

## Start here

Read [`firmware/README_.md`](firmware/README_.md) for the build, first flash, OTA,
first login, Spotify setup, network provisioning, buttons, display and recovery.
The device serves its configuration page at `http://<device-ip>/`.

## License

See `LICENSE`.

# Vulpdex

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
| `docs/` | Architecture and implementation plan |
| `hardware/` | Wiring, bill of materials, 3D models |
| `backups/` | Saved device configuration |

## Start here

Read [`firmware/README_.md`](firmware/README_.md) for the build, first flash, OTA,
first login, Spotify setup, network provisioning and recovery. The device serves
its configuration page at `http://<device-ip>/`.

## Hardware

ESP32-C3 SuperMini, PN532 V3 reader over SPI, SSD1306 128x64 OLED, 15-pixel
WS2812 strip, five buttons plus the like button. Details are in `hardware/` and
`docs/device-architecture_.md`.

## License

See `LICENSE`.

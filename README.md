# Jukify

![Jukify](docs/jukify-logo.png)

Jukify is a self-contained ESP32-C3 Spotify jukebox. An RFID cartridge sits on a
PN532 reader, the firmware maps it to a Spotify playlist or command, and playback
runs on a Spotify Connect device. The box owns its web interface, display, LED
strip, buttons and configuration. Home Assistant is optional through MQTT.

## Repository

| Path | Contents |
|---|---|
| `firmware/` | PlatformIO firmware, build and OTA tools, `README.md` |
| `docs/` | Device architecture, Spotify setup, callback page, tag mapping template, logo |
| `hardware/` | Wiring, bill of materials, 3D models |
| `backups/` | Saved device configuration |

## Hardware connections

| ESP32-C3 pin | Function | Device | Device pin | Notes |
|---|---|---|---|---|
| 3V3 | power | OLED SSD1306 | VCC | |
| GND | ground | OLED, PN532, strip supply, buttons | GND | common ground |
| GPIO4 | I2C SDA | OLED SSD1306 | SDA | 400 kHz, address 0x3C |
| GPIO5 | I2C SCL | OLED SSD1306 | SCL | 400 kHz |
| 5V | power | PN532 | VCC | DIP switch 1 off, switch 2 on for SPI |
| 3V3 | reset | PN532 | RST | tie high |
| — | not connected | PN532 | IRQ | |
| GPIO6 | SPI clock | PN532 | SCK | mode 0, 1 MHz |
| GPIO7 | SPI MOSI | PN532 | MOSI / SDI | |
| GPIO20 | SPI MISO | PN532 | MISO / SDO | |
| GPIO10 | SPI chip select | PN532 | SS / CS | driven high when idle |
| GPIO0 | button | Play/Stop switch | leg 1 | leg 2 to GND, active low |
| GPIO1 | button | Backward switch | leg 1 | leg 2 to GND, active low |
| GPIO2 | button | Forward switch | leg 1 | leg 2 to GND, strapping |
| GPIO3 | button | Random switch | leg 1 | leg 2 to GND, active low |
| GPIO8 | button | Repeat switch | leg 1 | leg 2 to GND, strapping |
| GPIO9 | LED data | WS2812 strip | DIN | direct connection, no level shifter, GRB |
| 5V | LED power | WS2812 strip | 5V | separate 5 V supply, common ground |
| — | not connected | WS2812 strip | DOUT | last pixel only |
| GPIO18 | USB D- | USB-C connector | D- | internal USB serial/JTAG |
| GPIO19 | USB D+ | USB-C connector | D+ | internal USB serial/JTAG |

Five buttons are active low with the internal pull-ups. Do not hold Forward or
Repeat during power-up. GPIO9 is the BOOT strapping pin, so the strip data line
must not have a pull-down. GPIO21 is U0TXD and must not drive the strip.

Wiring details, diagrams and the level shifter for the strip are in
[`hardware/wiring/README.md`](hardware/wiring/README.md). The bill of materials
is in [`hardware/bom/README.md`](hardware/bom/README.md).

## Documentation

- [`firmware/README.md`](firmware/README.md) covers the build, first flash,
  OTA, first boot and web interface, Spotify setup, Wi-Fi provisioning,
  buttons, display, LED, MQTT, HTTP API, storage, recovery and factory reset.
- [`docs/device-architecture.md`](docs/device-architecture.md) covers tasks
  and priorities, the memory model, the data model and persistence, the HTTP
  and MQTT contracts, reader timing, and the display, LED and button models.
- [`docs/spotify-setup.md`](docs/spotify-setup.md) walks through the Spotify
  developer dashboard and the per-user login.

The device serves its configuration page at `http://<device-ip>/`.

## License

See `LICENSE`.

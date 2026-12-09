# Vulpdex device firmware

Vulpdex is a self-contained ESP32-C3 Spotify jukebox. An RFID cartridge on a
PN532 reader maps to a Spotify playlist or command, and playback runs on a
Spotify Connect device. The firmware owns configuration, the web interface,
the cartridge and registry tables, Spotify authentication and playback
decisions, the OLED, the LED strip and the five buttons. Home Assistant is
optional over MQTT.

The device identifies itself as `vulpdex-<suffix>`. The suffix is the last MAC
byte in lower-case hex, or the value of the `VULPDEX_SUFFIX` build override.
The same name is used for mDNS, the setup AP SSID, the MQTT client id and the
MQTT topic prefix. The full MAC address is unchanged.

## Hardware and pin map

| Signal | GPIO |
|---|---|
| OLED SDA / SCL, I2C 400 kHz, SSD1306 address 0x3C | 4 / 5 |
| PN532 SCK / MOSI / MISO / CS, SPI 1 MHz, mode 0 | 6 / 7 / 20 / 10 |
| Play/Stop button | 0 |
| Backward button | 1 |
| Forward button | 2 (strapping) |
| Random button | 3 |
| Repeat button | 8 (strapping, may drive an onboard RGB LED) |
| LED strip DIN, configurable 1-64 WS2812 pixels (default 26), GRB order | 21 |
| USB serial/JTAG | 18 / 19 |

All five buttons are active low with the internal pull-up. Do not hold Forward
or Repeat during power-up. GPIO9 is the BOOT strapping pin and is unused. The
PN532 runs from 5 V with DIP switch 1 off and switch 2 on for SPI. The LED
strip has its own 5 V supply and a ground common with the board. A 74AHCT125
or equivalent level shifter converts the 3.3 V data line to the strip's 5 V
logic.

Wiring details and diagrams are in
[`../hardware/wiring/README.md`](../hardware/wiring/README.md). The bill of
materials is in [`../hardware/bom/README.md`](../hardware/bom/README.md).

## Build

Prerequisites:

- Podman and the tool image `localhost/jukeslot-tools:latest`, which carries
  PlatformIO and the ESP32 Arduino toolchain.
- `firmware/secrets.h`, copied from `secrets.example.h`, with `WIFI_SSID`,
  `WIFI_PASSWORD`, `OTA_PASSWORD` and `AP_PASSWORD`.
- The device on `/dev/ttyACM0` for serial work. Set `PIO_PORT` to use another
  port.
- Host and device on the same LAN for OTA and the web interface.

Build the default `vulpdex` environment:

```sh
firmware/tools/pio.sh run
```

`tools/pio.sh` runs PlatformIO in the tool container with host networking, the
persistent PlatformIO cache and the USB device. It regenerates
`src/mdi_icons.h` when Pillow is available and always regenerates
`src/web_spa_generated.h` from `src/web_spa.html` before compiling.

The application image must fit the 1664 KiB OTA slot, 1,703,936 bytes. The
partition table is in `partitions.csv`:

| Partition | Offset | Size |
|---|---|---|
| nvs | 0x9000 | 64 KiB |
| otadata | 0x19000 | 8 KiB |
| phy_init | 0x1B000 | 4 KiB |
| app0 | 0x20000 | 1664 KiB |
| app1 | 0x1C0000 | 1664 KiB |
| littlefs | 0x360000 | 384 KiB |
| coredump | 0x3C0000 | 64 KiB |

The build runs `tools/fix_flash_images.py` as a post step. It relocates the
Arduino `boot_app0.bin` image to the otadata offset used by this table. Keep
the `extra_scripts` entry in `platformio.ini`.

## Flash over serial

Serial is needed for the first install, a partition change or a recovery.

```sh
firmware/tools/pio.sh run -t erase
firmware/tools/pio.sh run -t buildfs
firmware/tools/pio.sh run -t upload
```

The data partition is labelled `littlefs`. The firmware mounts it without
format-on-fail, then formats explicitly if the mount fails. If the esptool stub
fails, use the ROM loader directly:

```sh
esptool.py --chip esp32c3 --port /dev/ttyACM0 --baud 115200 --no-stub ...
```

## OTA

Build and upload over the air:

```sh
VULPDEX_OTA_HOST=<device-ip> firmware/tools/ota.sh
```

The script starts a serial keepalive, builds the `ota` environment and uploads
with `tools/espota_long.py` to port 3232. The password is `OTA_PASSWORD` from
`secrets.h`. The direct PlatformIO path is available when the keepalive is not
wanted:

```sh
VULPDEX_OTA_HOST=<device-ip> firmware/tools/pio.sh run -e ota -t upload
```

Web OTA uses `POST /api/ota` with the raw `.bin` body. The device streams the
body into the Update library in bounded chunks and reboots after the update
completes. Multipart uploads are rejected. When the web PIN gate is enabled,
the endpoint accepts the same PIN header or `?pin=` query as the other API
routes.

An interrupted OTA is safe. The image is written to the inactive slot and
otadata switches only when `Update.end()` succeeds. A partially written
inactive slot is overwritten by the next update. A corrupt body fails the
image magic check and does not switch slots.

A freshly booted OTA image remains under bootloader rollback until Wi-Fi is
connected, NTP is synced, the reader is initialised, the web server has
answered at least five requests and that state holds for 60 s. The main loop
then calls `esp_ota_mark_app_valid_cancel_rollback()`. An image that never
reaches that state is rolled back by the bootloader on the next reset.

## First boot and web interface

The firmware prefers stored network settings. If none are stored it uses the
compiled `WIFI_SSID` and `WIFI_PASSWORD`. If the station stays down for 45 s,
the setup AP opens.

Open the interface at `http://<device-ip>/` or
`http://vulpdex-<suffix>.local/`.

The top-level tabs are **Dashboard**, **Cartridges**, **Spotify**, **Devices**,
**LED** and **Log**. The gear at the right opens **Settings**, which holds the
**Network**, **MQTT**, **Web PIN**, **Config**, **Firmware/OTA** and
**Factory reset** sections.

- **Dashboard** shows live tags and kinds, now playing, selected user and
  device, LED brightness, play mode and volume. The **Advanced status**
  checkbox reveals uptime, heap, reader counters, task priorities and stack
  headroom, lock statistics, OTA slots, IP, RSSI, SSID, LittleFS and MQTT
  state. Its open state is remembered in the browser.
- **Cartridges** is one inline-editable table. Music rows sit above a heavy
  divider and command rows below it. Only configured cartridges are shown.
  Placing an unknown tag registers it in the lowest free slot. The table
  switches to **All slots full** when no free RFID slot remains.
- **Spotify** holds the registered users and the app credentials card. Users
  are added with the Spotify login flow and edited inline.
- **Devices** lists registered players with device, name, source, state and a
  remove control. The name is a display alias. The source is read-only.
- **LED** sets the pixel count (1 to 64) and the two main colours for each
  animation. The six-tone palettes and the strip are updated immediately and
  the values persist in NVS.
- **Log** is a monospace event stream. The device keeps the last 10 warnings
  and 10 errors plus a live buffer. Error, Warning, Info and Debug toggles
  filter the stream, and the mask persists in NVS.
- **Settings -> Config** exports and imports the complete configuration as
  JSON. Import validates the whole document before writing.

The web PIN gate is off by default. When it is off, every API route is open
and the stored PIN value is inert. Enable **Require a web PIN** in Settings to
turn on the unlock gate. The factory PIN `000000` must then be changed on the
first login. The verified PIN is kept in browser `sessionStorage` and is never
written to the log or returned by the API.

The SPA is served gzip-compressed when the client accepts gzip, with an exact
`Content-Length`. A client without gzip receives the same page uncompressed.

## Spotify setup

Vulpdex uses Authorization Code with PKCE and a static bounce page. The
registered redirect URI is:

```
https://wandrade.github.io/vulpdex/spotify-callback.html
```

Set up steps:

1. Create a Spotify app in the developer dashboard and add that redirect URI.
2. Add every Spotify account that will use the box under **Users Management**.
   A development app allows five authenticated users.
3. On the Vulpdex **Spotify** tab, paste the Client ID and Client secret and
   press **Save credentials**.
4. Press **Add User with Spotify** and approve the request in the browser. The
   account appears in the Users table with its own refresh token.

Playback control requires Spotify Premium on the account that controls
playback. The account that owns the developer app also needs Premium while the
app is in development mode.

The full walkthrough, including dashboard settings and error messages, is in
[`../docs/spotify-setup.md`](../docs/spotify-setup.md).

## Wi-Fi provisioning

The **Settings -> Network** section shows SSID and password fields, a network
scan with signal and lock indicators, static addressing and the provisioning
controls. Saving keeps the fields visible and reports joining, a wrong
password or the new address. The setup AP closes only after a successful join.
If stored credentials do not join within 30 s, the firmware falls back to the
compiled credentials and retries the stored pair periodically.

The setup AP SSID is `vulpdex-<suffix>` and its address is
`http://192.168.4.1/`. The AP password is `AP_PASSWORD` from `secrets.h`. While
the setup AP is open and the station is down, the page shows a provisioning-only
view with the Wi-Fi card and nothing else.

A join that starts from the setup AP keeps the AP open for a 90 s handoff
grace. During the grace the page reports the new station address, shows
**Connected to <ssid> at <ip>** and offers **Open device**. The grace closes
the AP if the handoff request is lost.

The `/network` page and `/api/network` routes are reachable without a web PIN.
Treat the AP password as the provisioning barrier.

## Buttons and gestures

Every input is active low with `INPUT_PULLUP` and a 30 ms debounce. A tap is a
press and release before 600 ms and fires one action on release. A hold fires
once at 600 ms. A release after a hold does nothing.

| Button | Tap | Hold |
|---|---|---|
| Play/Stop | play or pause | toggle the LEDs (On/Off screen) |
| Backward | previous track (menu scroll while pressed) | volume down |
| Forward | next track (menu scroll while pressed) | volume up |
| Random | cycle play mode Normal and Random | open the user menu |
| Repeat | cycle repeat off, all, one | open the device menu |

A Play tap toggles playback and is suppressed while a menu is open. A Play hold
toggles the strip at runtime without changing the stored brightness or palette
and shows a short On/Off confirmation screen; it starts enabled after every
power cycle. Random opens the user menu and
Repeat opens the device menu; the release of the same button commits that menu,
and opening the other menu replaces it. Backward and Forward scroll an open menu
on press and do not change track while it is open; with no menu they change
track. Their holds ramp volume in 2 percent steps per 200 ms. Holding Random and
Repeat together shows the splash while both are held and hides it when either
is released; a menu opened by the first hold is closed without commit.

Transport and setting commands (play, pause, next, previous, volume, shuffle
and repeat) follow the device that is actually playing, even when playback was
started outside the device. A cartridge insert still targets the selected
device. When no player state is known, commands fall back to the selected
device.

## Display

The display is a 128x64 SSD1306 OLED on I2C. The renderer refreshes every
250 ms and also serves on-demand refresh requests, coalesced to about one frame
per 35 ms.

Screens are selected by priority. The first active state wins:

1. Provisioning
2. Connecting
3. User menu
4. Device menu
5. Rejection
6. Warning
7. Brightness
8. Volume
9. LED state
10. Splash
11. Link down
12. Status

Status is the base screen. It shows the three-line playback and selection
summary, with marquee text for long values. When playback is active on a device
other than the selected target, line two splits at the halfway point: the song
stays in the left half at its normal size, and the right half shows a filled
play triangle followed by the actual device name in the same font as the
selected-device label, right-aligned when it fits and clipped at the half
boundary when it does not. Line three
keeps showing the selected user and the selected device. Otherwise the song
uses the full width and the normal user/device line is shown. The user and
device menus show up to
five populated entries, keep the selected entry in the center row, skip empty
registry slots, and stop scrolling at either end. The splash shows the hostname,
the device URL and the firmware version for 4 s after the first network join and
NTP sync.

## LED

The status light is a configurable WS2812 strip on GPIO21 in GRB order. The
default is 26 pixels and the **LED** tab accepts 1 to 64. Changing the count
resizes the strip in place from the LED task, without a reboot. The LED task
ticks every 50 ms and paints a per-pixel wave with a slow colour drift.

Each animation has two main colours (eight total, set in the **LED** tab). The
firmware derives a light and a dark tone from each main, producing a six-colour
palette per animation, and blends across it per pixel. The light tone scales
the colour up in value without adding white, so it stays on the chosen hue; a
colour that already has a full channel is left unchanged.

| Playback state | Animation | Default mains |
|---|---|---|
| Idle | Fire heat and flicker | Red-orange and amber/yellow |
| Playing, Normal | Wave and drift | Cyan and azure |
| Playing, Random | Wave and drift | Violet and orchid |
| Playing, Random Enhanced | Wave and drift | Blue and electric blue |
| Off | Black | — |

The idle animation is a fire: each pixel carries its own slow heat random walk
over a per-pixel ember wave. The colour is always a mix of the two idle mains,
and heat controls only the intensity, so the fire never washes toward white.
Playing animations breathe and drift around the six-tone ring.

Tag feedback runs three on/off pulses and then holds solid. An accepted tag
shows green acknowledgement pulses. A rejected tag shows red pulses at full
level. These are fixed uniform colours and are checked before any animation.
At brightness 0 the strip is painted black once and held. A Play hold toggles
the strip at runtime without changing the stored brightness or palette; it
starts enabled after every power cycle. At boot the strip is cleared to black,
including pixels above the configured count, before the first animation frame.

## MQTT and Home Assistant

MQTT is off by default. The **Settings -> MQTT** section sets the broker host,
port, credentials, client id, enable flag and Home Assistant discovery.

Topics use the prefix `vulpdex/<suffix>/`:

| Topic | Payload |
|---|---|
| `state` | retained JSON with identity, uptime, tags, selections, playback, volume, LED and settings |
| `slots` | retained JSON cartridge table |
| `users` | retained JSON user table |
| `devices` | retained JSON device table |
| `availability` | retained `online` or `offline`, with a last will of `offline` |
| `cmd/play`, `cmd/pause`, `cmd/next`, `cmd/previous` | command, empty payload |
| `cmd/volume` | `0` to `100` |
| `cmd/user`, `cmd/device` | slot number or name |
| `cmd/slot` | JSON with `slot`, `field` and `value` |

The bridge publishes when a service revision counter changes, not by polling
the REST API. Tables larger than the 4,096-byte PubSubClient buffer are
published as a manifest on the base topic plus numbered retained parts.

Home Assistant discovery is published under `homeassistant/...` with the node
`vulpdex_<suffix>`. It exposes Play, Pause, Next and Previous buttons, a volume
number, a tag-count sensor and a playing sensor. MQTT runs over plain TCP.

## HTTP API

All routes return JSON except `/`, `/index.html` and `/network`. Errors use
`{"ok":false,"error":"..."}`. When the web PIN gate is enabled, `/api` routes
require `X-Vulpdex-Pin: <six digits>`. The `X-Jukeslot-Pin` header and a
`?pin=` query parameter are also accepted.

| Method and path | Purpose |
|---|---|
| `GET /` | SPA |
| `GET /network` | provisioning page |
| `GET /api/version` | version, identity, network, OTA, health and memory counters |
| `GET /api/status` | full state document, `?fast=1` for the trimmed dashboard payload |
| `GET /api/slots`, `PUT /api/slots` | read and batch-write cartridge fields |
| `POST /api/slots/remove`, `POST /api/slots/move` | remove or reorder a cartridge |
| `GET /api/users`, `PUT /api/users` | read and batch-write user slots |
| `POST /api/users/remove` | remove a user slot |
| `GET /api/devices`, `PUT /api/devices` | read and batch-write device slots |
| `POST /api/devices/remove` | remove a device slot |
| `POST /api/devices/refresh` | refresh the player's device list |
| `GET /api/settings`, `PUT /api/settings` | settings and selections |
| `GET /api/network`, `PUT /api/network` | Wi-Fi and addressing |
| `GET /api/network/scan` | scan nearby networks |
| `POST /api/network/portal`, `POST /api/network/portal/close` | open or close the setup AP |
| `POST /api/network/factory-reset` | clear network settings only |
| `GET /api/mqtt`, `PUT /api/mqtt` | MQTT configuration |
| `GET /api/spotify`, `PUT /api/spotify` | app credentials |
| `POST /api/spotify/test` | verify credentials and token |
| `GET /api/spotify/login` | start the PKCE login |
| `GET /api/spotify/callback` | finish the login |
| `GET /api/log?since=` | cached and live log lines |
| `POST /api/log/mask` | persist the log type mask |
| `GET /api/config/export`, `POST /api/config/import` | full configuration JSON |
| `GET /api/pin/status`, `POST /api/pin/verify`, `PUT /api/pin` | PIN gate state and change |
| `POST /api/ota` | raw firmware upload |
| `POST /api/restart` | reboot |
| `POST /api/factory-reset` | full factory reset |

Data routes use slot objects keyed `"01"` through `"32"` or `"12"` or `"24"`.
A cartridge entry has `rfid`, `name` and `playlist`. A user entry has `account`
and `label`. A device entry has `source`, `alias`, `name`, `last_seen_day` and
`online`. The settings document holds `user`, `device`, `play_mode` (0 Normal,
1 Random, 2 Random Enhanced), `led_brightness` (0 to 100, default 20), `led_count` (1 to
64), `led_palette` (two `#RRGGBB` mains per animation, keyed `idle_a` through
`enhanced_b`), `stored_volume` (0.0 to 1.0), `shuffle`, `repeat` (0 off, 1
all, 2 one) and `web_pin_enabled`.

The `/api/debug/*` routes expose reader, slot, registry, NVS, display, button,
LED, log, memory and network fault hooks. They are development and recovery
tools, not part of the normal configuration surface.

## Storage

Persistent data lives in NVS namespaces:

| Namespace | Contents |
|---|---|
| `vulpdex` | settings schema, play mode, brightness, LED count and palettes, volume, shuffle, repeat, PIN gate and PIN |
| `net` | SSID, password and static addressing |
| `mqtt` | broker, credentials, client id and discovery flag |
| `slots` | 32 cartridge records |
| `users` | 12 user records |
| `devices` | 24 device records with alias and last-seen day |
| `utok` | per-user Spotify refresh tokens |
| `sel` | selected user and device |
| `counters` | small persistent counters |
| `spotify` | app credentials, refresh token and PKCE state |
| `last` | last-played resume record |
| `log` | persisted log type mask |
| `boot` | reset reason, boot count and crash window |

Cartridge, user and device records are written as one packed blob per record
with a magic and version header. A multi-slot write stages the new records
under temporary keys, writes one commit record and then applies the primary
keys. Boot finishes a committed journal before loading a table. An interrupted
single write leaves the previous complete record intact. A record that fails
its magic or version check is logged and replaced with defaults.

LittleFS holds the 384 KiB data partition. The SPA is embedded in the
application image, so the filesystem is available for data assets rather than
the interface.

## Recovery and factory reset

There are two reset scopes.

**Clear network settings only** is available in Settings, on `/network` and at
`POST /api/network/factory-reset`. It clears the `net` namespace and reconnects
with the stored network settings or the compiled credentials. Cartridges,
users, devices, selections, counters, Spotify, MQTT and the PIN are kept.

**Full factory reset** is available in Settings with two confirmations, at
`POST /api/factory-reset`, on `/network` and by holding **Random** for 10 s at
boot. It clears the settings, network, MQTT, cartridge, user, device, token,
selection, counter, Spotify and last-played namespaces. The log mask and the
boot health window are left in place. The device reboots into compiled defaults
with PIN `000000` and the web PIN gate off. Network settings are gone, so it
rejoins with the compiled credentials or opens the setup AP. This is also the
PIN recovery path.

Safe mode is a recovery boot triggered by three abnormal resets inside a
five-boot window. A safe-mode boot brings up Wi-Fi, the web server and the
stores only. The reader hardware, reader task, LED task, Spotify, MQTT,
buttons and the service loops are skipped. The SPA shows a red safe-mode
banner, and the log records the reason. The next normal reset resumes full
operation unless it crashes again.

# Vulpdex device firmware

Self-contained firmware for the Vulpdex jukebox on an ESP32-C3 SuperMini
(4 MB flash). The device owns configuration, the web UI, RFID cartridge
reads, playback decisions, the OLED, the LED strip and the buttons. Home
Assistant is optional through MQTT. The ESPHome tree is not a build or run
time dependency.

Repository: <https://github.com/wandrade/vulpdex>

Current firmware: **0.13.0**. It is built on the proven 0.11.2 reader base
(the 0.12.2/0.12.3 reader experiments are deliberately absent), keeps the
Vulpdex identity and NVS migration, and moves the reader plus the whole tag
path and the LED animation into dedicated FreeRTOS tasks. The protocol bytes
and timings are unchanged from 0.11.2: `InListPassiveTarget` with `MaxTg=2`
and no `MxRtyPassiveActivation` byte, the 150 ms response wait, the 64-byte
read window and the existing retry/recovery path. See "Task model and locking
(0.13.0)" and "Phase status" below.

The release candidate stays below 1.0.0 because the 10-second Random-hold
factory reset and a true VBUS loss are physical tests that cannot be
exercised remotely.

The legacy ESPHome implementation under `firmware/` and the Home Assistant
package under `homeassistant/` are reference and fallback only. They keep the
original `jukeslot` names internally and are deliberately not renamed.

## Rebrand and migration (0.12.0)

- Product, mDNS hostname, AP SSID and MQTT client id are now
  `vulpdex-<suffix>`. On this unit that is `vulpdex-887360.local` and
  `vulpdex-887360`. The static IP stays `10.55.41.176`.
- MQTT topics are `vulpdex/<suffix>/...`. The JSON export format is
  `vulpdex-config`; the importer still accepts the old `jukeslot-config`.
- Settings and the web PIN move from the `jukeslot` NVS namespace to
  `vulpdex`. On the first boot of 0.12.0, if `vulpdex` has no schema key, the
  firmware copies every known settings key (including `pin` and
  `web_pin_enabled`) from `jukeslot`. The old namespace is left untouched as a
  fallback. The generic data namespaces (`net`, `slots`, `users`, `devices`,
  `sel`, `counters`, `spotify`, `mqtt`, `last`) are unchanged, so the data
  survives the rename.
- The `X-Vulpdex-Pin` header replaces `X-Jukeslot-Pin`. The server still
  accepts the old header, and the wrapper scripts still accept the old
  `JUKESLOT_OTA_HOST` environment variable.
- The container image `localhost/jukeslot-tools:latest` keeps its name. It is
  tooling, not product identity.

## Task model and locking (0.13.0)

The ESP32-C3 has one core, so the task split is about ownership and
preemption, not parallelism. The reader/tag task is the only task that touches
the PN532 or the tag-to-slot-to-selection path. It never serves HTTP,
serialises JSON, draws the OLED or publishes MQTT. It may call
`PlaybackController` methods that enqueue work.

| Task | Priority | Stack | Owns |
|---|---|---|---|
| `reader` (reader + tag rules + unknown-tag add) | 3 (highest) | 12288 B | PN532 poll/debounce/publish, unknown-tag add and 400 ms readback, pair rule, commands, selections, follow, auto-pause, notifications |
| Arduino `loopTask` (HTTP, display, buttons, OTA, slot timer, Spotify state machines, MQTT publish) | 2 | Arduino default | WebServer, U8g2/I2C drawing, buttons, OTA, MQTT, registry/slot maintenance |
| Spotify worker (`spotify.cpp`) | 1 | 16384 B | TLS/HTTP only |
| `led` (50 ms animation and RMT show) | 1 | 4096 B | WS2812 animation and `strip.show()` |

Arduino creates `loopTask` at priority 1. `setup()` raises it to 2 before the
workers start. Priority 0 is the idle priority on this core, so the LED task
uses 1 (the lowest usable level) rather than 0.

One recursive FreeRTOS mutex with priority inheritance protects shared
in-RAM state. The lock is only ever taken for a snapshot or a state update.

| Locked state | Examples |
|---|---|
| Reader publish | tag1/tag2, kinds, count, revision, `isPresent`, inject/stop hooks |
| Cartridge tables | slot RAM and NVS writes, `at()` snapshots |
| Registries and selections | users, devices, selected user/device |
| Settings | `DeviceConfig` snapshots and setters |
| Playback | target/job/player state used by tags, buttons and HTTP |
| Display inputs | warning request, random-pick label |
| Notification ring, log ring, counters | all cross-task reads and writes |
| LED | animation state, acknowledgement/rejection, brightness |

The state lock is never held across a PN532 SPI transaction, a U8g2/I2C draw,
an HTTP send or a network request. Store methods that persist to NVS hold it
for one key or one packed slot blob; the measured worst case under tag and web
load was **5.97 ms**. Maximum observed lock wait was **7.42 ms**. The reader's
polling transaction itself runs outside the lock, so these holds cannot make
the 150 ms PN532 response window expire.

MQTT publishes only from the loop task. The bridge is driven by the services'
monotonic revision counters (reader, slots, registries, selections, settings,
playback), never by REST polling and never from the reader task.

## Hardware

| Signal | GPIO |
|---|---|
| OLED SDA / SCL, 400 kHz, SSD1306 0x3C | 4 / 5 |
| PN532 SCK / MOSI / MISO / CS, 1 MHz, mode 0 | 6 / 7 / 20 / 10 |
| Play/Stop / Backward / Forward / Random / Repeat | 0 / 1 / 2 / 3 / 8 |
| LED DIN, 15 WS2812 pixels, GRB | 21 |
| USB serial/JTAG | 18 / 19 |

GPIO8 is a strapping pin and may drive the onboard RGB LED. The firmware
never reconfigures it. GPIO9 BOOT is unused.

Partitions follow the plan: 1664 KiB app slots at 0x20000 and 0x1C0000,
64 KiB NVS at 0x9000, and a 384 KiB `littlefs` data partition at 0x360000.
The partition table is `partitions.csv`.

## Repository layout

```
device/
  platformio.ini          build and OTA environments
  partitions.csv          plan 1.6 exactly
  secrets.h               local, gitignored (WiFi, OTA, AP passwords)
  secrets.example.h       template
  data/                   LittleFS assets (the SPA is embedded in flash)
  src/                    firmware sources
  test/                   reserved
  tools/                  pio.sh, ota.sh, soak.sh, keepalive, flash fixups,
                        web_spa/mdi icon generators
  STEPLOG_.md             per-phase evidence
  README_.md              this file
```

Generated Markdown review files in this repository end with `_.md` so the
auto-export watcher ignores them. `README_.md` and `STEPLOG_.md` follow that
convention.

## Prerequisites

- Podman and the committed tool image `localhost/jukeslot-tools:latest`
  (PlatformIO 6.2.0, ESP32 Arduino 2.x). The image keeps its original name.
- The device on `/dev/ttyACM0` for serial work. OTA needs no USB, but
  `tools/ota.sh` uses the port for its keepalive.
- `device/secrets.h`, copied from `secrets.example.h` and filled in:
  `WIFI_SSID`, `WIFI_PASSWORD`, `OTA_PASSWORD`, `AP_PASSWORD`.
- Host and device on the same LAN for OTA and the web UI.

Every PlatformIO command goes through `device/tools/pio.sh`. It runs the
build in the tool container with the USB device, host networking, the
persistent PlatformIO cache, and the OTA password read from `secrets.h`.

## Build

```sh
device/tools/pio.sh run
```

The app must stay under 1664 KiB (1,703,936 bytes). The 0.13.0 image is
1,511,088 bytes with 79,420 bytes of static RAM. Free heap on the test unit
ranged from about 44.9 KB during Spotify TLS allocations to about 94 KB
idle. The build generates `src/web_spa_generated.h` from
`src/web_spa.html` and regenerates `src/mdi_icons.h` from the reference MDI
font when Pillow is available. The linker figure and `firmware.bin` size are
recorded in `STEPLOG_.md`.

## First install over serial

Serial is only needed for the first install, a partition change, or a
recovery. After that, use OTA.

```sh
device/tools/pio.sh run -t erase
device/tools/pio.sh run -t buildfs      # first install only
device/tools/pio.sh run -t upload
```

Notes from the original bring-up:

- The Arduino framework writes `boot_app0.bin` at 0xe000 by default. The
  plan puts otadata at 0x19000, so `tools/fix_flash_images.py` relocates the
  image. Do not remove the `extra_scripts` entry.
- The data partition is labelled `littlefs`, not Arduino's default `spiffs`.
  Mount without format-on-fail first, then format explicitly if needed.
- If the esptool stub fails after the first install, use the ROM loader:
  `esptool.py --chip esp32c3 --port /dev/ttyACM0 --baud 115200 --no-stub ...`.

## OTA

Preferred:

```sh
VULPDEX_OTA_HOST=10.55.41.176 device/tools/ota.sh
```

If the keepalive container resets the board mid-transfer (observed at about
87 percent), use the direct PlatformIO OTA environment:

```sh
VULPDEX_OTA_HOST=10.55.41.176 device/tools/pio.sh run -e ota -t upload
```

Web OTA: open the SPA, go to Firmware update, choose the `.bin`, upload. The
device streams the raw body into the Update library in bounded chunks with
`yield()`, replies, and reboots after about 1.2 seconds. Multipart uploads
are rejected. When the web PIN gate is enabled the endpoint needs the PIN
header, not `?pin=`. With the gate off (the default) it needs no header.

An interrupted OTA is safe: the image is written to the inactive slot and
otadata is only switched by `Update.end()`. Killing the sender leaves the
running firmware and boot slot intact. A partially written inactive slot is
overwritten by the next OTA.

## First login

1. The device joins the compiled WiFi credentials on first boot. If they
   fail, it opens the AP `vulpdex-<suffix>` after 5 seconds. The AP password
   is `AP_PASSWORD` from `secrets.h`.
2. Open `http://<device-ip>/` or `http://vulpdex-<suffix>.local/`.
3. The page opens straight to **Status**. The web PIN is **off by default**:
   every API route is open and there is no login overlay or forced change.
   The PIN value is still stored as **000000** but is inert.
4. Enable the PIN in **Settings** ("Require a web PIN"). When it is on, the
   unlock gate and the forced-change flow apply: the factory PIN 000000 must
   be changed on first login. The SPA keeps the verified PIN in
   `sessionStorage` only. No PIN value is ever written to the log or returned
   by the API.
5. This is an owner-requested override of plan feature 89 and open decision 3.
   The PIN is opt-in rather than mandatory. The provisioning page remains open
   as before.

The `/network` provisioning page and `/api/network*` are reachable without a
PIN by design. Treat the AP password as the provisioning barrier.

## Configuration

The SPA tabs:

- **Cartridges**: 32 slots with RFID, name and playlist. Music rows are
  grouped above a heavy separator, command rows below. Remove and move are
  supported. Playlists accept `open.spotify.com` links (including
  `/intl-xx/`), `spotify:type:id`, `type:id`, and bare ids.
- **Users** (12) and **Devices** (24), with sticky numbering and gaps.
- **Settings**: LED brightness, play mode (Normal, Random, Random Enhanced),
  stored volume, the opt-in web PIN toggle, and the two reset actions.
- **Network**: state plus a link to `/network` for SSID, password, static
  addressing and the provisioning portal.
- **MQTT**: broker host, port, credentials, client id, enable and optional
  Home Assistant discovery. Off by default.
- **Config**: full JSON export and import. Import validates the whole
  document before writing anything.
- **Firmware update**: web OTA.

The REST contract is in `docs/device-plan_.md` section 3. When the web PIN is
enabled, all `/api` routes except `/api/version`, `/api/pin/status`,
`/api/pin/verify`, `/api/pin` and the provisioning routes require
`X-Vulpdex-Pin: <six digits>` or `?pin=<six digits>` (the old
`X-Jukeslot-Pin` header is also accepted). When it is disabled
(the default) every route is open. The raw OTA path needs the header only
when the gate is enabled.

The SPA is served gzip-compressed when the request's `Accept-Encoding`
includes gzip (browsers do), with `Content-Encoding: gzip` and an exact
`Content-Length`. A client without gzip receives the byte-identical plain
page. The page is generated at build time from `src/web_spa.html`.

### MQTT

Topics are `vulpdex/<suffix>/state`, `slots`, `users`, `devices` and
`availability`, retained. Commands are `cmd/play`, `pause`, `next`,
`previous`, `volume`, `user`, `device` and `slot`. The bridge never polls the
REST API. The retained tables use a 20,480-byte PubSubClient buffer, enough
for the worst-case 32-slot table with 64/64/255-byte fields (about 15.6 KB
with escaping). A publish larger than the buffer is refused with an explicit
log line instead of failing silently.

## Recovery and factory reset

There are two different resets. They are labelled explicitly in the SPA and
on `/network`.

### Clear network settings only

- SPA: Settings, "Clear network settings only".
- API: `POST /api/network/factory-reset`.
- `/network`: "Clear network settings only".

This clears the `net` namespace and reconnects with the compiled credentials.
Cartridges, users, devices, selections, counters, Spotify, MQTT and the PIN
are kept. Use it when the WiFi changed but the jukebox configuration is good.

### Full factory reset

- SPA: Settings, "Fully factory reset EVERYTHING" (two confirmations).
- API: `POST /api/factory-reset` (needs the PIN only when the gate is on).
- `/network`: "FULL factory reset (everything)", which prompts for the PIN
  only when the gate is on.
- Physical: hold **Random** for 10 seconds at boot, then release. The device
  clears everything and reboots.

This clears every namespace the firmware owns: `vulpdex` (settings and PIN),
the legacy `jukeslot` namespace, `net`, `slots`, `users`, `devices`, `sel`,
`counters`, `spotify`, `mqtt` and `last` (the last-played resume record). It reboots into compiled defaults
with the PIN **000000**. The opt-in web PIN gate stays **off** until it is
enabled again. Network settings are gone, so the device rejoins with the
compiled credentials (or opens the provisioning AP). This is also the PIN
recovery path: a lost PIN can always be cleared with the physical hold.

### Reader stall recovery

A poll is a bounded state machine, so the main loop keeps serving HTTP and OTA
while the PN532 is polled. A real transport failure (no ACK for the command
frame) counts toward the stall-recovery threshold: five in a row trigger an
in-place wake/InRelease/SAM sequence without a reboot, rate-limited to one
attempt per 15 s with exponential backoff to 120 s.

Some PN532 modules ACK `InListPassiveTarget` but never return the target frame,
even with no tag present and after a cold power cycle. That is treated as a
successful zero-target poll, not a failure: the firmware sends `InRelease`,
drains the SPI response, reports no tags and keeps polling. `/api/debug/reader`
shows `silent_polls` rising with `failures 0` and `recoveries 0`. If
`silent_polls` never falls after a tag is placed, the module's RF/antenna path
is not working (check VCC/GND, the antenna connector and the four SPI wires);
the firmware cannot read a UID the controller never sends.

## Troubleshooting

| Symptom | Cause and action |
|---|---|
| OTA dies near 90 percent with a USB reset | Host autosuspend of the CDC interface. Use `tools/ota.sh` (keepalive) or the direct `pio run -e ota` path. Retry once. |
| OTA authentication timeout | Known first-attempt behaviour after the keepalive opens the port. Retry. `tools/ota.sh` uses `tools/espota_long.py` (120 s accept) because `Update.begin()` erases the OTA partition before the device connects back. |
| Web page loads but `/api/log` returns an empty body | The 8 KB ring response is larger than the hotspot reliably carries. Request a smaller window with `?since=<recent seq>`. |
| A request hangs for up to about 5 seconds | The ESP32 WebServer is single-client. The firmware reaps an idle client after 4 seconds. A partial header line or body is bounded by the library's own 5-second read timeout. Retry. |
| Spotify requests fail with a TLS error | The pinned roots are DigiCert Global Root G2 and Starfield Root CA G2 (`src/spotify_ca.h`). If Spotify changes its chain, update the bundle. Do not disable verification. |
| Spotify DNS failures | The device uses static addressing with DNS 1.1.1.1 because the router resolver returned bogus Spotify addresses. Check the Network page. |
| Reader reports failures | Check `/api/debug/reader`: `ack_failures > 0` means the SPI command is not acknowledged (wiring/power). `silent_polls` with `failures 0` means the controller ACKs but never returns a target frame; check the antenna/RF path. Recoveries are rate-limited and bounded. |
| Device offline after a full factory reset | The `net` namespace is empty. The device uses compiled credentials and DHCP. Resolve `vulpdex-<suffix>.local`, or join the provisioning AP. |
| NVS data after a power loss | Slots, users and devices are stored as one atomic NVS blob per record. A power loss leaves the previous complete record or the new complete record. |

## Power-loss behaviour

NVS commits a key atomically: an interrupted write leaves the old entry
intact. Multi-field records (a slot's RFID/name/playlist, a user's
account/label, a device's source/last-seen day) are therefore written as one
packed blob under one key, with a magic and version header. A multi-field
REST request applies all fields in RAM and then commits each affected slot
once. Legacy per-field keys from earlier firmware are migrated on first boot
and removed. A true VBUS removal has not been tested (see `STEPLOG_.md`).

## Soak

`tools/soak.sh` samples a running device every 5 minutes: HTTP reachability,
version, boot count, free heap, reader polls/failures/recoveries, playing
state, tag count, MQTT state and stored volume. It fetches `/api/version`
once, then `/` once with `--compressed` (as a browser does) and records the
response code, decoded body size, `Content-Encoding` and wire Content-Length.
The single fetch avoids racing the one-client WebServer. It writes CSV and
flags a reboot, a heap below 30 KB, an HTTP or web-code failure, a decoded SPA
shorter than 40 KB, or new reader recoveries.

```sh
# start (default output device/soak-YYYYMMDD.csv)
SOAK_OUT=/path/to/soak.csv device/tools/soak.sh

# read the result when 24 hours have passed
device/tools/soak.sh report /path/to/soak.csv
```

The current schema appends `web_encoding` and `web_wire_size` to the older
columns. The report reads old files without those columns. The Phase 10 soak
verdict is PENDING until 24 hours have elapsed. Do not claim it passed early.

The soak uses only `/api/version` and `/`, both reachable with the PIN gate
off (the default) and with the factory PIN when the gate is on.

## Phase status

| Phase | Scope | Status |
|---|---|---|
| 0 | Skeleton, NVS, LittleFS, OTA, logs | PASS |
| 1 | Network, portal, static IP, NTP | PASS (physical Random hold was PENDING then, now full reset) |
| 2 | Reader, slots, registries | PASS (second unit PENDING) |
| 3 | Web configuration, PIN, import/export, notifications | PASS |
| 4 | Display and screens | PASS (visual legibility PENDING) |
| 5 | Buttons and menus | PASS (physical feel PENDING) |
| 6 | LED | PASS (physical colour PENDING) |
| 7 | Spotify | PASS |
| 8 | Device behaviour, pair, follow, auto-pause | PASS (random no-candidate and real rejection closed in 10.1, audio-safety exception recorded) |
| 9 | MQTT | PASS |
| 10 | Hardening, recovery, factory reset, soak, docs | Tests 1-5 PASS, test 6 (24 h soak) verdict PENDING. The 0.11.2 run was invalidated by the 0.12.0 rebrand; a fresh soak must start after the owner's testing and the reader hang are settled. |
| 13 | Dedicated reader/tag task, LED task, priorities, locking, 0.13.0 | PASS on the device: tag `0A-E8-05-88` read as `user`, count 1, after every OTA. Unknown-tag add/400 ms verify, stop/start, and web OTA verified. The 24 h soak has not been restarted. |

Phase 10.1 evidence is in `STEPLOG_.md` under "Phase 10.1 — SPA delivery and
pending tests". It covers gzip SPA delivery, the single-fetch soak, the two
closed Phase 8 tests, the reference MDI status icons and the opt-in web PIN.
The 0.12.0 rebrand evidence, including the NVS migration and the post-OTA
checks, is under "Phase 11 — Vulpdex rebrand" in `STEPLOG_.md`. The 0.13.0
reader/tag task work, lock map and device evidence are under "Phase 13 —
0.13.0 dedicated reader/tag and LED tasks".
The remaining physical tests are the 10-second Random hold, true VBUS power
loss, physical OTA interruption by cable pull, and the visual/feel checks
carried over from earlier phases.

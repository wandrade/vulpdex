# Vulpdex device firmware

Self-contained firmware for the Vulpdex jukebox on an ESP32-C3 SuperMini
(4 MB flash). The device owns configuration, the web UI, RFID cartridge
reads, playback decisions, the OLED, the LED strip and the buttons. Home
Assistant is optional through MQTT. The ESPHome tree is not a build or run
time dependency.

Repository: <https://github.com/wandrade/vulpdex>

Current firmware: **0.13.16**. It is built on the proven 0.11.2 reader base
(the 0.12.2/0.12.3 reader experiments are deliberately absent), keeps the
Vulpdex identity and NVS migration, and moves the reader/tag path, the web
server and the LED animation into dedicated FreeRTOS tasks. The protocol bytes
and timings are unchanged from 0.11.2: `InListPassiveTarget` with `MaxTg=2`
and no `MxRtyPassiveActivation` byte, the 150 ms response wait, the 64-byte
read window and the existing retry/recovery path. The 0.13.x line also adds
the inline Dashboard/Cartridges/Spotify/Devices UI, per-device display
aliases, the provisioning-only WiFi view and per-user Spotify Authorization
Code + PKCE login. See "Task model and locking (0.13.16)" and "Phase status"
below.

The release candidate stays below 1.0.0 because the 10-second Random-hold
factory reset and a true VBUS loss are physical tests that cannot be
exercised remotely.

The legacy ESPHome and Home Assistant implementation has been removed from the
repository. This firmware is now the only implementation.

## Rebrand and migration (0.12.0)

- Product, mDNS hostname, AP SSID and MQTT client id are now
  `vulpdex-<suffix>`. The suffix is the last two MAC hex digits, so this unit
  is `vulpdex-60.local` and `vulpdex-60`. The full MAC and the static IP
  `10.55.41.176` are unchanged. Two hex digits give 256 identities; if two
  units collide, set the `VULPDEX_SUFFIX` build override to a different short
  suffix.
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

## Task model and locking (0.13.16)

The ESP32-C3 has one core, so the task split is about ownership and
preemption, not parallelism. The reader/tag task is the only task that touches
the PN532 or the tag-to-slot-to-selection path. It never serves HTTP,
serialises JSON, draws the OLED or publishes MQTT. The web task is the only
task that calls the WebServer, including the raw web-OTA upload path. The loop
task keeps display, buttons, the slot timer, Spotify state machines and MQTT
publishing.

| Task | Priority | Stack (start / min free) | Owns |
|---|---|---|---|
| `reader` (reader + tag rules + unknown-tag add) | 3 (highest) | 10,240 / 7,616 B | PN532 poll/debounce/publish, unknown-tag add and 400 ms readback, pair rule, commands, selections, follow, auto-pause, notifications |
| `web` (WebServer) | 2 | 10,240 / 4,876 B | `handleClient`, idle-client reaper, all REST handlers, web OTA/Update |
| Arduino `loopTask` (display, buttons, slot timer, Spotify state machines, MQTT publish) | 2 | Arduino default | U8g2/I2C drawing, buttons, MQTT, registry/slot maintenance, ArduinoOTA |
| Spotify worker (`spotify.cpp`) | 1 | 10,240 / 5,276 B | TLS/HTTP, token refresh, PKCE exchange |
| `led` (50 ms animation and RMT show) | 0 (strictly lowest) | 3,072 / 2,432 B | WS2812 animation and `strip.show()` |

Arduino creates `loopTask` at priority 1. `setup()` raises it to 2 before the
workers start. The LED task uses `tskIDLE_PRIORITY` (0). At that level it
shares the scheduler with the idle task; measured under full reader/web load
it still ticked and called `strip.show()`, at an effective **~75 ms** update
interval rather than exactly 50 ms. That jitter is the cost of making it
strictly lowest priority.

One recursive FreeRTOS mutex with priority inheritance protects shared
in-RAM state. The lock is only ever taken for a snapshot or a state update.

| Locked state | Examples |
|---|---|
| Reader publish | tag1/tag2, kinds, count, revision, `isPresent`, inject/stop hooks |
| Cartridge tables | slot RAM and NVS writes, `at()` snapshots |
| Registries and selections | users, devices, aliases, selected user/device, per-user token keys |
| Settings | `DeviceConfig` snapshots and setters |
| Playback | target/job/player state used by tags, buttons and HTTP |
| Display inputs | warning request, random-pick label |
| Notification ring, log ring, counters | all cross-task reads and writes |
| LED | animation state, acknowledgement/rejection, brightness |

The state lock is never held across a PN532 SPI transaction, a U8g2/I2C draw,
an HTTP send or a network request. NVS writes are the remaining slow sections.
The counter flush was moved outside the lock after it produced a 43 ms hold.
The real worst case observed under web load is **38.7 ms**, at
`Registries::putUsers` (one user NVS write plus the selection self-heal), with
a maximum observed lock wait of **50.3 ms**. A log-ring JSON build held it for
9.3 ms. These are short enough that the next 200 ms PN532 poll is not missed,
because the poll transaction itself runs outside the lock, but they are the
honest bound and are not claimed to be smaller.

MQTT publishes only from the loop task. The bridge is driven by the services'
monotonic revision counters (reader, slots, registries, selections, settings,
playback), never by REST polling and never from the reader task.

## UI information architecture (0.13.16)

The top-level tabs are **Dashboard**, **Cartridges**, **Spotify**, **Devices**,
**Log** and a gear icon at the right that opens **Settings**. Settings is not a
text tab at the top level. Inside Settings a horizontal subtab row holds **Network**,
**MQTT**, **Web PIN**, **Config**, **Firmware/OTA** and **Factory reset**. The
subtab row scrolls on a phone and marks the active section. The firmware
notification service is unchanged, but the SPA has no notification cards,
toasts or history subtab: every event appears only in the **Log** tab as a
normal log line.

- **Dashboard** shows the live tags/kinds/count, now playing, selected
  user/device, LED brightness, play mode and volume. A bottom "Advanced status"
  checkbox reveals uptime, heap, reader counters, task priorities and stack
  headroom, lock statistics, OTA slots, IP/RSSI/SSID, LittleFS and MQTT state.
  Its open/closed state is remembered in `localStorage`; the device never
  depends on it.
- **Cartridges** is one inline-editable table with music first, then the thick
  divider and non-music entries. Only configured cartridges are shown. The
  instruction above the table says to place the cartridge/tag on the reader to
  register it, shows the live reader state, and switches to **All slots full**
  when the real free-RFID count reaches zero. The bin asks first and calls the
  existing remove endpoint.
- **Spotify** holds the registered Users table and the App credentials card.
  Only registered users are shown. The Add User button is visible while fewer
  than 12 users exist and becomes **All user slots used** when full. Label and
  account are inline-editable and the bin confirms before removal.
- **Devices** is one table with Device, Name, Source, State and a bin. Name is
  the display-only alias, saved inline, defaulting to the source. Source is
  read-only. Offline rows show the last-seen age when it is tracked. Only
  registered devices are shown.
- **Log** is a plain monospace view of every line in the device's 8 KB log
  ring, oldest first, with the sequence number and raw text. It fetches
  `GET /api/log?since=0` when the tab opens, then follows with the returned
  `next` cursor every 1.5 s while the page is visible (3.5 s while hidden).
  New lines append without re-rendering the buffer. Auto-scroll follows only
  while the reader is at the bottom; scrolling up pauses it and shows a
  **Jump to latest** button. A short note appears when the ring wrapped or
  lines were dropped. There is no clear action because the API has none. This
  is the only event view: the firmware notification ring, its codes and its
  log lines are unchanged, but there are no notification cards, toast overlays
  or history list in the SPA.
- **Settings -> Network** always shows editable SSID/password fields and Save,
  plus a real scan chooser with signal and lock indicators. Saving keeps the
  fields visible and reports joining, a wrong password, or the new IP/URL.
  Static addressing, the provisioning portal button and the network-only reset
  stay in the same subtab. The AP closes only after a successful join.
- **Provisioning-only view**: when `network.provisioning` is true (setup AP open
  and station down), the SPA hides every tab, the gear, all other settings
  subtabs, static addressing, resets and the portal button. Only the WiFi card
  (status, scan, SSID, password, Save, errors) remains. This is detected from
  the device state, not the URL, and a background poll collapses a second tab
  to the same view. The setup SSID is `vulpdex-<suffix>` and the address is
  `http://192.168.4.1/`, matching the OLED provisioning screen.
- **AP to WiFi handoff**: a successful join that started from the setup AP keeps
  the AP open for a **90 s grace** (`network.ap_grace_ms`). During the grace
  `/api/network` reports the new station IP, the AP page polls it, shows
  "Connected to <ssid> at <ip>", tells the user to switch the phone to that
  SSID and open `http://<ip>/` or `http://<hostname>.local/`, and offers an
  **Open device** button. The button best-effort calls
  `POST /api/network/portal/close` before navigating, and the 90 s grace closes
  the AP if that request is lost. A failed join keeps the AP and the saved
  fields.
- **Guided Spotify onboarding**: the **App credentials** card is always
  visible and never collapsible. Its "Spotify app setup" instructions sit in
  the same card as the Client ID/Secret/Refresh token fields: two columns on a
  wide screen (instructions left, fields right) and stacked instructions above
  the fields on a phone. The three owner steps, the developer dashboard link
  and the exact redirect URI in a copyable code block are visible at the same
  time as the inputs, without a click. **Users** is the only collapsible
  section: it auto-opens when credentials are configured and no users exist,
  collapses when users exist, and can be toggled by hand. The summary badges
  show the configured state and user count. A footer shows the firmware
  version from `/api/version` and the UI build, so a stale page is visible
  after an OTA. Secrets are never shown in clear. The API flags are
  `credentials_configured`, `users_count`, `user_slots_free` and
  `provisioning`, available on `/api/spotify` and under `onboarding` on
  `/api/status`.

## Device aliases, users and cartridge rows (0.13.16)

`DeviceRecord` now has a display-only `alias`. The effective name is the alias
if set, otherwise the Spotify source. Spotify matching, refresh, transfer and
pruning stay keyed by source and slot. `device:<name>` resolution tries the
alias first and then the source, so existing cartridges keep working after an
alias is added. The 30 s refresh, offline retention and prune do not touch a
retained alias. Export/import includes `alias`; old documents without it
default to the source. The device blob is version 2 and version-1 blobs are
migrated in place on boot.

Users are one inline-editable table. The label is the display name. The bin
confirms before removal. Empty user and device slots are never rendered.
Cartridge rows are never rendered when empty; a new cartridge is created by
placing an unknown tag, which the reader writes to the lowest free RFID slot
and verifies after 400 ms.

## Per-user Spotify login (0.13.16)

The owner chose Authorization Code + PKCE with a GitHub Pages bounce page.

- Registered redirect URI:
  `https://wandrade.github.io/vulpdex/spotify-callback.html`.
  The owner must add that exact URI to the Spotify app dashboard and enable
  GitHub Pages for the `docs/` folder.
- `GET /api/spotify/login` (web task, PIN-gated when the gate is on) creates a
  64-character verifier, a nonce and a 10-minute expiry in the `spotify` NVS
  namespace, computes the S256 challenge, and returns the
  `accounts.spotify.com/authorize` URL. The state is
  base64url(`{"n":nonce,"d":"http://<device>"}`).
- The static `docs/spotify-callback.html` reads `code`, `state` and `error`,
  decodes the state, accepts only `http://` targets in 10/8, 172.16/12,
  192.168/16 or `*.local`, and redirects to
  `<device>/api/spotify/callback?code=...&state=...`. It never logs or displays
  the code. `error=access_denied` gets a readable cancellation message.
- `GET /api/spotify/callback` validates the nonce and expiry, exchanges the
  code at `accounts.spotify.com/api/token` with the verifier and app client
  id/secret, fetches `/v1/me`, then matches the Spotify user id first, the
  display label second, and otherwise appends a user. It updates the account to
  the unique Spotify id, stores the refresh token in the separate `utok` NVS
  namespace keyed by user slot, sets the selection and redirects to
  `/#spotify?login=ok&slot=NN` or an error code. Tokens and codes are never
  logged or exported.
- The selected user's refresh token becomes the worker's active token for
  device refresh, transfer, play, transport and volume. An empty per-user
  token falls back to the app credential's refresh token. Follow-user switches
  the active token and forces a firmware/player refresh.
- The bounce page is **shared project infrastructure**, not per-device data.
  Each installer registers the same URI in their own Spotify app. To self-host,
  copy the single `docs/spotify-callback.html` file to any HTTPS static host,
  change `SpotifyClient::kRedirectUri` and the Spotify app dashboard to that
  URL, and rebuild. It has no dependencies and no server-side state.

The end-to-end browser login (real Spotify account) is still **PENDING USER
TEST**: add the redirect URI, enable Pages, open the device Spotify tab, press
Add User, approve in Spotify, and confirm the new label/token and the selected
user's device list.

## Liked Songs (0.13.31)

- The OAuth authorize scope list now includes `user-library-modify`. Existing
  per-user refresh tokens were minted before that scope and must
  re-authenticate (Spotify tab, Add User again) to grant it. The Spotify page
  states this. The app credentials themselves are unchanged.
- The Spotify worker reads `GET /v1/me/tracks/contains?ids=<track>` and writes
  `PUT /v1/me/tracks?ids=<track>` or `DELETE /v1/me/tracks?ids=<track>` with
  the active user's token. The playback controller caches the state for the
  current track id and refreshes it when the track changes or after a toggle.
- `/api/status` exposes `playback.liked`, `like_known`, `like_supported`,
  `like_pending`, `like_error` and `player.track_id`.
- `POST /api/like/toggle` returns `{ok, liked, track, track_id, known,
  supported, error}`. The state flips immediately and the Spotify write is
  confirmed by the worker. A 403 produces a clear re-authenticate message in
  `error` and a `like.error` notification.
- The Dashboard shows the heart beside Now playing and a Like button. Gold
  filled means liked, gold outline means not liked. The OLED draws a 12 px
  heart on line 3 at x=58, between the user and device columns, filled when
  liked and outline when not. No track means no heart. The user column is
  clipped to x 0-56 and the device column to x 72-127, so the heart cannot
  collide with either label.
- Notifications: `like.liked`, `like.unliked`, `like.error`, `like.no_track`.
- Live test 0.13.30-0.13.31: the heart outline rendered on the OLED
  (`line3.like.x=58`, visible, user `Werner` ended left of 56, device `MSI`
  started at 111) and on the Dashboard. The button injection produced
  `like.no_track` with no track, opened the user menu on hold, committed it on
  release, suppressed a Play tap during the menu, and two quick taps produced
  two tap actions. A real toggle was accepted optimistically. The library read
  returned 403 and 0.13.31 showed the re-authenticate message with the
  Development Mode allowlist hint. The write then failed on a TLS connect, and
  the state reverted with the error. The active token's scope string still
  lacks `user-library-modify`. Re-authenticate that user, then like and unlike
  a track and confirm the library and the filled heart. The physical GPIO9
  press remains **PENDING USER TEST** (owner must wire the button).

## Hardware

| Signal | GPIO |
|---|---|
| OLED SDA / SCL, 400 kHz, SSD1306 0x3C | 4 / 5 |
| PN532 SCK / MOSI / MISO / CS, 1 MHz, mode 0 | 6 / 7 / 20 / 10 |
| Play/Stop / Backward / Forward / Random / Repeat / Like | 0 / 1 / 2 / 3 / 8 / 9 |
| LED DIN, 15 WS2812 pixels, GRB | 21 |
| USB serial/JTAG | 18 / 19 |

GPIO8 is a strapping pin and may drive the onboard RGB LED. The firmware
never reconfigures it. GPIO9 is the BOOT strapping pin: the Like button is
wired there with `INPUT_PULLUP`, so **holding Like while powering on enters the
ROM download mode**. The firmware never drives GPIO9. If the owner moves the
button, build with `-DVULPDEX_LIKE_BUTTON_PIN=<gpio>`.

Partitions follow the plan: 1664 KiB app slots at 0x20000 and 0x1C0000,
64 KiB NVS at 0x9000, and a 384 KiB `littlefs` data partition at 0x360000.
The partition table is `partitions.csv`.

## Buttons and Like control

Every input is active low with `INPUT_PULLUP` and a 30 ms debounce. A tap is
press plus release before 600 ms and fires exactly one action on release. A
hold is 600 ms and fires exactly one hold. A release after a hold does nothing.
There is no double-tap detection and no tap lockout: two quick taps produce two
independent actions.

| Button | Tap | Hold |
|---|---|---|
| Play/Stop | play/pause only | splash until release (suppressed while a menu is open) |
| Backward | previous (menu scroll on press) | volume down |
| Forward | next (menu scroll on press) | volume up |
| Random | cycle Normal/Random | device menu, release commits |
| Repeat | cycle repeat off/all/one | LED brightness, release leaves |
| Like | like/unlike current track | user menu, release commits (no users: nothing) |

A Play tap while any menu is open neither commits the menu nor starts
playback. A Like tap while a menu is open is suppressed. A Like hold is
suppressed when a menu is already open. The Like release commits the user menu
only when that hold opened it.

Holding Play at the 600 ms threshold shows the splash immediately and keeps it
while the button is down, with no expiry. Release restores the previous screen
and never toggles playback. The held splash is suppressed while a menu is open.
The splash itself shows three centred lines: `vulpdex-60.local`, the full URL
`http://<ip>/`, and `vX.Y.Z`. The URL drops to the smaller font if font 10
would clip. The boot splash remains a one-shot 4 s screen after the first join
and NTP sync. The display mirror reports `held_splash`.

## Repository layout

```
firmware/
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
- `firmware/secrets.h`, copied from `secrets.example.h` and filled in:
  `WIFI_SSID`, `WIFI_PASSWORD`, `OTA_PASSWORD`, `AP_PASSWORD`.
- Host and device on the same LAN for OTA and the web UI.

Every PlatformIO command goes through `firmware/tools/pio.sh`. It runs the
build in the tool container with the USB device, host networking, the
persistent PlatformIO cache, and the OTA password read from `secrets.h`.

## Build

```sh
firmware/tools/pio.sh run
```

The app must stay under 1664 KiB (1,703,936 bytes). The 0.13.16 image is
1,587,488 bytes with 82,868 bytes of static RAM. Free heap on the test unit
ranged from about 35 KB during Spotify TLS allocations to about 88 KB idle;
the final idle sample was 87,964 B. The build generates `src/web_spa_generated.h` from
`src/web_spa.html` and regenerates `src/mdi_icons.h` from the reference MDI
font when Pillow is available. The linker figure and `firmware.bin` size are
recorded in `STEPLOG_.md`.

## First install over serial

Serial is only needed for the first install, a partition change, or a
recovery. After that, use OTA.

```sh
firmware/tools/pio.sh run -t erase
firmware/tools/pio.sh run -t buildfs      # first install only
firmware/tools/pio.sh run -t upload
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
VULPDEX_OTA_HOST=10.55.41.176 firmware/tools/ota.sh
```

If the keepalive container resets the board mid-transfer (observed at about
87 percent), use the direct PlatformIO OTA environment:

```sh
VULPDEX_OTA_HOST=10.55.41.176 firmware/tools/pio.sh run -e ota -t upload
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
- **Log**: the raw 8 KB device log ring with live follow and a wrap note.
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

### Reader polling, empty-field silence and quiet recoveries

The proven `InListPassiveTarget` command is the two-byte form: `MaxTg=2`,
`BrTy=106k`, `MxRtyPassiveActivation` omitted. On this controller an empty
antenna ACKs the command and then returns no frame. That is the controller's
empty-field behavior, not a transport failure. Counting it as a failure and
re-running SAM made 0.13.23-0.13.27 churn recoveries on a healthy reader. The
earlier 0.12.x hardware conclusion was the same misreading.

0.13.28 changed the accounting. ACK-but-no-response is a zero-target read. It
increments `response_timeouts` for diagnostics, not `failures`, and never
triggers SAM recovery. Only a missing/invalid ACK or a frame parse error is a
real failure. Status reads are spaced by 5 ms like the proven `wait_ready_`.

0.13.28 also tested `MxRtyPassiveActivation=1` with a 300 ms window. This
controller still ACKed and returned no frame at rest, so the finite-retry
parameter did not produce a prompt `NbTg=0`. 0.13.29 therefore keeps MxRty
omitted and uses a 400 ms window, the shortest that covers the observed
147-360 ms single-tag responses. A silent poll publishes zero targets and ages
an old tag out after the 1500 ms hold.

Verified at 0.13.29 with no tag visible: 89 polls, then 52 after a clean
restart, `failures=0`, `recoveries=0`, `ack_failures=0`, one silent read per
poll, poll time ~400 ms. Verified again on 0.13.31 with tag `DB-C3-87-FE` on
the antenna: 1,079 polls, `failures=0`, `recoveries=0`, `ack_failures=0`,
`tag1=DB-C3-87-FE`, `count=1`, `max_response_ms=335` inside the 400 ms window.
The `response_timeouts` counter still records the empty-field silent reads.
It is a diagnostic, not a failure. An injected-tag check also produced
`count=1` and queued the media playlist to `bazzite`.

## Phase 16 — 0.13.23-0.13.29 live fixes

- **Playback target.** A media cartridge now starts the current selected device
  if it is online, then the user's player, then the last player. Verified on
  the live tag path: `TAGS: media 'Pine and Resin' ... queued on 'bazzite' for
  user 01`, followed by `PLAY: playback confirmed on 'bazzite'`. A direct
  `play_context` test also targeted `bazzite` at stored volume 0.50.
- **Dirty-save UI.** Dashboard settings, Cartridges, Spotify users and Devices
  keep edits in per-tab dirty maps. One Save per tab is disabled until a field
  changes. Changed fields get a gold border/tint. Save is gold with near-black
  text. A batch PUT applies all valid rows or none, rejected rows keep their
  edits, background refresh merges without clobbering dirty values or focus,
  and leaving a dirty tab prompts. Verified in WebKitGTK: two dirty cartridge
  rows enabled Save and saved atomically. An invalid playlist rejected with no
  partial write and kept the dirty row. A dirty typed value survived a
  tag-added row. Cancel stayed on Cartridges, accept moved to Devices.
- **Muted palette and branding.** Base `#123F3B`, cards `#174A45`, text
  `#E6E1D3`, muted `#A9B5AE`, near-black `#151515`, softer borders. The gold
  token is `#D0A94F`, one step above the requested `#C9A24A` so gold text
  keeps 4.5:1 on the cards (`#C9A24A` is 4.16:1 there). Contrast measured:
  text/base 8.93, text/card 7.65, muted/card 4.71, gold/card 4.51,
  black/gold 7.61. The 124x80 logo and 128x128 icon are embedded as PNG data
  URIs with favicon and apple-touch-icon links. WebKit showed the rendered
  logo at 55x36 in the 16 px header, both icons as PNG data URIs, and footer
  `firmware 0.13.29` / `UI build 2026-12-04.5`.
- **Spotify layout and onboarding.** Users is always visible. App credentials
  is a `<details>` that auto-opens when unconfigured and collapses when
  configured. The full setup guide, redirect URI and copy button are inside
  the App card. WebKit verified `before=false`, `afterOpen=true`,
  `afterClose=false`, users visible and not inside a `<details>`.
- **Boot-tag suppression.** A media tag already on the reader at boot does not
  start. The Dashboard shows a visible message naming the tag and asking the
  owner to lift it and place it again. Verified by driving the real status
  renderer with a boot-tag payload: the message rendered at 13.6 px in the
  danger colour and was visible on Dashboard.
- **Reader timing and accounting.** 0.13.28 stopped counting ACK-but-no-response
  as failure or recovery. The empty-field silence is a zero-target read.
  MxRty=1 was tested and still returned no frame at rest, so 0.13.29 keeps the
  proven two-byte command and uses a 400 ms window. No-tag baseline: 89 polls,
  0 failures, 0 recoveries, ~400 ms polls. The tag-present half is pending a
  confirmed tag on the antenna. The 24 h soak has not been restarted.

## Troubleshooting

| Symptom | Cause and action |
|---|---|
| OTA dies near 90 percent with a USB reset | Host autosuspend of the CDC interface. Use `tools/ota.sh` (keepalive) or the direct `pio run -e ota` path. Retry once. |
| OTA authentication timeout | Known first-attempt behaviour after the keepalive opens the port. Retry. `tools/ota.sh` uses `tools/espota_long.py` (120 s accept) because `Update.begin()` erases the OTA partition before the device connects back. |
| Web page loads but `/api/log` returns an empty body | The 8 KB ring response is larger than the hotspot reliably carries. Request a smaller window with `?since=<recent seq>`. |
| A request hangs for up to about 5 seconds | The ESP32 WebServer is single-client. The firmware reaps an idle client after 4 seconds. A partial header line or body is bounded by the library's own 5-second read timeout. Retry. |
| Spotify requests fail with a TLS error | The pinned roots are DigiCert Global Root G2 and Starfield Root CA G2 (`src/spotify_ca.h`). If Spotify changes its chain, update the bundle. Do not disable verification. |
| Spotify DNS failures | The device uses static addressing with DNS 1.1.1.1 because the router resolver returned bogus Spotify addresses. Check the Network page. |
| Reader reports failures | `ack_failures > 0` means wiring/power. Healthy ACKs with `response_timeouts` at rest are the PN532's empty-field silence, not a failure: it is treated as zero targets and does not recover. If a confirmed tag on the antenna still gives `count=0`, check the antenna/RF path. |
| Device offline after a full factory reset | The `net` namespace is empty. The device uses compiled credentials and DHCP. Resolve `vulpdex-<suffix>.local`, or join the provisioning AP. |
| NVS data after a power loss | Slots, users and devices are stored as one atomic NVS blob per record. A power loss leaves the previous complete record or the new complete record. |

## Power-loss behaviour

NVS commits a key atomically: an interrupted write leaves the old entry
intact. Multi-field records (a slot's RFID/name/playlist, a user's
account/label, a device's source/last-seen day) are therefore written as one
packed blob under one key, with a magic and version header. Multi-slot batch
writes (re-pack, move, import, replaceAll) first stage every new record under
temporary keys, then write one commit record, then apply the primary keys.
Boot finishes a committed journal before loading the tables, so a power cut
cannot duplicate or lose records. A multi-field REST request applies all
fields in RAM and then commits each affected slot once. Legacy per-field keys
from earlier firmware are migrated on first boot and removed. A true VBUS
removal has not been tested (see `STEPLOG_.md`).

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
# start (default output firmware/soak-YYYYMMDD.csv)
SOAK_OUT=/path/to/soak.csv firmware/tools/soak.sh

# read the result when 24 hours have passed
firmware/tools/soak.sh report /path/to/soak.csv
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
| 14 | Dashboard/Cartridges/Spotify/Devices UI, aliases, per-user PKCE, provisioning view, guided onboarding, 0.13.16 | PASS on the device for tag reads, registration, aliases, inline tables, scan, save/reconnect, web OTA and PKCE URL/state/callback rejection. Real Spotify browser login and the phone-on-AP wrong-password step are PENDING USER TEST. The 24 h soak has not been restarted. |
| 15 | Short identity `vulpdex-60`, 0.13.21 | PASS: id, mDNS, AP SSID, MQTT client/topic id and OTA all use `60`. The full MAC and IP are unchanged. |
| 16 | Dirty-save, muted palette, boot-tag hint, selected-device playback target, reader accounting, 0.13.23-0.13.29 | UI/playback PASS in WebKit and on the live tag path. Reader accounting PASS at rest and with a tag: 0 failures, 0 recoveries, empty-field silence is zero targets, and tag `DB-C3-87-FE` held `count=1` with `max_response_ms=335` in the 400 ms window. 0.13.28 MxRty=1 still returned no frame at rest, so 0.13.29 keeps MxRty omitted. The 24 h soak has not been restarted. |
| 17 | Liked Songs, Like button, OLED/web heart, notifications, 0.13.31 | API, cache, OLED outline and Dashboard outline/filled PASS in code and WebKit. Button injection PASS: like no-track, user menu on Like hold, commit on release, Play tap suppressed during the menu, two taps -> two actions. Real like/unlike and filled OLED PENDING user re-authentication for `user-library-modify`. Physical GPIO9 press PENDING owner wiring. |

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

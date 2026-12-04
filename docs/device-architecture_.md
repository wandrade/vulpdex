# Device firmware: feasibility and plan

An investigation into replacing the ESPHome + Home Assistant premise with a
self-contained firmware on the ESP32-C3. The device would own everything:
configuration, cartridge table, Spotify authentication and playback, screens,
LED and buttons, with an on-device web page for setup and status. Home
Assistant becomes optional, fed over MQTT.

Verdict: feasible on this hardware. The limits that matter are TLS memory, the
OAuth redirect, and the 4 MB flash partition. None of them blocks the design.

---

## 1. What stays, what moves

Everything the device already owns stays conceptually identical and is ported:

- 32 cartridge slots, each RFID, name and playlist, with the ordering rules
  (music, empty, unused, then resume, random, device, user), gaps preserved.
- 12 users and 24 devices, sticky numbers, append-only, offline retention.
- The three-line status screen, marquee, all screens and their priority order.
- The cartridge, hand, transport, shuffle and repeat icons and the per-type
  CD marks, the slide animation and the static empty slot.
- The LED behaviour: one pulse then solid, brightness 0 exception, per-pixel
  wave on the 15-pixel strip.
- The five-button map, tap and hold, menus, the dirty guard.
- The playlist field formats and the four reserved commands.

What moves off Home Assistant:

- Spotify authentication and token refresh.
- Device discovery and source selection.
- Play, pause, skip, volume, shuffle and repeat.
- Playlist resolution and playback state polling.

What Home Assistant loses entirely: the package, the dashboards, the follow
automations, the template sensors and the input helpers.

---

## 2. Framework choice

| Option | Verdict |
|---|---|
| Arduino-ESP32 with PlatformIO | **Chosen.** Mature libraries for every part, TLS included. Fastest credible path. |
| ESP-IDF from scratch | Most control, but re-implementing web, OTA, JSON, MQTT and OAuth costs weeks for no gain here. |
| MicroPython | TLS and a web UI on 400 KB is painful, and the PN532 two-target path has no good library. |

Arduino-ESP32 3.x on the C3, built with PlatformIO, single-threaded state
machine in `loop()`. No RTOS tasks except the WiFi stack. Everything else is
cooperative: one TLS request at a time, OLED and buttons on timers.

### Libraries

| Concern | Library | Notes |
|---|---|---|
| WiFi provisioning | WiFiManager | Captive portal, SSID and password form, NVS. |
| Web server | ESPAsyncWebServer + AsyncTCP | Serves the SPA and REST endpoints. Do not run it while a TLS handshake is in flight; the C3 is tight. A synchronous server is the fallback. |
| JSON | ArduinoJson 7 | Small documents, streaming for the player response. |
| OLED | U8g2 | SSD1306 128x64, I2C. Full primitive set for the existing screens. |
| Reader | Adafruit PN532 | SPI, `inListPassiveTarget` with MaxTg 2. |
| LED strip | FastLED | 15 WS2812 on RMT, per-pixel colour. |
| MQTT | PubSubClient | Plain LAN, small buffers. |
| Storage | Preferences | NVS for everything. |
| OTA | ArduinoOTA plus a web upload page | Two paths, one always available. |
| TLS | WiFiClientSecure | mbedTLS, one long-lived connection with keep-alive. |

---

## 3. Memory and flash budget

The ESP32-C3 has 400 KB SRAM, about 320 KB usable. Rough budget at runtime:

| Consumer | Approximate |
|---|---|
| WiFi stack | 50–60 KB |
| mbedTLS, one connection | 35–45 KB |
| Web server and SPA buffers | 15–25 KB |
| ArduinoJson documents | 2–6 KB |
| U8g2 page buffer | 1 KB |
| PN532 and LED buffers | 1–2 KB |
| Application and stacks | 100 KB |

That leaves 50–80 KB of headroom. The rules that keep it there: one TLS
connection reused with keep-alive, no concurrent HTTPS and large web responses,
256–512 byte JSON buffers, and the SPA fetched as static files rather than
generated in RAM.

Flash is 4 MB. Suggested layout:

| Partition | Size |
|---|---|
| nvs | 24 KB |
| otadata | 8 KB |
| app0 | 1.6 MB |
| app1 | 1.6 MB |
| LittleFS, SPA assets and logs | 512 KB |
| coredump | 64 KB |

The application must stay under 1.6 MB. With TLS, U8g2 fonts and the PN532
library, estimate 1.2–1.4 MB built with `-Os`. Tight but feasible. If it grows,
drop the second OTA slot and use serial-only recovery, which is a poor trade.

---

## 4. Spotify authentication

This is the part with the real design decision. Spotify requires Premium for
playback control, and its OAuth redirect rules do not accommodate a LAN device
comfortably.

### Option A, recommended: refresh token pasted once

1. The user creates a Spotify app once, in the developer dashboard, with the
   redirect URI `http://127.0.0.1:8888/callback`, which Spotify allows for
   loopback.
2. A one-time helper, a small script on a laptop or phone, opens the authorize
   URL, captures the code on loopback, exchanges it, and prints the refresh
   token.
3. The device page accepts Client ID, Client Secret if the app is confidential,
   and the refresh token. It stores them in NVS.
4. The device refreshes its own access token every hour with
   `POST https://accounts.spotify.com/api/token`, Basic auth with the client id
   and secret, `grant_type=refresh_token`.

No HTTPS server on the device, no certificate, no public endpoint. The refresh
token survives reboots and only dies if the user revokes the app.

### Option B: full on-device flow, PKCE

The device runs a small HTTPS server with a self-signed certificate and
registers `https://<device>.local:8443/callback` as the redirect URI. The
authorize page is shown to the user, the callback exchanges the code with PKCE,
and the refresh token is stored.

Costs: a self-signed certificate the phone must accept, mDNS resolution on the
phone, a stable address, and about two extra days of work. Worth it only if
setup without a laptop matters.

### Scopes

`user-read-playback-state`, `user-modify-playback-state`,
`user-read-currently-playing`. Nothing else is needed, because playback is by
context URI and the device list comes from the player API.

### Token handling

- Access token in RAM, refreshed at 50 minutes or on a 401.
- Refresh token, client id and secret in NVS.
- A failed refresh sets a visible device state and the warning screen, never a
  silent retry loop. Spotify answers 400 `invalid_grant` when the app is
  revoked or the secret changed.

---

## 5. Spotify API surface

| Need | Call |
|---|---|
| List speakers | `GET /v1/me/player/devices` |
| Move the session | `PUT /v1/me/player` with `device_ids` and `play` |
| Start a playlist | `PUT /v1/me/player/play?device_id=` with `context_uri` |
| Pause | `PUT /v1/me/player/pause` |
| Next and previous | `POST /v1/me/player/next` and `/previous` |
| Volume | `PUT /v1/me/player/volume?volume_percent=` |
| Shuffle | `PUT /v1/me/player/shuffle?state=` |
| Repeat | `PUT /v1/me/player/repeat?state=track|context|off` |
| Now playing | `GET /v1/me/player`, polled at 2–5 s while playing, 30 s while paused |
| Playlist name and metadata | `GET /v1/playlists/<id>` when the cartridge needs a title |

Playlist links are parsed locally, `open.spotify.com/<type>/<id>` to
`spotify:<type>:<id>`, and bare URIs are accepted unchanged. No API call is
needed to normalise a cartridge.

Rate limits: Spotify answers 429 with `Retry-After`. The client must honour it,
hold a single request in flight, and back off. Polling faster than the player
needs is the usual cause of trouble.

The "resume", "random", "user:" and "device:" commands keep their exact
semantics, implemented on the device against its own slot table.

---

## 6. The web page

Served from LittleFS on port 80, plain HTTP on the LAN, optional PIN on entry.
A small single-page app, about 60–120 KB gzipped, with REST endpoints:

| Endpoint | Purpose |
|---|---|
| `GET /api/status` | reader state, tags, selections, playback, LED, uptime, versions |
| `GET/PUT /api/slots` | read and write the 32 cartridge entries |
| `GET/PUT /api/users` | 12 user entries |
| `GET/PUT /api/devices` | 24 device entries and the online map |
| `GET/PUT /api/settings` | LED, play mode, brightness, movement rules |
| `GET/PUT /api/network` | SSID, password, static address |
| `GET/PUT /api/spotify` | client id, secret, refresh token, scopes, test button |
| `GET/PUT /api/mqtt` | broker, port, user, password, topic prefix, enable |
| `POST /api/ota` | firmware upload |
| `POST /api/restart` | reboot |
| `GET /api/log` | recent log ring buffer |

The page mirrors the current dashboards: status at the top, cartridge table
with slot, name, playlist and ID, per-slot editor, user and device lists, LED
settings and the Spotify section. It is the only UI for configuration; the OLED
keeps its own menus for device-side changes.

First boot with no WiFi runs a captive portal, and the same page is reachable
there for SSID and password.

---

## 7. MQTT, optional

Off by default. When enabled, the device publishes:

- `jukeslot/<id>/state` as one retained JSON: tags, kinds, count, selections,
  playback, LED, firmware version.
- `jukeslot/<id>/slots`, `/users`, `/devices` retained JSON, the full tables.
- `jukeslot/<id>/availability` with a last will.
- Optional Home Assistant discovery topics `homeassistant/.../config`, retained.

Commands are optional too: `play`, `pause`, `next`, `previous`, `volume`,
`select_device`, `select_user`. Home Assistant is then a consumer of the device,
never a dependency. No MQTT means the box is fully device.

MQTT runs in plain TCP by default. TLS to a broker is possible with the same
caveat as Spotify: one secure connection at a time and careful buffers.

---

## 8. Device-side behaviour port

The following are ported one to one from the current firmware, which becomes
the specification:

- The NFC reader loop, two targets, 1500 ms presence hold, classification by
  slot playlist.
- The change handler requested by the user: on any tag change, classify what
  changed and act. User added selects the user, device added selects the
  device, user or device removed does nothing, media added starts its playlist,
  media removed pauses when no playback cartridge remains. The device makes
  this decision itself; it calls Spotify, it does not ask Home Assistant.
- The slot ordering pass, with its debounce and its hold-off during reads.
- The slot write guards: no empty-over-non-empty, no overwriting a registered
  RFID, boot window.
- The menu state machines, the dirty guard, the tap and hold timings.
- The screens, their priority and every geometry value from the current OLED
  code.

---

## 9. Effort

For one experienced developer, focused work:

| Work package | Estimate |
|---|---|
| Project skeleton: PlatformIO, partitions, WiFi, NVS, OTA, logging | 3–5 days |
| Web app and REST: status, config, editors, OTA page, auth PIN | 8–12 days |
| OLED port: fonts, primitives, icons, all screens, menus | 8–12 days |
| PN532 two-tag reader and change handler | 3–5 days |
| LED strip and buttons, tap and hold state machines | 3–5 days |
| Spotify client: auth, refresh, devices, playback, polling, errors | 8–12 days |
| Ordering engine, registries, commands, guards | 4–6 days |
| MQTT state, config and discovery | 3–4 days |
| Testing, tuning, memory work, field hardening | 8–12 days |

Total: roughly 7–11 weeks of focused work. First usable build, WiFi plus web
plus reader plus play and pause, in about three weeks.

Phasing:

1. Skeleton and provisioning, a page that lists the reader and sets WiFi.
2. Cartridge table and the web editors, the reader writing and matching tags.
3. Spotify auth by refresh token, play, pause, next, previous, volume.
4. Screens, LED and buttons, the full device behaviour.
5. MQTT and optional discovery.
6. Hardening: guards, recovery, memory soak test, OTA rollback.

---

## 10. Risks

| Risk | Mitigation |
|---|---|
| TLS memory pressure | One connection, keep-alive, small buffers, no concurrent large web response. Soak test with Spotify polling while the web page is open. |
| OAuth redirect on a LAN device | Refresh-token paste is the default path. Full PKCE flow is optional. |
| Flash over 1.6 MB | `-Os`, strip unused fonts and libraries, LittleFS assets compressed. Measure early. |
| Spotify rate limits | Single request in flight, honour `Retry-After`, poll slowly. |
| PN532 lock-ups | The PN532 handles its own collision; keep a watchdog that resets the reader state and reports. A power switch on the module remains the last resort. |
| Web UI security | PIN plus LAN-only. Never expose the device page to the internet; the refresh token and client secret live in NVS. |
| Losing the working box | The ESPHome project stays in the tree, untouched, as the fallback. The device firmware is a separate PlatformIO project. |

---

## 11. Recommendation

Build it as a separate PlatformIO project in this repository, for example
`device/`, leaving the ESPHome firmware intact as the reference and the
fallback. Port the screens and rules from the existing code, which is already a
precise specification. Start with the skeleton and the reader, then Spotify by
refresh token, then the screens, and add MQTT last.

The only decision needed before starting is the Spotify setup path: refresh
token pasted once, or a full on-device OAuth flow with a self-signed
certificate. The first is recommended for the device you have.

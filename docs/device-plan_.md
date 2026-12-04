# Device firmware: architecture and step-by-step plan

Revision 2, after three audits against the current code. This plan replaces the
ESPHome plus Home Assistant premise with one self-contained firmware on the
ESP32-C3. The device owns configuration, authentication, playback decisions,
screens, LED and buttons. Home Assistant is optional through MQTT.

Ground rules:

- One step at a time. Every step has acceptance tests run on the physical box.
  The next step starts only when the previous step's tests pass.
- Every behaviour of the reference implementation appears here or is listed in
  section 12 as a deliberate deviation.
- The reference is the current tree: `firmware/`, `firmware/components/pn532_multi`
  and `homeassistant/templates/jukeslot_package.yaml.tmpl`. Those legacy paths
  keep their original `jukeslot` name on purpose. Where this plan and the
  reference disagree, section 12 records it.
- Constants in section 5 are the reference values. Do not invent different ones.

---

## 1. Architecture

### 1.1 Layers

```
+---------------------------------------------------------------+
| Web UI (SPA in LittleFS)      MQTT bridge (optional)          |
+---------------------------------------------------------------+
| REST API /api/*               MQTT state, commands, discovery |
+---------------------------------------------------------------+
| Application: TagHandler, SlotStore, Registries, Playback,     |
|              Notification, Menu                                |
+---------------------------------------------------------------+
| Services: SpotifyClient, Reader, Display, Led, Buttons,       |
|           Network, Time, ConfigStore, Log, Identity           |
+---------------------------------------------------------------+
| Platform: Arduino-ESP32, FreeRTOS WiFi stack, mbedTLS, NVS    |
+---------------------------------------------------------------+
```

Single-threaded cooperative loop. One TLS request in flight. All waits are
state machines ticked from `loop()`; no `delay()` over 10 ms. The reference's
blocking waits become timed states.

### 1.2 Modules

| Module | Responsibility |
|---|---|
| `Identity` | MAC suffix, device name, hostname, AP SSID, MQTT client id, topic id. |
| `ConfigStore` | NVS: network, spotify, mqtt, settings, slots, users, devices, selections, volume, counters, schema. |
| `NetworkService` | Station join, portal after 5 s of failure, reconnect backoff, NTP. |
| `WebUi` | HTTP server, SPA, REST, PIN, OTA upload, JSON import and export. |
| `ReaderService` | PN532 SPI, 1 MHz, poll 200 ms, 1500 ms hold, two targets, kinds, ranking. |
| `SlotStore` | 32 entries, field limits, normalisation, guards, ordering pass, move, remove. |
| `Registries` | 12 users, 24 devices, sticky numbers, append-only, normalisation, offline retention, prune. |
| `Registration` | User registration from a person-initiated tag read, label precedence. |
| `TagHandler` | Every tag change: classify what changed, apply the rule table in 5.3. |
| `PlaybackController` | Devices, transfer, play, pause, next, previous, volume, shuffle, repeat, state poll, follow rules, last-played state. |
| `SpotifyClient` | Token refresh, HTTP, JSON, 429 handling. |
| `Notification` | The message catalogue in section 7, to the web UI and the log. |
| `DisplayService` | U8g2 screens, priority, marquee, icons, animation. |
| `LedService` | 15 pixels, families, wave, pulse and solid. |
| `ButtonService` | Five buttons, timing in 5.4. |
| `MenuService` | User and device menus, five-row window, dirty commit. |
| `MqttBridge` | Optional publish and commands, section 9. |
| `LogService` | 8 KB boot buffer, ring buffer, serial and `/api/log`. |

### 1.3 Data model

| Key | Shape |
|---|---|
| `slots[32]` | `{ rfid:64, name:64, playlist:255 }` |
| `users[12]` | `{ account:64, label:64 }` (the reference stores `entity|label`) |
| `devices[24]` | `{ source:128, last_seen_day:int, online:bool }` |
| `settings` | `{ user:2, device:2, play_mode, led_brightness:0..100, stored_volume:0..1, shuffle, repeat }` |
| `network` | `{ ssid, password, static, ip, mask, gw, dns }` |
| `spotify` | `{ client_id, client_secret, refresh_token }` (access token in RAM) |
| `mqtt` | `{ enabled, host, port, user, password, prefix, discovery }` |
| `meta` | `{ version, schema, boot_count }` |

`stored_volume` defaults to 0.5 and is restored at boot. It is pushed to the
target player whenever the target changes, and external changes are adopted
under the guard in 5.5.

### 1.4 Identity

- Board MAC read at boot. Suffix is the last six uppercase hex digits, lowercase
  in identifiers: `887360`.
- Device name `vulpdex-<suffix>`, hostname the same, AP SSID
  `vulpdex-<suffix>`, MQTT client id `vulpdex-<suffix>`.
- The MAC suffix must be computed at runtime; it is not a build constant.
- A collision is impossible in practice with six digits. If one ever occurs,
  `VULPDEX_SUFFIX` build flag overrides it.

### 1.5 Pins

| Signal | GPIO |
|---|---|
| OLED SDA / SCL, 400 kHz | 4 / 5 |
| PN532 SCK / MOSI / MISO / CS, 1 MHz, mode 0 | 6 / 7 / 20 / 10 |
| Play/Stop | 0 |
| Backward | 1 |
| Forward | 2 (strapping) |
| Random | 3 |
| Repeat | 8 (strapping, may drive an onboard RGB LED) |
| LED DIN, 15 pixels, WS2812, GRB | 21 |
| USB serial/JTAG | 18 / 19 |

GPIO9 BOOT stays unused.

### 1.6 Flash: 4 MB, 4 KiB aligned

```
# Name,   Type, SubType, Offset,  Size
nvs,      data, nvs,     0x9000,  0x10000   # 64 KiB
otadata,  data, ota,     0x19000, 0x2000
phy_init, data, phy,     0x1B000, 0x1000
app0,     app,  ota_0,   0x20000, 0x1A0000  # 1664 KiB
app1,     app,  ota_1,   0x1C0000,0x1A0000  # 1664 KiB
littlefs, data, spiffs,  0x360000,0x60000   # 384 KiB
coredump, data, coredump,0x3C0000,0x10000   # 64 KiB
```

Total 3.83 MiB, leaving slack. The app must stay under 1664 KiB. NVS at 64 KiB
covers the tables (about 17 KiB raw), their update copies and NVS overhead.

### 1.7 Repository

```
device/
  platformio.ini
  partitions.csv
  data/                      SPA assets
  src/
    main.cpp  identity.*  config_store.*  network.*  web_ui.*
    reader.*  slots.*  registries.*  registration.*  tag_handler.*
    playback.*  spotify.*  notification.*  display.*  led.*  buttons.*
    menus.*  mqtt_bridge.*  log.*
  test/
  tools/pio.sh               containerised PlatformIO with USB access
  secrets.example.h          copy to secrets.h (gitignored) for first boot
  STEPLOG_.md                per-step test evidence
```

### 1.8 Deliberate changes from the reference

| Change | Reason |
|---|---|
| Status screen is the fallback, not gated on an HA client | There is no HA client. A "link-down" screen is driven by the device health signal: WiFi down, or Spotify unreachable for more than 60 s while a token exists. |
| Splash triggers after the first network join plus NTP sync, not on an HA client | Device has no HA. |
| LED green acknowledgement follows every user/device tag applied, not only the primary | Position no longer decides anything. Recorded as a deviation. |
| Random Enhanced sends no shuffle call | Smart Shuffle is read-only in Spotify. Same as the reference. |
| Remove slot clears and re-packs by class | The reference repacks immediately. Gaps apply to the registries, not to cartridge slots. |
| Factory reset is triggered from the web UI and by holding Random at boot, not Repeat | GPIO8 is strapping and must not be held at boot. |
| AP fallback after 5 s, as the reference, not 30 s | Keep the reference timing. |
| Playback waits are state machines, not blocking | Required by the cooperative loop. |

---

## 2. Feature inventory

The reference's behaviours, numbered, each traced in section 11.

### Reader

1. SPI PN532, mode 0, 1 MHz, CS GPIO10.
2. Poll every 200 ms; failed poll is treated as no tags and retried.
3. `inListPassiveTarget`, MaxTg 2, ISO 14443 A, 106 kbps.
4. UIDs of 4, 7 and 10 bytes, uppercase hex with hyphens.
5. Presence hold 1500 ms per tag, renewed on each sighting.
6. Stable two-slot publishing; a surviving tag collapses into slot 1 when slot 0 expires.
7. Kind from the slot playlist: `user:`, `device:`, media (a real `type:id` or `spotify:`), everything else `other`. Blank, `resume` and `random` are `other`.
8. Ranking: media 2, other 1, user/device 0. Higher kind is published first; equal keeps reader order.
9. Publish tag 1, tag 2, both kinds, count and poll time every poll.
10. Reader failure longer than the hold is indistinguishable from removal and follows the removal rule.

### Slots

11. 32 slots, RFID 64, name 64, playlist 255 characters.
12. Playlist normalisation: `open.spotify.com` links including `/intl-xx/` locales, `spotify:type:id`, `type:id`, bare id to `playlist:id`. Accepted types playlist, album, artist, track, show, episode. Unknown types rejected, previous value kept.
13. Non-canonical but valid values are rewritten to `type:id` on cache rebuild and at boot.
14. Classes: `random`, `resume`, `user:`, `device:` by playlist first. Then unused means empty RFID regardless of name or playlist. Then a registered RFID with empty playlist is an empty cartridge. Everything else is music.
15. Ordering: music from 01 ascending, empty cartridges after, unused gap, commands packed downward from 32 in the order resume, random, device, user. Within a class, current slot ascending; for the bottom block the first current slot takes the highest target.
16. Re-pack is a swap-based permutation with a 128-iteration guard, idempotent, suppressing its own writes.
17. Re-pack scheduled 500 ms after the last slot write, checked every 50 ms, held off for 1500 ms after a tag read, once at boot after the cache is built.
18. Guards: writes dropped for 5 s after boot; empty over non-empty repaired after 50 ms from cache; a different non-empty RFID refused; names and playlists empty-over-non-empty repaired; invalid playlists rejected and repaired; one warning per boot per field.
19. Selections: two-digit canonical form, single digit accepted and repaired after 50 ms; invalid values repaired to the last good.
20. Remove slot clears all three fields, including a command entry with no RFID, then re-packs.
21. Move: swap into an occupied destination, move into an empty one, ignore same or invalid.
22. Unknown tag add: lowest slot with an empty RFID, write, wait 400 ms, verify readback; on mismatch notify and do not claim success. A slot with a name or playlist but no RFID counts as free.
23. Duplicate tag suppression: a read of the same tag that started the current mapping does not restart it.
24. Rejection: an unmatched tag when all 32 RFID fields are non-empty. Screen for 3000 ms, renewed while the tag stays, red pulse for the primary tag.

### Registries

25. 12 users, 24 devices, 128 characters per entry.
26. Sticky numbers, append to the lowest free, never rewrite or compact, gaps kept.
27. Device names normalised for comparison: trim, collapse whitespace, lowercase, unify curly and modifier apostrophes.
28. Device refresh every 30 s from the union of `source_list` over available players, trimmed, sorted, deduplicated by normalised form. Existing entries never rewritten.
29. Offline: an entry absent from the union keeps its name and stores the last-seen day. The offline map stores only offline devices.
30. Prune after 14 days absent, daily at 03:00 and at boot, suspended when no player is available. A pruned selected device clears the selection. Notify.
31. Remove user and remove device: validation (invalid, unavailable, already empty), success notification, gap kept.
32. Selected user removed: 01 if populated, else the next populated, else empty.
33. Selected device removed: empty selection.
34. Self-heal: a selected user that points at an empty entry is moved to the lowest populated entry, or cleared if none. It does **not** force 01.
35. Registration on a person-initiated tag read: resolve the player to an account, label precedence caller name first word, mapped player label, player friendly name, entity tail; refresh the label in place if the entry exists; otherwise append to the lowest free; notify registered, or list full. Devices use the source list instead.

### Selections and playback

36. Selected user and device persisted and restored exactly.
37. Device selection writers: a `device:` cartridge, a manual change (menu, web), removal, prune.
38. Transfer by source selection, 10 s wait for the source to take, on failure warn code 1 and stop; never fall back to another device.
39. Before a transfer, attempt the stored source even when the device is offline: the ghost attempt.
40. Pause other configured players playing to the same source before starting, one stream per account.
41. Play context on a normal cartridge; `resume` calls play on the current session; `random` picks another cartridge.
42. Wait 30 s for playing before recording the last player and playlist. Record only after confirmed playing.
43. Playback state polled at 2.5 s average while any player is playing, 30 s otherwise.
44. Volume: ramp 10 percent per second; stored volume pushed to a new target; external changes adopted only when the difference exceeds 0.02, no ramp is active, and 1.5 s have passed, then the volume screen for 2 s. Zero is never adopted.
45. Shuffle: on for Normal/Random demand; Random Enhanced sends no shuffle call and changes only local display and LED.
46. Repeat cycle off, all, one.
47. Target player for transport and volume: the selected user's player if available, else the last player.
48. Optimistic playback and LED after a button press, expiring after 5 s or when the real state changes.
49. Play/Stop precedence: pause a player already playing to the selected source; else start the present cartridge; else resume the last player and playlist; ignore when no tag sensor is available.
50. Auto pause 1 s after the last playback cartridge leaves, when no playback cartridge remains across both sensors, on the player that is playing to the selected device at removal time.

### Commands and tag changes

51. `resume`: play the current account; notify and do nothing when no account, or when the player is unavailable.
52. `random`: count qualifying music cartridges (RFID present, real type, non-command), pick a uniform index, map to the Nth in slot order. No candidate: notify, clear the pick, stop.
53. `user:<name|number>`: number must be populated; name matches label or account case-insensitively, first match; miss notifies and changes nothing.
54. `device:<name|number>`: same rules against the device registry.
55. Tag change rules:

| Change | Action |
|---|---|
| user cartridge added | write the user selection; move playback only through the follow rule |
| device cartridge added | write the device selection; transfer only if the selected user's player is playing |
| user or device cartridge removed | no selection change; clear last tag and random pick; pause only if no playback cartridge remains |
| normal media cartridge added | start its playlist on the current user and device |
| `random` added | pick and start as in 52 |
| `resume` added | resume the current session |
| playback cartridge removed | pause per 50 |
| unknown tag added | write it to a free slot; never start playback |
| duplicate of the current tag | nothing |

56. Pair rule with two tags: one media and one user/device command. Apply the command only; never start or pause. Guards: both present, distinct, the other tag already present for more than 3 s, one media and one command, the trigger's previous state valid. Settle 0.5 s.
57. Follow current user: on a user change while a playback cartridge is present and a player is playing, pause the old player, transfer, apply shuffle, restart the playlist on the new account. Guard: manual change or real number change, 1 s settle, same-player no-op.
58. Follow device: on a device change while the selected user's player is playing, transfer only; never start. Guard: manual or real number change, previous value valid, name differs.

### Notifications

59. The catalogue in section 7.

### Screens

60. SSD1306 128x64 at 0x3C, 250 ms refresh. Fonts 10, 8, 9, 12, 7, 20 icons, 36 logo.
61. Priority: provisioning, connecting, user menu, device menu, rejection, warning, brightness, volume, splash, link-down, status.
62. Provisioning: Wi-Fi setup, divider, SSID, device name, PASS, AP password, 192.168.4.1.
63. Connecting: "Connecting...", the saved SSID, "Please wait".
64. Menus: five rows y=3, 12, 23, 38, 49; selected 12 px, inner 8 px, outer 7 px; dot at (4,29); number x=10, name x=26; gaps skipped; ascending; populated only; offline Zz at x=26 with the name at x=36 or 39; dash for empty window rows; device menu does not open when empty.
65. Rejection: "No free slot" y=20, UID y=38, 3000 ms renewed while the tag stays.
66. Warning: border, message y=26, "No device selected" and "Device unavailable", 4000 ms, any button dismisses, same code suppressed for 30 s.
67. Brightness: title `<name>.local`, divider, "Brightness", 112x14 bar at (8,34), 108 px fill, percentage y=51; held while Repeat is held.
68. Volume: same geometry, `stored_volume`, shown during a ramp and 2 s after adoption.
69. Splash: hostname, IP, version, 4000 ms once per boot.
70. Link-down: HA logo x=32, spinner centre (96,26) radius 16, eight steps at 125 ms, text y=50.
71. Status: line 1 name or `User:`, `Device:`, `Random:`, `Resume:` forms, centred when fitting, 25 px/s marquee, `..` truncation, fallback to slot name, Resume prefix dropped when the combined text exceeds 128 px; line 2 title and artist, 20 px/s marquee, cleared when the tag leaves; line 3 user left, device right, right-aligned when fitting, start shown when not, offline Zz; divider y=41; four icons.
72. Icons: cartridge shell with six CD marks (music ring, person, speaker, die, play triangle, crossed disc), insert slide from above and remove slide up over 300 ms, static tray behind; transport play/pause/stop; shuffle on/off/smart; repeat off/all/one.
73. Matching: matched slot name, or "Unconfigured" when matched with no name, or "Insert cartridge" when no tag.

### LED

74. 15 WS2812 GRB pixels, RMT, brightness 0..100 step 1 default 100 restored; 0 paints black once and holds.
75. Families: idle white, Normal cyan, Random purple, Enhanced blue. Optimistic family after a Play tap.
76. Animation tick 50 ms; breathing 2 s at 0.85 ± 0.15 of the level; drift 6 s through three tones; per-pixel rate 0.92–1.08, random phase, random drift offset per boot.
77. Green: three pulses of 250 ms on, 250 ms off, then solid while a user/device tag is applied. Red: same, checked first. Both at full level regardless of brightness 0.

### Buttons

78. Five buttons, active low, pull-ups, 30 ms debounce. Hold 600 ms. Tap OFF window 300 ms except Play, which has none.
79. Play tap: optimistic play/pause, ignore second tap for 200 ms, no double-tap function.
80. Play hold: user menu; with no users, do nothing and suppress the play.
81. Forward tap next, hold volume up; Backward tap previous, hold volume down; ramp only with a valid target player, 0.02 per 200 ms.
82. Random tap toggles Normal and Random; Random Enhanced is unreachable from the buttons. Hold opens the device menu.
83. Repeat tap cycles off, all, one; hold enters LED configure, Forward and Back adjust brightness at 2 points per 200 ms, presses begun during the hold cannot skip or change volume, release returns to status.
84. While a menu is open, Forward and Back scroll; Random and Repeat taps still act, their holds are suppressed.

### System

85. NVS persistence of every table and setting, schema version.
86. OTA over the LAN with a password and from the web page.
87. Version on splash, web and `/api/version`.
88. Logs: WARN default, 8 KB boot buffer, ring buffer over serial and `/api/log`.
89. Optional PIN on the web UI, six digits in NVS, disabled by default. When disabled the page opens directly with no login or forced change.
90. JSON export and import of the whole configuration.
91. Web configuration of cartridges, users, devices, LED, network, Spotify, MQTT.
92. Optional MQTT state, tables, commands and discovery.
93. Factory reset from the web UI and by holding Random for 10 s at boot.

---

## 3. REST contract

All JSON, UTF-8, under `/api`. The PIN is opt-in and off by default. When it is
enabled, every route except `/api/version` and the provisioning endpoints
requires it.

| Method and path | Body | Response |
|---|---|---|
| `GET /api/version` | — | `{ version, id, app_size, free_heap, uptime }` |
| `GET /api/status` | — | reader, tags, kinds, count, poll, selections, playback, volume, LED, network, Spotify state |
| `GET /api/slots` | — | `{ slots: { "01": { rfid, name, playlist }, ... } }` |
| `PUT /api/slots` | `{ slots }` | applied fields, rejected fields with reasons |
| `POST /api/slots/remove` | `{ slot }` | `{ ok, message }` |
| `POST /api/slots/move` | `{ from, to }` | `{ ok, message }` |
| `GET/PUT /api/users` | `{ users }` | applied, rejected |
| `POST /api/users/remove` | `{ user }` | `{ ok, message }` |
| `GET/PUT /api/devices` | `{ devices }` | applied, rejected |
| `POST /api/devices/remove` | `{ device }` | `{ ok, message }` |
| `POST /api/devices/refresh` | — | refreshed registry |
| `GET/PUT /api/settings` | `{ settings }` | applied, rejected |
| `GET/PUT /api/network` | `{ network }` | applied, reconnect notice |
| `GET/PUT /api/spotify` | `{ client_id, client_secret, refresh_token }` | `{ ok, account, scopes }` |
| `POST /api/spotify/test` | — | `{ ok, error }` |
| `GET/PUT /api/mqtt` | `{ mqtt }` | applied, connection state |
| `GET /api/config/export` | — | the full configuration document |
| `POST /api/config/import` | the document | applied, rejected |
| `POST /api/ota` | firmware binary | `{ ok }` then reboot |
| `POST /api/restart` | — | `{ ok }` |
| `GET /api/log?since=` | — | ring buffer lines |
| `POST /api/command` | `{ name, args }` | play, pause, next, previous, volume, user, device |

---

## 4. MQTT contract

Off by default. Prefix `vulpdex/<id>/`, retained where noted.

| Topic | Direction | Payload | Retain |
|---|---|---|---|
| `state` | out | JSON: tags, kinds, count, poll, selections, playback, volume, LED, uptime, version | yes |
| `slots` | out | JSON table | yes |
| `users` | out | JSON table | yes |
| `devices` | out | JSON table with online flags | yes |
| `availability` | out | `online` with last will `offline` | yes |
| `cmd/play`, `cmd/pause`, `cmd/next`, `cmd/previous` | in | empty | no |
| `cmd/volume` | in | 0–100 | no |
| `cmd/user`, `cmd/device` | in | number or name | no |
| `cmd/slot` | in | `{ slot, field, value }` | no |
| `homeassistant/...` | out | discovery, optional | yes |

---

## 5. Behaviour tables

### 5.1 Timing

| Item | Value |
|---|---|
| Reader poll | 200 ms |
| Presence hold | 1500 ms |
| Reader response wait | 150 ms |
| Display refresh | 250 ms |
| Re-pack debounce | 500 ms, checked every 50 ms |
| Re-pack hold-off after a tag read | 1500 ms |
| Boot write window | 5000 ms |
| Repair delay | 50 ms |
| Device source poll | 30 s |
| Prune | daily 03:00 and boot, 14 days |
| Playback poll | 2.5 s average playing, 30 s otherwise |
| Source wait | 10 s |
| Playing wait | 30 s |
| Optimistic expiry | 5000 ms |
| Warning | 4000 ms, 30 s same-code suppression |
| Rejection | 3000 ms, renewed while present |
| Splash | 4000 ms |
| Slide animation | 300 ms |
| Volume screen after adoption | 2000 ms |
| External volume guard | 1500 ms, 0.02 threshold |
| Button hold | 600 ms |
| Button tap OFF window | 300 ms, Play none |
| LED tick | 50 ms |
| LED derived recompute | 100 ms |
| Unknown add delay and verify | 700 ms settle, 400 ms verify |
| Removal settle | 1000 ms |
| Pair settle and age | 500 ms, other tag > 3 s |

### 5.2 LED palette

| Family | Tones |
|---|---|
| Normal | `(0,1,1)`, `(0,0.745,1)`, `(0,1,0.745)` |
| Random | `(0.502,0,1)`, `(0.667,0,0.863)`, `(0.373,0,0.804)` |
| Enhanced | `(0,0,1)`, `(0,0.353,1)`, `(0.235,0,1)` |

Breathing 2 s at 0.85 ± 0.15, drift 6 s through the three tones, per-pixel rate
0.92–1.08, random phase and drift offset per boot.

### 5.3 Tag change rules

As feature 55, with the following precedence:
1. Duplicate of the current tag: nothing.
2. Unknown tag: add to a free slot, never play.
3. Command tag: apply the selection, never play or pause.
4. Playback cartridge: start or resume.
5. Removal: pause only if no playback cartridge remains.

### 5.4 Button map

| Button | Tap | Hold |
|---|---|---|
| Play/Stop | play/pause | user menu |
| Forward | next | volume up |
| Backward | previous | volume down |
| Random | Normal ↔ Random | device menu |
| Repeat | off → all → one | LED configure, Forward/Back brightness |

### 5.5 Volume reconciliation

- Stored volume 0.0–1.0, default 0.5, persisted.
- On target change, push stored volume if the player is available.
- Adopt an external value only when the difference exceeds 0.02, no ramp is
  active, and 1.5 s have passed since the last ramp step. Zero is never adopted.
  Show the volume screen for 2 s after adoption.

---

## 6. Notification catalogue

Every message below has a web toast and a log line, and the persistent variant
where noted.

| Group | Messages |
|---|---|
| Registration | user not registered, user registered (new), user registered (refreshed), user list full |
| Slot removal | invalid slot, device unavailable, slot already empty, slot removed |
| User removal | invalid user, device unavailable, user already empty, user removed |
| Device removal | invalid device, device unavailable, device already empty, device removed, device removal unavailable |
| Cartridge add | new cartridge, cartridge not added, no free slots |
| Commands | no current user, user unavailable, no music cartridge, unknown user, unknown device, unknown user tag, unknown device tag |
| Playback | device unavailable (source), start failed, playback refused, tag sensor unavailable, device transfer refused, device unavailable (follow) |
| Registry | device registry full, device pruned, device selection cleared |

---

## 7. Migration

Export format, versioned:

```json
{
  "format": "vulpdex-config",
  "version": 1,
  "captured_at": "...",
  "slots": { "01": { "rfid": "...", "name": "...", "playlist": "..." } },
  "users": { "01": { "account": "...", "label": "..." } },
  "devices": { "01": { "source": "...", "last_seen_day": 0 } },
  "settings": { "...": "..." }
}
```

The ESPHome backup at `backups/jukeslot_887360_config_2026-12-03.json` is the
seed. Its slots and devices map directly. Users store `entity_id|label`: the
label is kept, and the account becomes the player name after the Spotify
devices refresh on first boot. The import validates every field and reports
rejects without partial writes.

---

## 8. Phases

Each phase lists work, tests and a gate. Tests run on the physical device.
Evidence goes in `device/STEPLOG_.md`. OTA is the flashing method after
Phase 0's first serial install.

### Phase 0: skeleton, storage, OTA

Work: PlatformIO project, partition table from 1.6, `Identity`, `ConfigStore`,
`LogService`, minimal HTTP with `/api/version`, LittleFS, WiFi seeded from
`device/secrets.h` (copied from `secrets.example.h`, gitignored; the project has no dependency on the ESPHome tree), ArduinoOTA with password.

Tests:
1. Build under 1664 KiB, size recorded.
2. Defaults written on first boot, read back identical on the second.
3. A written value survives power loss; factory erase restores defaults.
4. `/api/version` answers over the LAN with version, id and free heap.
5. Logs on serial and in the ring buffer.
6. OTA with a bumped version succeeds and reports the new version.

Gate: all six.

### Phase 1: network and provisioning

Work: station join, portal after 5 s, reconnect backoff, NTP, hostname from
identity, network page, factory reset by holding Random at boot and from the
web.

Tests:
1. Fresh board opens the portal with the expected SSID; joining works.
2. Wrong password fails visibly and the portal returns.
3. Reboot reconnects under 10 s without the portal.
4. Static addressing survives a reboot.
5. NTP valid within 5 s of joining.
6. Random held at boot erases network settings only; the board still boots.

Gate: all six.

### Phase 2: reader, slots and registries

Work: reader per features 1–10, slot store 11–24, registries 25–35, REST slots,
readers and registry background refresh.

Tests:
1. One tag, both units, UID and kind; removal after 1500 ms.
2. Two tags, count 2, ranking by kind, kinds correct.
3. Normalisation of links, locales, URIs, `type:id`, bare ids; invalid rejected and repaired.
4. Ordering exactly as feature 15, including command entries without RFID.
5. Re-pack debounce, hold-off during reads, boot pass, idempotence.
6. Guards: boot window, RFID overwrite refusal and clear refusal, empty-over-non-empty repair, one warning per boot, canonical selections.
7. Move swap and move; remove clears command-only entries and re-packs.
8. Add unknown tag to the lowest empty RFID, verify, never overwrite a name or playlist.
9. Duplicate tag suppression.
10. Rejection only when all 32 RFIDs are used, screen 3000 ms.
11. Registries: sticky append, gaps, normalisation of punctuation and spaces, offline last-seen, prune at 03:00 and boot, suspended without players, selection cleared.
12. Removal validations and notifications, selected fallbacks, self-heal to the lowest populated.

Gate: all twelve.

### Phase 3: web configuration and notifications

Work: SPA pages, REST per section 3, PIN, export and import, notification
system per section 6, web OTA.

Tests:
1. Every table read and written from the page, survives reboot.
2. Import of the legacy backup reproduces slots, devices and labels.
3. Validation rejects bad values with the right messages and no partial write.
4. Cartridge table shows slot, name, playlist, ID, and the music/non-music groups.
5. Removal and move from the UI work and notify.
6. When the opt-in PIN is enabled it blocks access and a wrong PIN re-prompts. Disabled by default.
7. Web OTA updates and reboots into the new version.
8. Every notification in the catalogue has a trigger path and appears.

Gate: all eight.

### Phase 4: display

Work: display service, all screens per features 60–73, with the corrected
priority and no HA gating; link-down driven by the device health signal.

Tests:
1. Priority pre-emption and restore across all eleven states.
2. Line 1 forms, fallbacks, prefix drop, marquee and truncation.
3. Line 2 marquee and clear.
4. Line 3 alignment, clipping, Zz.
5. Icons, six CD marks, slide 300 ms, static tray, fully hidden when seated.
6. Menus, five-row window, fonts, gaps, dash rows, no empty device menu.
7. Splash once per boot after the first network join and NTP.
8. Link-down on WiFi loss or Spotify unreachable over 60 s.
9. Tag change visible within 500 ms (200 ms poll plus 250 ms refresh).

Gate: all nine.

### Phase 5: buttons and menus

Work: buttons per features 78–84, menus, ramps, suppression rules.

Tests:
1. Every tap and hold action.
2. Play tap under 100 ms, no double-tap.
3. Menu scrolling, dirty commit, empty device behaviour.
4. Suppression while a menu is open.
5. Repeat-held brightness with no skip or volume, including a press begun during the hold.
6. Ramps at 10 percent per second, brightness at 2 points per 200 ms, both requiring a valid target.

Gate: all six.

### Phase 6: LED

Work: LED per features 74–77.

Tests:
1. Families and per-pixel wave with rate, phase and drift.
2. Green and red patterns: three pulses of 250 ms on, 250 ms off, then solid; red first; full level at brightness 0.
3. Brightness 0 black once and hold.
4. Optimistic family after a Play tap.
5. Pixel phase visibly independent.

Gate: all five.

### Phase 7: Spotify

Work: client, token refresh, devices, transfer, play, pause, next, previous,
volume, shuffle, repeat, poll, rate limits, stored volume and adoption,
target-player fallback, last-played record.

Tests:
1. Token refresh and expiry.
2. Device list populates the registry with sticky numbers.
3. Transfer keeps queue and position; ghost attempt against an offline source waits and warns.
4. Play context, pause, next, previous, volume, shuffle, repeat.
5. Random Enhanced sends no shuffle call.
6. 429 honoured.
7. Stored volume pushed on target change; external adoption guards.
8. Revoked token errors visibly with no retry loop.
9. Memory above 40 KB free during playback with the web page open.

Gate: all nine.

### Phase 8: device behaviour

Work: tag handler rules 55–58, commands 51–54, registration hook, notification
wiring, auto-pause, optimistic state.

Tests:
1. User then playlist, and playlist then user: identical selections and playback outcome.
2. Device cartridge: selection changes; transfer only while playing.
3. Removing the playlist with the user tag present pauses after the 1 s settle.
4. Removing the user tag with the playlist present only clears last tag and pick.
5. `random` varies, never picks commands or empty playlists; no candidate notifies.
6. `resume` and its notifications.
7. Removals and self-heal: selected user removed to 01 or next populated; self-heal to lowest populated; device removed clears.
8. Duplicate suppression; unknown tag adds and never plays.
9. Pair rule: one media plus one command applies only the selection, with the 3 s guard.
10. Follow current user and follow device under their guards.
11. A tag read never writes an existing slot field; the only write is a genuine add.
12. Rejection and warning screens wired to the real failure paths with the 30 s gate.

Gate: all twelve.

### Phase 9: MQTT

Work: contract in section 4, discovery optional.

Tests:
1. Off by default.
2. State accurate within 1 s.
3. Tables on change and retained.
4. Last will.
5. Commands act.
6. Broker loss does not affect local behaviour.

Gate: all six.

### Phase 10: hardening

Work: watchdogs, recovery, soak, factory reset, docs.

Tests:
1. 24-hour soak, heap above 30 KB, no missed events.
2. Reader stall recovery without reboot.
3. WiFi drop and return resyncs without duplicate commands.
4. Power loss during a write leaves the previous value.
5. Interrupted OTA leaves the running firmware intact.
6. Full regression of phases 0–9 recorded.

Gate: all six. Release gate.

---

## 9. Traceability

| Features | Phase |
|---|---|
| 1–10 | 2 |
| 11–24 | 2 |
| 25–35 | 2 |
| 36–58 | 7 and 8 |
| 59 | 3 and 8 |
| 60–73 | 4 |
| 74–77 | 6 |
| 78–84 | 5 |
| 85–93 | 0, 1, 3, 9 |

---

## 10. Open decisions

1. Spotify setup: pasted refresh token, assumed here, or on-device OAuth.
2. MQTT discovery: default no.
3. Web PIN: optional six digits in NVS, disabled by default at the owner's request. The page opens directly. When enabled, the default `000000` forces a change on first login.

No other open questions. The reference code settles everything else.

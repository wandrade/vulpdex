# Device architecture

Vulpdex runs on an ESP32-C3 with 4 MB flash and a single core. The firmware is
an Arduino-ESP32 2.x application built with PlatformIO. FreeRTOS supplies the
task split, but the device has one core, so the split is about ownership and
preemption rather than parallelism. Services communicate through shared state
guarded by one recursive lock, through revision counters, and through a small
number of queues and callbacks.

The firmware is the whole product. It owns configuration, the cartridge and
registry tables, Spotify authentication and playback, the OLED, the LED strip,
the buttons and the web interface. MQTT and Home Assistant are optional.

## Services and tasks

| Task | Priority | Stack | Owns |
|---|---:|---:|---|
| `reader` | 3 | 6144 B | PN532 SPI, poll state machine, tag debounce and publish, sighting callback |
| `web` | 2 | 9216 B | `HardenedWebServer.handleClient`, idle-client reaper, every REST handler, web OTA |
| Arduino `loopTask` | 2 | Arduino default | display render, buttons, slot timer, registries, selections, playback state machines, supervisors, OTA validation, counter flush |
| `spotify` | 1 | 8192 B | queued Spotify operations, TLS and HTTP, token refresh, PKCE exchange |
| `mqtt` | 1 | 8192 B | broker socket, subscriptions, retained publishes, Home Assistant discovery |
| `led` | 0 | 4608 B | WS2812 animation and `strip.show()` |

Arduino creates `loopTask` at priority 1 and `setup()` raises it to 2 before
the workers start. The LED task uses priority 0 and shares the scheduler with
the idle task, so its 50 ms tick can stretch under full reader and web load.

The main loop and the reader task subscribe to the ESP task watchdog and reset
it every iteration. The timeout is 20 s. A timeout prints the offending task
and backtrace through the panic handler before resetting.

`supervisorLoop()` runs in the main loop. It reinitialises the PN532 after 10 s
without published polls, recreates the reader task if its loop counter
freezes, and recreates the Spotify worker if a job exceeds 45 s. Recoveries are
rate-limited to one per 60 s. Three failed recovery cycles request safe mode
instead of looping.

### Locking

One recursive FreeRTOS mutex with priority inheritance guards shared in-RAM
state. The lock is taken only for a snapshot or a state update. It is never
held across a PN532 SPI transaction, an I2C draw, an HTTP send or a network
request. NVS writes are the longest sections and complete outside the network
paths.

| Locked state | Examples |
|---|---|
| Reader publish | tag1, tag2, kinds, count, revision, presence |
| Cartridge table | slot RAM and NVS writes, `at()` snapshots |
| Registries and selections | users, devices, aliases, selected user and device, per-user token keys |
| Settings | `DeviceConfig` snapshots and setters |
| Playback | target, job and player state used by tags, buttons and HTTP |
| Display inputs | warning request, random-pick label |
| Log and counters | ring buffers, retention caches, counters |
| LED | animation state, acknowledgement, rejection, brightness |

The status API exposes maximum lock wait and hold time, contention count and
the slowest hold location.

### Boot modes

A normal boot brings up every service. Safe mode starts Wi-Fi, the web server,
the stores and the log only. Reader hardware init, the reader task, the LED
task, Spotify, MQTT, buttons and the service loops are skipped. Safe mode is
triggered by three abnormal resets inside a five-boot window, or by a
supervisor that exhausts its recovery attempts.

## Memory model

The ESP32-C3 has 400 KB SRAM, about 320 KB usable. The runtime budget is:

| Consumer | Approximate |
|---|---|
| Wi-Fi stack | 50 to 60 KB |
| mbedTLS session | 35 to 45 KB |
| Web server and SPA buffers | 15 to 25 KB |
| JSON documents | 2 to 6 KB |
| Display buffer | 1 KB |
| Reader and LED buffers | 1 to 2 KB |
| Application and task stacks | 100 KB |

The firmware keeps one Spotify operation in flight, reserves response strings
at their measured size, and streams large documents instead of building them.
JSON parsing uses nothrow allocation for every node and a linked member/item
list, so an exhausted heap becomes a parse error rather than an abort.
`MemoryGuard` samples the heap once a second. It enters a low state below
24,576 bytes free or 16,384 bytes in the largest block, and recovers above
32,768 and 24,576. The low state shrinks the log live buffer from 2048 to 768
bytes, suppresses debug and info lines at the source, and runs up to four
registered cache eviction hooks, including the Spotify client's TLS and DNS
cache release.

The log service retains the last 10 warnings and 10 errors at all times. It
keeps a 2048-byte live ring for polling clients, reduced to 768 bytes under
pressure. Repeated identical lines are rate-limited.

A boot breadcrumb records the last risky MQTT or Spotify operation. Each mark
stores the sequence, operation name, task, free heap and largest block in
RTC-retained memory, and copies the same record to NVS at most every 30
seconds (every 10 seconds while the heap is below the danger line). The next
boot logs a running marker at error level after an abnormal reset, clears the
record and exposes it in `/api/status` under `breadcrumb`.

The flash image must fit the 1664 KiB application slot. The build uses `-Os`,
`-fno-exceptions` and `-Wl,--relax`.

## Data model and persistence

All persistent data is stored in NVS. Each namespace has a single owner.

| Namespace | Owner | Contents |
|---|---|---|
| `vulpdex` | `ConfigStore` | settings schema, play mode, brightness, LED count and palettes, volume, shuffle, repeat, PIN gate and PIN |
| `net` | `ConfigStore` | SSID, password, static addressing |
| `mqtt` | `ConfigStore` | broker, port, credentials, client id, discovery |
| `slots` | `SlotStore` | 32 cartridge records |
| `users` | `Registries` | 12 user records |
| `devices` | `Registries` | 24 device records |
| `utok` | `Registries` | per-user Spotify refresh tokens |
| `sel` | `SelectionStore` | selected user and device numbers |
| `counters` | `CounterStore` | 12 named persistent counters |
| `spotify` | `SpotifyClient` | app credentials, refresh token, PKCE state |
| `last` | `PlaybackController` | last-played resume record |
| `log` | `LogService` | persisted log type mask |
| `boot` | `BootGuard` | reset reason, boot count, crash window |

**Cartridges.** `SlotRecord` holds `rfid`, `name` and `playlist`, capped at 64,
64 and 255 characters. The table has 32 fixed slots with gaps preserved. The
re-pack pass packs music and empty slots from the low end and command slots
from the high end in the order User, Device, Random, Resume. It runs 500 ms
after a change, checks every 50 ms and stays off during the 1500 ms tag-read
hold. A 5 s boot window suppresses writes.

**Playlist values.** `normalizePlaylist()` accepts `open.spotify.com` links
with an optional `/intl-xx/` segment, `spotify:type:id`, `type:id` and bare
ids. It stores the canonical `spotify:type:id`. Four reserved values map to tag
kinds: `resume`, `random`, `user:<value>` and `device:<value>`.

**Users.** `UserRecord` holds `account` and `label`, each 64 characters. The
label is the display name. A user refresh token is stored separately in `utok`
under the user slot.

**Devices.** `DeviceRecord` holds `source` and `alias`, each 128 characters,
plus `last_seen_day`. The effective display name is the alias when set,
otherwise the source. Spotify matching, transfer and pruning stay keyed by
source. The player list refreshes every 30 s. Offline devices are retained for
14 days, then pruned. Empty slots are never rendered.

**Selections.** The selected user and device are two-digit slot numbers in
`sel`. Every write records its writer in the log. A self-heal pass repoints a
selection that does not resolve to a valid slot.

**Records.** Cartridge, user and device records are written as one packed blob
per record with a magic and version header. A failed write leaves the previous
complete record in place, and the service continues in RAM with that record. A
record that fails validation is logged with a bounded hex backup and replaced
with defaults.

**Multi-slot writes.** Re-pack, move, import and table replacement stage every
new record under temporary keys, write one commit record, then apply the
primary keys. Boot finishes a committed journal before loading a table. A
power cut therefore leaves either the complete previous table or the complete
new table.

**Counters.** Twelve named counters are incremented in RAM and flushed to NVS
on a timer. The counter flush runs outside the state lock.

**Configuration export.** `GET /api/config/export` builds a `vulpdex-config`
JSON document containing settings, selections, slots, users and devices. The
import endpoint validates the whole document before writing anything and
returns per-field rejects for invalid rows.

## HTTP contract

The web server is a synchronous Arduino `WebServer` subclass on port 80. It
serves one client at a time, checks every write, aborts a short or stalled
write, and reaps a client that stays idle for 4 s. The SPA is embedded in the
application image and served gzip-compressed when the request accepts gzip.

All API responses are JSON. Errors use `{"ok":false,"error":"..."}`. When the
web PIN gate is enabled, every `/api` route except `/api/version`,
`/api/pin/status`, `/api/pin/verify`, `/api/pin` and the provisioning routes
requires `X-Vulpdex-Pin: <six digits>`. The `X-Jukeslot-Pin` header and a
`?pin=` query parameter are accepted. The gate is off by default.

| Method and path | Request | Response |
|---|---|---|
| `GET /` | | SPA |
| `GET /network` | | provisioning page |
| `GET /api/version` | | identity, version, network, OTA, health, memory, watchdog |
| `GET /api/status` | `?fast=1` trims the payload | full device state |
| `GET /api/slots` | | `{"slots":{"01":{"rfid","name","playlist"},...}}` |
| `PUT /api/slots` | `{"slots":{"01":{field:value}}}` | applied and rejected field lists |
| `POST /api/slots/remove` | `{"slot":n}` | result |
| `POST /api/slots/move` | `{"from":n,"to":n}` | result |
| `GET /api/users` | | `{"users":{"01":{"account","label"},...}}` |
| `PUT /api/users` | `{"users":{"01":{field:value}}}` | applied and rejected field lists |
| `POST /api/users/remove` | `{"user":n}` | result |
| `GET /api/devices` | | `{"devices":{"01":{"source","alias","name","last_seen_day","online"},...}}` |
| `PUT /api/devices` | `{"devices":{"01":{field:value}}}` | applied and rejected field lists |
| `POST /api/devices/remove` | `{"device":n}` | result |
| `POST /api/devices/refresh` | | added and unmapped sources |
| `GET /api/settings` | | settings plus selections |
| `PUT /api/settings` | settings object, optional `settings` wrapper | applied fields |
| `GET /api/network` | | stored config, link state and setup AP state |
| `PUT /api/network` | `ssid`, `password`, `static`, `ip`, `mask`, `gw`, `dns1`, `dns2` | result and join outcome |
| `GET /api/network/scan` | | SSID, RSSI, channel, security |
| `POST /api/network/portal` | | open the setup AP |
| `POST /api/network/portal/close` | | close the setup AP |
| `POST /api/network/factory-reset` | | clear `net` only |
| `GET /api/mqtt` | | broker config and bridge state |
| `PUT /api/mqtt` | `enabled`, `host`, `port`, `user`, `password`, `client_id`, `discovery` | result |
| `GET /api/spotify` | | credential flags, users, onboarding flags |
| `PUT /api/spotify` | `client_id`, `client_secret`, `refresh_token` | result |
| `POST /api/spotify/test` | | account and scopes |
| `GET /api/spotify/login` | | authorize URL |
| `GET /api/spotify/callback` | `code`, `state` | redirect to the SPA |
| `GET /api/log` | `?since=cursor` | cached or live lines and next cursor |
| `POST /api/log/mask` | `{"mask":n}` | persisted mask |
| `GET /api/config/export` | | `vulpdex-config` JSON attachment |
| `POST /api/config/import` | configuration document | applied and rejected entries |
| `GET /api/pin/status` | | gate state |
| `POST /api/pin/verify` | six-digit PIN | verified flag |
| `PUT /api/pin` | new six-digit PIN | result |
| `POST /api/ota` | raw firmware body | result, then reboot |
| `POST /api/restart` | | result, then reboot |
| `POST /api/factory-reset` | | result, then reboot |

Settings fields are `user`, `device`, `play_mode` (0 Normal, 1 Random,
2 Random Enhanced), `led_brightness` (0 to 100, default 20), `led_count` (1 to 64),
`led_palette` (eight `#RRGGBB` mains keyed `idle_a` to `enhanced_b`),
`stored_volume` (0.0 to 1.0), `shuffle`, `repeat` (0 off, 1 all, 2 one) and
`web_pin_enabled`.

`/api/version` and `/api/status` include the boot guard state, heap floor,
watchdog maxima, supervisor counters, task priorities and stack headroom,
reader protocol counters, OTA slots and the OTA validation gate.

The `/api/debug/*` routes expose reader, slot, registry, NVS, display, button,
LED, log, memory, network and watchdog fault hooks. They are development and
recovery tools.

## MQTT contract

MQTT is disabled by default. The bridge runs in its own task and builds the
topic prefix from the device suffix.

| Topic | Direction | Retained | Payload |
|---|---|---|---|
| `vulpdex/<suffix>/state` | publish | yes | identity, uptime, tags, selections, playback, volume, LED, settings |
| `vulpdex/<suffix>/slots` | publish | yes | cartridge table |
| `vulpdex/<suffix>/users` | publish | yes | user table |
| `vulpdex/<suffix>/devices` | publish | yes | device table |
| `vulpdex/<suffix>/availability` | publish | yes | `online` or `offline` |
| `vulpdex/<suffix>/cmd/play` | subscribe | no | empty |
| `vulpdex/<suffix>/cmd/pause` | subscribe | no | empty |
| `vulpdex/<suffix>/cmd/next` | subscribe | no | empty |
| `vulpdex/<suffix>/cmd/previous` | subscribe | no | empty |
| `vulpdex/<suffix>/cmd/volume` | subscribe | no | `0` to `100` |
| `vulpdex/<suffix>/cmd/user` | subscribe | no | slot number or name |
| `vulpdex/<suffix>/cmd/device` | subscribe | no | slot number or name |
| `vulpdex/<suffix>/cmd/slot` | subscribe | no | `{"slot":n,"field":"...","value":"..."}` |

The last will publishes `offline` to `availability`. The bridge snapshots
service revision counters and publishes only the topics that changed, with a
dirty flag retained on failure. It never polls the REST API.

The PubSubClient buffer is 4,096 bytes. A table larger than the buffer is
published as a retained manifest `{"chunked":true,"parts":n,"bytes":n}` on the
base topic and numbered retained parts under `<topic>/1`, `<topic>/2` and so
on. The bridge reuses one state payload buffer and skips large publishes while
a Spotify request is in flight or while free/largest heap is below
28,672/20,480 bytes. Deferred topics stay dirty and retry.

Home Assistant discovery is optional and uses the node `vulpdex_<suffix>`. It
creates Play, Pause, Next and Previous buttons, a volume number bound to
`state.playback.stored_volume`, a tag-count sensor bound to `state.count` and a
playing sensor bound to `state.playback.playing`. MQTT runs over plain TCP.

## Reader timing

The PN532 is on SPI at 1 MHz, mode 0, chip select GPIO10. Initialisation probes
`GetFirmwareVersion` up to three times, then sends `SAMConfiguration` up to
three times. A failed probe retries every 5 s.

`InListPassiveTarget` is sent as the two-byte form with the target count and
`BrTy=106k`. `MxRtyPassiveActivation` is omitted.

| Parameter | Value |
|---|---|
| Fast poll target count | 1 |
| Full scan target count | 2 |
| Full scan interval | 800 ms |
| Full scan after any detection | next poll |
| Status read spacing | 5 ms |
| ACK wait | 10 ms |
| Response window | 600 ms |
| Tag presence hold | 1500 ms |
| Next poll after success | immediate |
| Next poll after failure | 10 ms |
| Reader reinitialise after recovery | 1000 ms, then retry every 5 s |
| Consecutive failures before recovery | 5 |

The poll state machine is non-blocking and runs in the reader task. A full
scan refreshes a possible second tag inside the 1500 ms hold. A detection asks
for a full scan on the next poll. The reader publishes `tag1`, `tag2`, `kind1`,
`kind2`, `count`, `poll_ms` and a revision counter.

An ACK followed by no response is an empty antenna, not a transport failure.
It is counted in `response_timeouts` and publishes zero targets. Only a
missing or invalid ACK, or a frame parse error, increments `failures`. Five
consecutive failures run an in-place recovery: wake the module, re-run
`SAMConfiguration` and resume polling.

Tag kinds are derived from the matching slot's playlist: `empty`, `other`,
`media`, `resume`, `random`, `user` or `device`. The tag service turns a tag
addition into a user selection, a device selection, a media start or a command.
A user or device tag selects that slot. A media tag starts its playlist. A
removal pauses playback when no playback cartridge remains. Command and media
pairs settle for 500 ms before the pair is evaluated.

## Playback and Spotify

The Spotify client serialises every operation through a queue in its worker
task. Operations are device fetch, player fetch, test, transfer, play context,
resume, pause, next, previous, volume, shuffle, repeat and authorize. A job has
a bounded run time, and the supervisor recreates the worker if it overruns.

Playback polls the player every 2.5 s while playing on the selected target,
every 5 s while an external device is playing, and every 30 s while idle.
The device list refreshes every 30 s. Cartridge inserts start on the selected
device. Transport and setting commands (play, pause, next, previous, volume,
shuffle and repeat) instead follow the active playback device when the player
state is valid, even when playback was started outside the device. They fall
back to the selected device only when no player state exists. If neither is
available, a command is refused with `device.unavailable`. The user's player is
used only when no device is selected.

Stored volume is Vulpdex's value while the user controls it. A player poll
stores the active device's reported volume, including zero, and a target change
does so only while the target is the active player. User volume changes set the
command device and persist the value. Tag start, play, resume and transfer do
not change the volume unless the user changed it.

The Spotify API uses pinned roots in `src/spotify_ca.h`, a single request in
flight and backoff that honours `Retry-After`. The access token refreshes 60 s
before its reported expiry, or on a 401. The refresh token, client id and
secret live in NVS. A failed refresh sets a visible device state and the
warning screen.

## Display model

The display is an SSD1306 128x64 panel on I2C at 400 kHz, address 0x3C, using
U8g2 with a full framebuffer. It refreshes every 250 ms and accepts on-demand
refresh requests coalesced to one frame per 35 ms.

Screens are resolved by fixed priority. The first active state wins:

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

Status is the base screen. It shows a three-line summary of playback and
selection with marquees for long values. When playback is active on a device
other than the selected target, line two splits at x=64: the song fills the
left half in its normal font, and the right half holds a filled play triangle
followed by the actual device name in the same kFont10 as the selected-device
label, right-aligned when the block fits and clipped at x=127 otherwise. Line three keeps the
normal user label and selected device. Otherwise the song uses the full width
and the normal user/device line is shown. The user and device menus share the
navigation model: up to five populated entries are shown, the selected entry is
fixed in the center row, empty registry slots are skipped entirely, and
scrolling stops at the first and last entry. The splash shows the hostname, URL
and firmware version for 4 s after the first join and NTP sync. A rejection
screen names the refused tag. A warning screen carries a notification code.
Link down and provisioning are driven by the network service.

## LED model

The strip is a WS2812 chain in GRB order on GPIO21, driven through Adafruit
NeoPixel on RMT. The pixel count is configurable from 1 to 64 and defaults to
26. It is persisted in `vulpdex` and exposed as `led_count` in the settings
API. A count change is applied from the LED task under the state lock with
`updateLength()` and `begin()`, without a reboot.

The LED task ticks every 50 ms and selects one of four animations, or off, from
playback state and play mode:

| Animation | Source |
|---|---|
| Off | strip disabled or brightness 0 |
| Idle (fire) | not playing |
| Normal | playing, Normal mode |
| Random | playing, Random mode |
| Enhanced | playing, Random Enhanced mode |

Each animation stores two main colours. Two derived tones per main (one lighter
and one darker) produce a six-colour palette: A, A light, B light, B, B dark
and A dark. The light tone scales the colour up in value rather than mixing
toward white, so saturated colours keep their exact hue. The ring wraps from
A dark back to A on the same hue, so the drift stays smooth. Playing animations
breathe over a 2 s base period and drift around the six-tone ring over a 6 s
base period, with per-pixel rate, phase and drift offsets. Idle is a fire: each
pixel carries a random heat value, smoothed at a per-pixel rate over a slow
ember wave. The fire colour is a mix of the two idle mains, and heat changes
only its intensity, never a band or a white mix.

The defaults are red-orange and amber/yellow for idle, cyan and azure for
Normal, violet and orchid for Random, and blue and electric blue for Enhanced.
Brightness scales the whole frame from 0 to 100 percent. At brightness 0 the
strip is painted black once and held.

Tag acknowledgement runs three green on/off pulses at 250 ms per half cycle
and then holds solid. Rejection runs the same pulse pattern in red at full
level. Both are uniform fixed colours and are checked before any animation.
Playback changes follow a short optimistic window so the strip responds before
Spotify confirms, then fall back to the real state. The `/api/debug/led`
response includes the count, the two mains and six derived tones per animation,
and the last written pixel buffer.

## Button model

Five buttons use `INPUT_PULLUP` and a 30 ms debounce. A press is sampled into a
stable state. A tap fires once on release before 600 ms. A hold fires once at
600 ms, and the release after a hold is ignored.

| Button | Tap | Hold |
|---|---|---|
| Play/Stop | play or pause | toggle LEDs (On/Off screen) |
| Backward | previous track, menu scroll while pressed | volume down |
| Forward | next track, menu scroll while pressed | volume up |
| Random | cycle play mode Normal and Random | open user menu |
| Repeat | cycle repeat off, all, one | open device menu |

A Play tap toggles playback and is suppressed while a menu is open. A Play hold
toggles the strip at runtime without touching the stored brightness or palette
and shows a short On/Off confirmation screen; the enabled state is runtime-only
and returns to enabled on power cycle. Random
and Repeat holds open the user and device menus respectively; releasing the same
button commits that menu, and opening the other menu replaces the current one.
Backward and Forward scroll an open menu on press and do not change track while
it is open; with no menu they change track. Their holds ramp volume in 2 percent
steps every 200 ms. Holding Random and Repeat together shows the splash while
both are held and hides it when either is released; a menu opened by the first
hold is closed without commit.

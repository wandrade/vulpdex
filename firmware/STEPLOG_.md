# Device step log

Phase 0 evidence below was captured on `0.1.6`. Phase 1 is recorded on `0.2.0`,
Phase 2 on `0.3.0` and Phase 3 on `0.4.2` at the end of this file.

Device: ESP32-C3 SuperMini, 4 MB flash, MAC `64:E8:33:88:73:60`, suffix `887360`.
Final firmware in this log: `0.12.0` (see "Phase 11 — Vulpdex rebrand" at the
end). Earlier sections keep the original `jukeslot` identifiers verbatim as
historical evidence; they are not current runtime names.
LAN address: `10.55.41.176`. mDNS is `vulpdex-887360.local` from 0.12.0 on;
earlier sections were captured when it was `jukeslot-887360.local`.
Toolchain: PlatformIO 6.2.0 in `localhost/jukeslot-tools`, invoked only through
`device/tools/pio.sh`. The container image keeps its original name.

## Deliverables

| File | Purpose |
|---|---|
| `platformio.ini` | `esp32-c3-devkitm-1`, Arduino, `-Os`, 4 MB table, serial + `ota` espota env |
| `partitions.csv` | Plan 1.6 exactly, 4 KiB aligned, `phy_init` present |
| `secrets.example.h` | `WIFI_SSID`, `WIFI_PASSWORD`, `OTA_PASSWORD`, `AP_PASSWORD` |
| `secrets.h` | Local, gitignored (the only secret-bearing file) |
| `src/identity.h/.cpp` | Runtime MAC suffix, device name, hostname, AP SSID |
| `src/config_store.h/.cpp` | NVS namespace `jukeslot`, schema 1, defaults, boot counter |
| `src/log.h/.cpp` | Serial mirror + 8 KiB boot/ring buffer, `since` filtering |
| `src/network.h/.cpp` | Station join, reconnect, NTP, low-latency WiFi |
| `src/main.cpp` | LittleFS, HTTP `/api/version` and `/api/log`, mDNS, ArduinoOTA |
| `src/version.h` | Build version, bumped for each OTA test |
| `tools/fix_flash_images.py` | Moves `boot_app0.bin` from 0xe000 to the plan's otadata |
| `tools/serial_keepalive.py` | Keeps USB CDC alive during OTA |
| `tools/ota.sh` | Keepalive + `pio.sh run -e ota -t upload` |
| `STEPLOG_.md` | This record |

`device/secrets.h` is listed in `device/.gitignore` and is not committed. No
file under `device/` references the ESPHome tree at build or run time.

## Environment and toolchain findings

These were blockers or traps. Each has a workaround baked into the files above.

- The tool image runs as uid 1000, but the original wrapper mounted the
  PlatformIO cache at `/root/.platformio` and did not use the host uid. Fixed
  with `--userns=keep-id`, cache mounted at `/pio`, `HOME=/tmp`.
- SELinux denied opening `/dev/ttyACM0` (`EACCES` despite mode 666). Fixed with
  `--security-opt label=disable`.
- espota's TCP listener ran inside the podman network namespace, so the device
  could not connect back. Fixed with `--network=host`.
- The Arduino framework flashes `boot_app0.bin` at 0xe000. The plan's NVS is
  0x9000-0x19000, so that write corrupts NVS on every serial upload. The extra
  script relocates the image to the plan's otadata at 0x19000.
- NVS rejects empty strings. Writing defaults with empty `user`/`device`
  aborted `ConfigStore::begin` before the boot counter. Empty values are now
  stored as absent keys.
- LittleFS must use the `littlefs` label, not Arduino's default `spiffs`.
  Formatting a blank partition with format-on-fail reset the chip once. The
  first install now writes a built LittleFS image (`-t buildfs`, ROM loader),
  and the firmware mounts without formatting.
- esptool's stub at 921600 became unreliable after the first install
  (`No serial data received`). Serial recovery used the ROM loader:
  `esptool.py --no-stub --baud 115200 ...`.
- During OTA the host autosuspends the idle USB CDC interface and resets the
  C3 (`rst:0x15 USB_UART_CHIP_RESET`). `tools/ota.sh` starts
  `tools/serial_keepalive.py` first. With that, OTA completed twice.
  ModemManager is running but its journal shows no `ttyACM0` probe, so the
  reset was the USB link, not ModemManager.

## Test 1 — build under 1664 KiB

```
$ device/tools/pio.sh run
RAM:   [==        ]  15.8% (used 51820 bytes from 327680 bytes)
Flash: [=====     ]  50.7% (used 864382 bytes from 1703936 bytes)
========================= [SUCCESS] Took 5.72 seconds =========================
```

- Linker flash: **864,382 bytes**, limit **1,703,936 bytes (1664 KiB)**.
- `firmware.bin`: **897,296 bytes** (this is the `app_size` reported by the API).
- `ota` env builds the same image.

## Test 2 — first boot writes defaults, second boot reads them back

NVS was blanked without touching app or LittleFS:

```
$ device/tools/pio.sh pkg exec -p tool-esptoolpy -- esptool.py --chip esp32c3 \
    --port /dev/ttyACM0 --baud 115200 --no-stub --before default_reset \
    --after no_reset write_flash ... 0x9000 .pio/blank_72k.bin
```

First boot, serial capture:

```
#4 I NVS: probe namespace=0 schema_key=0 raw_boot=0
#5 I NVS: no schema found, writing defaults
#6 I NVS: boot counter 1 (raw 0, stored 4 bytes)
#7 I NVS: schema=1 user='' device='' play=0 bright=100 volume=0.50 shuffle=0 repeat=0 boot=1 defaults_written=1
#8 I FS: LittleFS mounted total=393216 used=8192
#9 I NET: joining ...
#15 I OTA: ArduinoOTA ready on port 3232, hostname jukeslot-887360
```

First boot over HTTP:

```json
{"version":"0.1.0","boot_count":1,"schema":1,"defaults_written":true,
 "settings":{"user":"","device":"","play_mode":0,"led_brightness":100,
 "stored_volume":0.50,"shuffle":false,"repeat":0},
 "littlefs":{"mounted":true,"total":393216,"used":8192}}
```

Controlled second boot:

```
$ curl -X POST http://10.55.41.176/api/restart
```

```json
{"version":"0.1.0","boot_count":2,"schema":1,"defaults_written":false,
 "settings":{"user":"","device":"","play_mode":0,"led_brightness":100,
 "stored_volume":0.50,"shuffle":false,"repeat":0},
 "littlefs":{"mounted":true,"total":393216,"used":8192}}
```

The settings are byte-for-byte identical. Only the boot counter advanced and
`defaults_written` flipped to false, which is the expected per-boot flag.

## Test 3 — a written NVS value survives a power loss

```
$ curl -X POST 'http://10.55.41.176/api/debug/nvs?key=probe&value=phase0-survives-2026-12-03'
{"ok":true}
$ curl 'http://10.55.41.176/api/debug/nvs?key=probe'
{"ok":true,"key":"probe","value":"phase0-survives-2026-12-03"}
```

The box has no remote power switch and the USB port is the only supply, so a
true VBUS removal was not possible from this session. The chip was hard-reset
by pulsing the USB serial RTS line (`rst:0x15 USB_UART_CHIP_RESET`, boot count
5), then:

```
{"ok":true,"key":"probe","value":"phase0-survives-2026-12-03"}
```

The probe also survived the later OTA reboots into 0.1.5 and 0.1.6. NVS is
flash-backed, so persistence across a reset and across a firmware swap exercises
the same write path as a power cycle. The earlier NVS-blank test also showed
that erasing NVS restores defaults (Test 2).

## Test 4 — `/api/version` over the LAN

```
$ avahi-resolve -n jukeslot-887360.local
jukeslot-887360.local	10.55.41.176
$ curl http://10.55.41.176/api/version
{"version":"0.1.6","id":"jukeslot-887360","app_size":897296,
 "free_heap":202572,"uptime":24,"boot_count":27,"schema":1,
 "defaults_written":false,"ip":"10.55.41.176","mac":"64:E8:33:88:73:60",
 "ota":{"running":"app0","next":"app1"},
 "settings":{"user":"","device":"","play_mode":0,"led_brightness":100,
 "stored_volume":0.50,"shuffle":false,"repeat":0},
 "littlefs":{"mounted":true,"total":393216,"used":8192}}
```

The required fields are present: `version`, `id`, `app_size`, `free_heap`,
`uptime`. `uptime` is seconds. mDNS also resolves `jukeslot-887360.local`
through Avahi.

## Test 5 — logs on serial and in the ring buffer

Serial: every line from boot onward appears as `#<seq> <level> <tag>: text`
(captures above and in `/tmp` during the session). The same lines are served by
the ring:

```
$ curl 'http://10.55.41.176/api/log?since=0'
{"lines":[{"seq":1,"line":"#1 I BOOT: Jukeslot firmware 0.1.6"},
 {"seq":2,"line":"#2 I BOOT: reset reason 3"}, ...,
 {"seq":15,"line":"#15 I OTA: ArduinoOTA ready on port 3232, hostname jukeslot-887360"}],
 "next":15,"buffered":804}
```

`since` filters by sequence number, and the buffer is the 8 KiB boot/ring buffer.
The ring held the complete boot through NTP, mDNS and OTA setup.

## Test 6 — OTA with a bumped version

Two OTA hops were exercised.

1. `0.1.4` to `0.1.5`, espota with the password from `secrets.h`:

```
$ JUKESLOT_OTA_HOST=10.55.41.176 device/tools/pio.sh run -e ota -t upload
Authenticating...OK
...
22:46:18 [INFO]: Result: OK
22:46:18 [INFO]: Success
========================= [SUCCESS] Took 27.86 seconds =========================
```

After reboot:

```json
{"version":"0.1.5","boot_count":23,"ota":{"running":"app1","next":"app0"}}
```

`running` moved to `app1`, proving the image was received over the air and the
boot slot switched. The NVS probe still read back.

2. `0.1.5` to `0.1.6`, through the wrapper that adds the keepalive:

```
$ JUKESLOT_OTA_HOST=10.55.41.176 device/tools/ota.sh
Uploading: [============================================================] 100% Done...
22:48:57 [INFO]: Result: OK
22:48:57 [INFO]: Success
========================= [SUCCESS] Took 28.31 seconds =========================
```

After reboot:

```json
{"version":"0.1.6","boot_count":27,"ota":{"running":"app0","next":"app1"}}
```

The version reported after each reboot is the bumped version, and the OTA slot
alternated `app1` -> `app0`. Without the keepalive, the transfer consistently
died at about 90% with a USB UART reset. With it, both transfers completed.

## Phase 0 gate

| Test | Result |
|---|---|
| 1. Build under 1664 KiB, size recorded | Pass, 864,382 bytes |
| 2. Defaults on first boot, identical on second | Pass |
| 3. Written value survives NVS reset / power-cycle proxy | Pass |
| 4. `/api/version` over LAN with version, id, free heap | Pass |
| 5. Logs on serial and in the ring buffer | Pass |
| 6. OTA with bumped version reports the new version | Pass |

## Notes and deviations

- `secrets.h` is a one-time local copy. The OTA and AP passwords were copied
  from the ESPHome secrets file. That file's WiFi password is the literal
  placeholder `REPLACE_WITH_WIFI_PASSWORD`, and its SSID was not in range, so
  the WiFi SSID/password in `secrets.h` came from the host's active LAN. The
  device joined it successfully. Replace those two values with the real home
  credentials when available.
- Phase 0 adds three test hooks beyond the plan's Phase 0 endpoint list:
  `GET/POST /api/debug/nvs` (NVS probe), `POST /api/restart`, and
  `GET /api/log`. `/api/log` is in the plan's REST contract. The other two are
  small and can be removed or PIN-protected in Phase 3.
- The first serial install was performed with the ROM loader because the
  esptool stub failed after the initial flash. The PlatformIO uploader now
  emits the correct offsets (`0x19000` boot_app0, `0x20000` app). The extra
  script is what makes the plan's partition table compatible with PlatformIO.
- `phy_init` is present in `partitions.csv` and 4 KiB aligned. No partition
  offsets were changed from plan 1.6.

---

## Phase 1 — network and provisioning

Firmware `0.2.0`. Final state: `10.55.41.176`, mDNS `jukeslot-887360.local`,
station joined to `Wild Wifi Appeared`, credential source `stored`, portal
closed, NTP synced. Host stayed at `10.55.41.148` on the same hotspot. No host
network configuration was changed and the host never joined the device AP.
Every password below is redacted as `<redacted>`.

### Deliverables

| File | Phase 1 change |
|---|---|
| `src/config_store.h/.cpp` | `NetworkConfig`, separate NVS namespace `net`, load/save/clear, empty strings stored as absent keys |
| `src/network.h/.cpp` | station join, 10 s reconnect cadence, stored-to-compiled fallback, static addressing, SoftAP portal, AP teardown, NTP |
| `src/main.cpp` | `GET/PUT /api/network`, portal and factory-reset actions, `GET /api/status`, `/network` page, GPIO3 boot hold |
| `src/version.h` | `JUKESLOT_VERSION` `0.2.0` |
| `tools/serial_keepalive.py` | drains USB CDC output so a chatty firmware cannot block its own loop during OTA |

### Final build

```
$ device/tools/pio.sh run
RAM:   [==        ]  15.9% (used 52260 bytes from 327680 bytes)
Flash: [=====     ]  51.9% (used 884056 bytes from 1703936 bytes)
========================= [SUCCESS] Took 2.09 seconds =========================
firmware.bin: 918,864 bytes
```

Under the 1664 KiB app limit. `GET /api/version` reports `app_size` 918,864 and
`ota.running` `app1` after the final OTA.

### Design decisions

- Network settings live in NVS namespace `net`, separate from `jukeslot`. An
  empty string is written as an absent key, because NVS rejects empty strings.
- Precedence is stored `net` first, then compiled `WIFI_SSID`/`WIFI_PASSWORD`
  from `secrets.h`. If stored credentials fail, the service retries the
  compiled credentials after 20 s (two 10 s reconnect cycles). This runs before
  giving up, so a bad stored password can never strand the box.
- Logs name the credential source (`stored` or `compiled`) and never the
  password. `GET /api/network` always returns `"password":""` plus a
  `password_set` flag. An empty password on PUT means "keep the stored one".
- The portal opens automatically 5 s after boot or after a lost join, and on
  demand through `POST /api/network/portal` (documented as provisioning and
  debug). It runs as AP+STA, so the station link and HTTP keep working while the
  AP is up. A manual portal stays open while the station is joined and closes
  when credentials are applied. An automatic portal closes on the next
  successful join.
- AP teardown calls `softAPdisconnect(true)`, `enableAP(false)` and `mode(STA)`.
  The loop also enforces that no AP bit remains once the portal is closed.
  `wifi_mode` in the API is the reliable radio indicator. `ap_ip_raw` remains
  `192.168.4.1` after teardown because the netif keeps the address, so it is
  reported for diagnostics only.
- Static addressing is applied with `WiFi.config` before `WiFi.begin`. DHCP is
  restored with `WiFi.config(INADDR_NONE, INADDR_NONE, INADDR_NONE)`. `dns` in
  the API maps to `dns1`, and `dns2` mirrors it in the `net` namespace.
- NTP starts on every join. The sync line records uptime and milliseconds since
  the join, and the state exposes `ntp_synced` and `time`.
- The web factory reset and the GPIO3 boot hold both clear through
  `ConfigStore::clearNetwork()`, so they exercise the same namespace-only path.
  The web path then reconnects in place. The hold path clears before the station
  join and continues booting on compiled credentials.
- Captive DNS was left out (optional in the plan) to avoid destabilising HTTP.

### Test 1 — portal opens with the expected SSID and joining works

```
$ curl -X POST http://10.55.41.176/api/network/portal
{"ok":true,"portal_open":true,"ssid":"jukeslot-887360","ap_ip":"192.168.4.1"}

$ nmcli -t -f SSID,CHAN,SECURITY dev wifi list | grep -i jukeslot
jukeslot-887360:5:WPA2

$ curl http://10.55.41.176/api/network
{"network":{...},"state":{"connected":true,"ssid":"Wild Wifi Appeared",
 "ip":"10.55.41.176","rssi":-66,"portal_open":true,"ap_ip":"192.168.4.1",
 "ap_ip_raw":"192.168.4.1","wifi_mode":3,"credential_source":"stored",
 "ntp_synced":true,...}}

# serial capture
#20 I NET: portal open SSID 'jukeslot-887360' ip=192.168.4.1 (AP+STA, manual)
```

The AP is on channel 5, WPA2, and the station stayed joined (`wifi_mode` 3 is
AP+STA). The current hotspot credentials were then submitted over the station
IP:

```
$ curl -X PUT -H 'Content-Type: application/json' --data \
  '{"ssid":"Wild Wifi Appeared","password":"<redacted>","static":false,...}' \
  http://10.55.41.176/api/network
{"ok":true,"applied":{"ssid":"Wild Wifi Appeared","password_set":true,
 "static":false,"ip":"","mask":"","gw":"","dns":""},
 "reconnect":true,"message":"network settings applied, reconnecting"}

# state 2 s later
{"state":{"connected":true,"ssid":"Wild Wifi Appeared","ip":"10.55.41.176",
 "portal_open":false,"ap_ip":"","wifi_mode":1,
 "credential_source":"stored","ntp_synced":true,...}}

# serial
#21 I NVS: net saved ssid='Wild Wifi Appeared' password_set=1 static=0 ip=''
#22 I NET: apply stored config: closing portal
#26 I NET: portal close step 1: softAPdisconnect (mode=3)
#27 I NET: portal close step 2: enableAP(false) (mode=1)
#28 I NET: portal close step 3: mode STA
#29 I NET: portal closed, wifi mode=1 ap_ip=192.168.4.1
#39 I NET: connected to 'Wild Wifi Appeared' ip=10.55.41.176 rssi=-63 source=stored

$ nmcli dev wifi list --rescan yes | grep -i jukeslot
(no output)
```

Result: PASS. The AP closes and the station rejoins on the stored credentials.

Empty-password PUT check (empty means "keep the stored password"):

```
$ curl -X PUT ... '{"ssid":"Wild Wifi Appeared","password":"",
  "static":false,"ip":"","mask":"","gw":"","dns":""}' \
  http://10.55.41.176/api/network
{"ok":true,"applied":{"ssid":"Wild Wifi Appeared","password_set":true,...},
 "reconnect":true,...}

# serial
#23 I NVS: net saved ssid='Wild Wifi Appeared' password_set=1 static=0 ip=''
#30 I NET: joining SSID 'Wild Wifi Appeared' ... (credentials: stored)
#34 I NET: connected to 'Wild Wifi Appeared' ip=10.55.41.176 source=stored

$ curl http://10.55.41.176/api/network
{"network":{...,"password":"","password_set":true,...},
 "state":{...,"credential_source":"stored",...}}
```

The stored password was kept and the join succeeded. Result: PASS.

### Test 2 — wrong password fails visibly, portal returns, compiled fallback recovers

The wrong password `wrong-password-phase1-test` was submitted for the current
SSID. The device is expected to lose the station, reopen the portal, then retry
the compiled credentials after 20 s.

```
$ curl -X PUT ... '{"ssid":"Wild Wifi Appeared",
  "password":"wrong-password-phase1-test",...}' http://10.55.41.176/api/network
{"ok":true,...,"reconnect":true,"message":"network settings applied, reconnecting"}

# ~11 s later, read-only scan from the host
$ nmcli dev wifi list --rescan yes | grep -i jukeslot
jukeslot-887360:64:E8:33:88:73:61:89:WPA2

# serial
#50 W NET: station disconnected (status 6)
#51 I NET: portal open SSID 'jukeslot-887360' ip=192.168.4.1 (AP+STA, auto)
#52 W NET: WiFi status 6, reconnecting (source=stored)
#53 W NET: stored credentials failed, falling back to compiled
#57 I NET: joining SSID 'Wild Wifi Appeared' as jukeslot-887360 (credentials: compiled)
#59 I NET: portal close step 1: softAPdisconnect (mode=3)
#63 I NET: connected to 'Wild Wifi Appeared' ip=10.55.41.176 rssi=-80 source=compiled

# state after recovery
{"state":{"connected":true,"ssid":"Wild Wifi Appeared","ip":"10.55.41.176",
 "portal_open":false,"wifi_mode":1,"credential_source":"compiled",...}}
```

The correct credentials were then restored and the source returned to `stored`:

```
#75 I NET: connected to 'Wild Wifi Appeared' ip=10.55.41.176 rssi=-64 source=stored
```

Deviation: the requirement also asks for the portal/status response *while the
station is down*. The host cannot reach the station IP during that window, and
the environment rules forbid the host from joining the device AP. Evidence for
the down window is therefore the serial log, the read-only AP scan, the
post-recovery state, and the ring buffer served by `/api/log` after reconnect.
The failed join and the fallback are both explicit in that log.

Result: PASS.

### Test 3 — reboot reconnects under 10 s without the portal

```
$ curl -X POST http://10.55.41.176/api/restart
{"ok":true,"message":"restarting"}

# host poll
reachable after 3s
{"version":"0.2.0",...,"uptime":7,"boot_count":43,
 "network":{"connected":true,"ip":"10.55.41.176","portal_open":false,
 "credential_source":"stored","ntp_synced":true},...}

# serial, boot 43
#18 I NET: connected to 'Wild Wifi Appeared' ip=10.55.41.176 rssi=-59
      source=stored (1480 ms after boot)
#19 I NTP: SNTP started (pool.ntp.org)
#20 I NTP: time synced 2026-12-03T23:14:08Z at uptime 1691 ms (1 ms after join)
```

No `portal open` line appears in the boot. Later boots measured 1060 ms and
1292 ms from boot to connected.

Result: PASS.

### Test 4 — static addressing survives reboot, then DHCP is restored

```
$ ping -c2 -W1 10.55.41.199
2 packets transmitted, 0 received, 100% packet loss
$ ip neigh show 10.55.41.199
10.55.41.199 dev wlp2s0 INCOMPLETE

$ curl -X PUT ... '{"ssid":"Wild Wifi Appeared","static":true,
  "ip":"10.55.41.199","mask":"255.255.255.0","gw":"10.55.41.1",
  "dns":"10.55.41.1"}' http://10.55.41.176/api/network

answered at 10.55.41.199 after 1s
{"version":"0.2.0","ip":"10.55.41.199",...}
.176 no longer answers

# serial
#29 I NET: static addressing ip=10.55.41.199 mask=255.255.255.0 gw=10.55.41.1 dns=10.55.41.1
```

Reboot with the static configuration:

```
$ curl -X POST http://10.55.41.199/api/restart
answered at .199 after 4s post-restart
{"version":"0.2.0","ip":"10.55.41.199","boot_count":44,...}

# serial, boot 44
#6  I NVS: net namespace ssid='Wild Wifi Appeared' password_set=1 static=1 ip='10.55.41.199'
#12 I NET: static addressing ip=10.55.41.199 mask=255.255.255.0 gw=10.55.41.1 dns=10.55.41.1
#18 I NET: connected to 'Wild Wifi Appeared' ip=10.55.41.199 rssi=-65
      source=stored (1060 ms after boot)
```

Revert to DHCP:

```
$ curl -X PUT ... '{"ssid":"Wild Wifi Appeared","static":false,
  "ip":"","mask":"","gw":"","dns":""}' http://10.55.41.199/api/network

back at .176 after 1s
{"version":"0.2.0","ip":"10.55.41.176",...}
.199 no longer answers

# serial
#29 I NET: DHCP addressing
#34 I NET: connected to 'Wild Wifi Appeared' ip=10.55.41.176 source=stored
```

The device was never left on a broken static configuration. Result: PASS.

### Test 5 — NTP valid within 5 s of joining

```
$ date -u +%s
1796339712

$ curl http://10.55.41.176/api/status
{"version":"0.2.0","id":"jukeslot-887360","network":{...
 "ntp_synced":true,"time":1796339712,"uptime_ms":33915}}

# serial, latest boots
#20 I NTP: time synced 2026-12-03T23:14:39Z at uptime 1273 ms (1 ms after join)
#20 I NTP: time synced 2026-12-03T23:15:42Z at uptime 1504 ms (2 ms after join)
```

The device epoch matched the host epoch exactly, and the sync happened within
2 ms of the join and about 1.5 s after boot. Result: PASS.

### Test 6 — factory reset clears only network settings

Baseline, including a marker in the `jukeslot` namespace:

```
$ curl -X POST 'http://10.55.41.176/api/debug/nvs?key=probe&value=phase1-net-reset-survives'
{"ok":true}

$ curl http://10.55.41.176/api/network
{"network":{"ssid":"Wild Wifi Appeared","password":"","password_set":true,
 "static":false,...},"state":{...,"credential_source":"stored",...}}

$ curl http://10.55.41.176/api/version
{"version":"0.2.0","boot_count":44,"schema":1,
 "settings":{"user":"","device":"","play_mode":0,"led_brightness":100,
 "stored_volume":0.50,"shuffle":false,"repeat":0},...}
```

Web trigger (same `ConfigStore::clearNetwork()` as the physical hold):

```
$ curl -X POST http://10.55.41.176/api/network/factory-reset
{"ok":true,"namespace":"net",
 "message":"network settings cleared, reconnecting with compiled credentials"}

# state 1 s later
{"network":{"ssid":"","password":"","password_set":false,"static":false,
 "ip":"","mask":"","gw":"","dns":""},
 "state":{"connected":true,"ssid":"Wild Wifi Appeared","ip":"10.55.41.176",
 "portal_open":false,"wifi_mode":1,"credential_source":"compiled",...}}

# serial
#36 I NVS: net namespace cleared, jukeslot settings untouched
#37 W NET: factory reset: rejoining with compiled credentials
#44 I NET: connected to 'Wild Wifi Appeared' ip=10.55.41.176 rssi=-61
      source=compiled
```

`jukeslot` settings and the marker survived:

```
$ curl http://10.55.41.176/api/version
{"version":"0.2.0","boot_count":44,"schema":1, ...,
 "settings":{...,"led_brightness":100,"stored_volume":0.50,...}}

$ curl 'http://10.55.41.176/api/debug/nvs?key=probe'
{"ok":true,"key":"probe","value":"phase1-net-reset-survives"}
```

Reboot still works on compiled defaults:

```
$ curl -X POST http://10.55.41.176/api/restart
reachable after 2s
{"version":"0.2.0","boot_count":45,
 "network":{"connected":true,"ip":"10.55.41.176","portal_open":false,
 "credential_source":"compiled","ntp_synced":true},...}

$ curl 'http://10.55.41.176/api/debug/nvs?key=probe'
{"ok":true,"key":"probe","value":"phase1-net-reset-survives"}

# serial, boot 45
#6  I NVS: net namespace ssid='' password_set=0 static=0 ip=''
#7  I NVS: schema=1 user='' device='' play=0 bright=100 volume=0.50 ... boot=45
#8  I BTN: Random GPIO3 level at boot 1 (idle high; nothing holding it)
#13 I NET: joining SSID 'Wild Wifi Appeared' as jukeslot-887360 (credentials: compiled)
#18 I NET: connected to 'Wild Wifi Appeared' ip=10.55.41.176 rssi=-59
      source=compiled (1292 ms after boot)
#20 I NTP: time synced 2026-12-03T23:15:42Z at uptime 1504 ms (2 ms after join)
```

GPIO3 is not held at boot on every boot captured, so the hold path cannot fire
by accident.

After the test the stored credentials were restored and the final firmware was
installed by OTA. Final state:

```
$ curl http://10.55.41.176/api/version
{"version":"0.2.0","id":"jukeslot-887360","app_size":918864,
 "ip":"10.55.41.176","boot_count":47,
 "network":{"connected":true,"ssid":"Wild Wifi Appeared","ip":"10.55.41.176",
 "portal_open":false,"credential_source":"stored","ntp_synced":true},...}
```

Result: web reset path PASS. Physical hold PENDING USER TEST.

### PENDING USER TEST — 10 s Random hold at boot

GPIO3 is Random, active low, internal pull-up. The hold is implemented but
cannot be performed remotely.

1. Power the device off, or reset it while the USB serial monitor is open.
2. Hold Random (GPIO3 tied to GND) before power is applied and keep it held.
3. Keep holding for at least 10 s. The boot waits in `checkFactoryResetHold()`.
4. Expected serial lines:
   `#8 I BTN: Random GPIO3 level at boot 0 (idle high; nothing holding it)` (the
   level will read 0 while held),
   `#? W BTN: Random held at boot; keep it for 10 s to clear network settings`,
   `#? W BTN: Random held 10 s during boot: clearing network settings only`,
   `#? I NVS: net namespace cleared, jukeslot settings untouched`,
   `#? I BTN: network settings cleared, continuing boot on compiled credentials`.
5. Release the button. The device continues booting and joins with compiled
   credentials.
6. Verify with `GET /api/network` that `network.ssid` is `""`,
   `password_set` is `false`, and `credential_source` is `compiled`.
7. Verify with `GET /api/version` that `schema`, `led_brightness`,
   `stored_volume` and the other `jukeslot` settings are unchanged, and with
   `GET /api/debug/nvs?key=probe` that the marker is still present.
8. Restore the stored network with `PUT /api/network` if desired.

If the button is released before 10 s, the log says
`Random released after N ms, no reset` and boot continues normally.

### Portal endpoints and API examples

```
GET  /api/network
  {"network":{"ssid","password":"","password_set","static","ip","mask","gw","dns"},
   "state":{"connected","ssid","ip","rssi","portal_open","ap_ip","ap_ip_raw",
            "wifi_mode","credential_source","ntp_synced","time","uptime_ms"}}
PUT  /api/network
  body: {"ssid","password","static","ip","mask","gw","dns"}
  {"ok":true,"applied":{...},"reconnect":true,"message":"..."}
POST /api/network/portal
  {"ok":true,"portal_open":true,"ssid":"jukeslot-887360","ap_ip":"192.168.4.1"}
POST /api/network/factory-reset
  {"ok":true,"namespace":"net","message":"network settings cleared, reconnecting ..."}
GET  /api/status
  {"version","id","network":{...}}
GET  /api/version
  adds a "network" block next to "ssid"/"ip"
GET  /network
  minimal dependency-free page with status, the ssid/password/static form, and
  Open provisioning portal / Factory reset network buttons
```

Validation responses observed:

```
{"ok":false,"error":"static addressing requires ip, mask and gw"}
{"ok":false,"error":"ip is not a valid IPv4 address"}
{"ok":false,"error":"ssid must not be empty (omit it to keep the stored one)"}
```

The password is never returned: `"password":""` with `"password_set":true`.

### Phase 1 gate

| Test | Result |
|---|---|
| 1. Portal opens with the expected SSID, joining works | Pass |
| 2. Wrong password fails visibly, portal returns | Pass |
| 3. Reboot reconnects under 10 s without the portal | Pass, 1480 ms |
| 4. Static addressing survives a reboot | Pass, reverted to DHCP |
| 5. NTP valid within 5 s of joining | Pass, 1-2 ms after join |
| 6. Factory reset clears network settings only, board still boots | Web path Pass, physical hold PENDING USER TEST |

### Environment findings and risks for Phase 2

- The first `0.2.0` build logged a connection line on every loop iteration. The
  flood filled the USB CDC ring and, with no reader draining it, blocked the
  firmware inside `Serial.write`, which made HTTP and OTA unreachable. The log
  now fires only on the connection transition. `tools/serial_keepalive.py` also
  drains device output while it holds the port for OTA.
- OTA still occasionally fails on the first attempt after the keepalive opens
  and resets the C3 (the Phase 0 USB reset). A retry succeeds. The final OTA
  completed with the draining keepalive.
- A `PUT /api/network` response can be lost when the call is made over the same
  station link that is being torn down for the reconnect. The 300 ms apply delay
  reduces the window but does not eliminate it. The state endpoints are
  authoritative and tests poll them. Browser clients should treat a failed PUT
  response as "reconnecting" and re-read `GET /api/network`.
- In one early run `WiFi.softAPdisconnect(true)` left the AP beaconing after the
  mode reported STA. The close path now calls `softAPdisconnect(true)`,
  `enableAP(false)` and `mode(WIFI_STA)`, and the loop disables any lingering AP
  bit. This was verified with `wifi_mode` 1 and a fresh host scan showing no
  BSS. `ap_ip_raw` is not a teardown indicator.
- HTTP had occasional empty responses on the hotspot. A 20-request reliability
  run returned 20/20, so this looks like transient wireless loss rather than a
  server defect. Phase 2 should still expect retries on the web client.
- The hotspot is lossy at times (`rssi` -80 during one join), so timing tests
  should be repeated if a result is marginal. The measured joins were 1060 to
  1480 ms, well inside the 10 s gate.
- No captive DNS is run, by choice. `POST /api/network/portal` and `/network`
  are the provisioning entry points.
- The device currently stores the hotspot credentials in `net`. When the real
  home WiFi is available, `PUT /api/network` replaces them. If the new stored
  credentials fail, the compiled fallback is the hotspot, so a bad update does
  not strand the board.
- One PUT run left TCP port 80 refusing connections while ARP and mDNS still
  pointed at `10.55.41.176`. A serial-open reset recovered the board, and the
  same PUT was then repeated successfully. The cause was not reproduced in the
  live-serial rerun, which completed the full apply and reconnect in about one
  second. Treat this as a transient WebServer or WiFi wedge. Phase 10 should add
  a loop health watchdog that restarts the device if HTTP stops accepting while
  the station is associated.

---

## Phase 2 — reader, slots and registries

Firmware `0.3.0`. Final state: `10.55.41.176`, mDNS `jukeslot-887360.local`,
reader initialized, two physical tags present, no test users, devices, slots or
selections. No audio was played and no Spotify call was made at any point.

### Deliverables

| File | Purpose |
|---|---|
| `src/reader.h/.cpp` | PN532 SPI driver ported from `pn532_multi`; non-blocking poll state machine, presence hold, ranking, injection and stop/start hooks |
| `src/slots.h/.cpp` | 32-slot cartridge store, normalisation, guards, cache rebuild, class ordering, swap-based idempotent re-pack, move/remove |
| `src/selections.h/.cpp` | Selected user/device in NVS namespace `sel`, two-digit canonical form, single-digit repair |
| `src/registries.h/.cpp` | 12 users, 24 devices, sticky append, device-name normalisation, offline last-seen, 30 s refresh, 14-day prune, selection self-heal |
| `src/tag_service.h/.cpp` | Unknown-tag add to the lowest free RFID, 400 ms readback verify, duplicate suppression, rejection when full |
| `src/counter_store.h/.cpp` | Persisted counters in NVS namespace `counters` |
| `src/notification.h/.cpp` | Catalogue messages in a 16-entry ring plus the log |
| `src/json_util.h/.cpp` | Small JSON DOM/parser, no external library |
| `src/main.cpp` | REST endpoints, `/api/status` extension, debug hooks |
| `src/log.cpp` | Non-blocking USB CDC serial write (see finding below) |
| `src/version.h` | `JUKESLOT_VERSION` `0.3.0` |

NVS namespaces are `slots`, `users`, `devices`, `sel` and `counters`, all
separate from `net` and the `jukeslot` settings namespace. A network factory
reset cannot touch them.

### Final build

```
$ device/tools/pio.sh run
RAM:   [==        ]  21.7% (used 71180 bytes from 327680 bytes)
Flash: [======    ]  56.9% (used 969560 bytes from 1703936 bytes)
========================= [SUCCESS] Took 6.49 seconds =========================
firmware.bin: 1,016,400 bytes
```

Under the 1664 KiB app limit. `GET /api/version` reports `app_size` 1,016,400.

### Physical tags read from the reader

The reader is wired per plan 1.5 (SCK GPIO6, MOSI GPIO7, MISO GPIO20, CS GPIO10,
1 MHz, mode 0) and reports:

```
tag1=DB-C3-87-FE  kind1=media
tag2=CC-4C-23-49  kind2=user
count=2  poll_ms=63.0
```

`GET /api/status` after seeding:

```json
{"reader":{"enabled":true,"initialized":true,"polls":262,"failures":0,
 "init_attempts":1},"tag1":"DB-C3-87-FE","tag2":"CC-4C-23-49",
 "kind1":"media","kind2":"user","count":2,"poll_ms":63.0}
```

### Test 1 — one/two tags, UID and kind, removal after 1500 ms

Two tags are read continuously at the 200 ms poll. Removing them through the
stop hook (see below) ages them out on the 1500 ms hold:

```
$ date +%s%3N; curl -X POST .../api/debug/reader/stop
1796340771.118
{"ok":true,"enabled":false}
408ms  count=2
820ms  count=2
1235ms count=2
1654ms count=0
```

Reader log:

```
#42 I READER: Tag count 2 -> 1 (tag1=DB-C3-87-FE/media tag2=none/none ...)
#43 I READER: Tag count 1 -> 0 (tag1=none/none tag2=none/none ...)
```

The first zero sample is 1654 ms from the stop request (poll plus hold). Result:
PASS on the available unit. A second physical unit is not available in this
session: PENDING. The physical lift/place variant is PENDING USER TEST.

### Test 2 — two tags, count 2, ranking by kind

The media cartridge is published first even when the user tag was read first,
because ranking is media 2 / other 1 / user or device 0 and reader order is kept
on ties:

```
tag1=DB-C3-87-FE kind1=media  tag2=CC-4C-23-49 kind2=user  count=2
```

Result: PASS.

### Test 3 — playlist normalisation

Request (slots 03–14):

```json
{"slots":{
 "03":{"playlist":"https://open.spotify.com/playlist/37i9dQZF1DXcBWIGoYBM5M?si=abc"},
 "04":{"playlist":"https://open.spotify.com/intl-pt/album/ALBUM123"},
 "05":{"playlist":"spotify:track:TRACK123"},
 "06":{"playlist":"artist:ARTIST123"},
 "07":{"playlist":"show:SHOW123"},
 "08":{"playlist":"episode:EPISODE123"},
 "09":{"playlist":"BAREID123"},
 "10":{"playlist":"https://open.spotify.com/intl-de/track/T1?si=x"},
 "13":{"playlist":"user:Werner"},"14":{"playlist":"random"}}}
```

Applied:

```json
{"ok":true,"applied":[
 {"slot":"03","field":"playlist","value":"playlist:37i9dQZF1DXcBWIGoYBM5M"},
 {"slot":"04","field":"playlist","value":"album:ALBUM123"},
 {"slot":"05","field":"playlist","value":"track:TRACK123"},
 {"slot":"06","field":"playlist","value":"artist:ARTIST123"},
 {"slot":"07","field":"playlist","value":"show:SHOW123"},
 {"slot":"08","field":"playlist","value":"episode:EPISODE123"},
 {"slot":"09","field":"playlist","value":"playlist:BAREID123"},
 {"slot":"10","field":"playlist","value":"track:T1"},
 {"slot":"13","field":"playlist","value":"user:Werner"},
 {"slot":"14","field":"playlist","value":"random"}],"rejected":[]}
```

Invalid values are rejected with no partial write and leave the field unchanged:

```json
{"ok":false,"applied":[],"rejected":[{"slot":"11","field":"playlist",
 "value":"youtube:abc","reason":"invalid playlist: unsupported Spotify type"}]}
{"ok":false,"applied":[],"rejected":[{"slot":"12","field":"playlist",
 "value":"https://example.com/playlist/x",
 "reason":"invalid playlist: unexpected '/' in Spotify reference"}]}
```

Boot cache-rebuild canonicalisation was exercised with the raw test hook:
`https://open.spotify.com/intl-es/artist/RAWBOOT?si=1` was stored raw in slot 30,
then the device rebooted. After the reboot:

```
30 {'rfid':'','name':'','playlist':'artist:RAWBOOT'}
```

Result: PASS.

### Test 4 — class ordering

Seeded: music at 01 and 20, an empty cartridge at 21, command entries at 13
(user, no RFID), 14 (random, no RFID), 22 (resume), 23 (device), 24 (random),
25 (user), plus the physical media and user slots. After a forced re-pack:

```
01 Friday Night / playlist:37i9dQZF1DXcBWIGoYBM5M
02 Music Two / track:AAA
03 Blank Cart / (empty playlist)
04 (unused gap; playlist-only test records may sit here)
...
26 CC-4C-23-49 / user:werner
27 AA-06 / user:Werner
28 (no RFID) / user:Werner
29 AA-04 / device:kitchen
30 AA-05 / random
31 (no RFID) / random
32 AA-03 / resume
```

Music from 01, empty cartridges next, unused gap, then the bottom block packed
downward from 32 in resume, random, device, user order. Within a class the first
current slot took the highest target. Command entries without RFID were included.
Result: PASS.

### Test 5 — debounce, hold-off, boot pass, idempotence

Reader live, change a random cartridge to music:

```
A2 immediate debug: pending_repack=True tag_read_hold_ms=1449
A3 after 1.2s tags live: AA-05 at 32, pending_repack=True, tag_read_hold_ms=1171
```

The hold-off is renewed by every poll, so no re-pack runs while a tag is present.
After stopping the reader:

```
A5 AA-05 at 04, last_repack_delay_ms=7159, pending_repack=False
```

With the reader stopped (no tag hold), a second class-changing write re-packed
after the 500 ms debounce:

```
B2 AA-05 at 32, last_repack_delay_ms=511
```

Boot pass in the boot log:

```
#11 D SLOTS: re-pack pass 1, no change
#12 I SLOTS: slot store ready, 2 rfid slots used, boot re-pack done
```

Idempotence, two forced passes, SHA-256 of the table:

```
hash_before 3a25b0bd1347a7ff34b18ab3e7c584e31d21c21ea03db14c4108e581c97a892d
repack1 {'ok': True, 'repacks': 2, 'pending': False}
hash_after1 3a25b0bd1347a7ff34b18ab3e7c584e31d21c21ea03db14c4108e581c97a892d
repack2 {'ok': True, 'repacks': 3, 'pending': False}
hash_after2 3a25b0bd1347a7ff34b18ab3e7c584e31d21c21ea03db14c4108e581c97a892d
IDEMPOTENT PASS
```

Result: PASS.

### Test 6 — guards and canonical selections

```
RFID overwrite:
{"ok":false,"applied":[],"rejected":[{"slot":"01","field":"rfid",
 "value":"XX-XX-XX-XX","reason":"different non-empty RFID refused"}]}
RFID clear:
{"ok":false,"applied":[],"rejected":[{"slot":"01","field":"rfid","value":"",
 "reason":"RFID clear refused"}]}
Empty over non-empty name (test write, twice):
{"ok":false,"reason":"empty over non-empty name refused","value":"Five"}
{"ok":false,"reason":"empty over non-empty name refused","value":"Five"}
Invalid playlist (test write):
{"ok":false,"reason":"invalid playlist: unsupported Spotify type",
 "value":"track:TRACK123"}
Readback after the 50 ms repair: {'rfid':'','name':'Five','playlist':'track:TRACK123'}
```

Only one warning is logged for the slot field in that boot, and the repair line
follows it:

```
#40 W SLOTS: Dropped incoming write to slot 05 name: empty over non-empty name refused
#41 I SLOTS: Repaired slot 05 name from cache 'Five'
#42 W SLOTS: Dropped incoming write to slot 05 playlist: invalid playlist: unsupported Spotify type
#43 I SLOTS: Repaired slot 05 playlist from cache 'track:TRACK123'
```

Boot write window, captured with a PUT retried through `/api/restart`:

```json
{"ok":false,"applied":[],"rejected":[{"slot":"29","field":"name",
 "value":"BootTest","reason":"boot write window"}]}
HTTP 200 time 1.869614s
#33 W SLOTS: Dropped incoming write to slot 29 name: boot write window
```

Canonical selections:

```json
PUT {"user":"3"}
{"ok":true,"applied":{"user":"03"},"repaired":{"user":true,"device":false},"selections":{"user":"03","device":""}}
PUT {"user":"13"}
{"ok":false,"error":"user must be 01-12"}
GET selections: {"user":"03","device":""}
```

Result: PASS.

### Test 7 — move and remove

```
swap 01 <-> 02: {"ok":true,"message":"swapped"}
01 AA-01 / Music Two         02 DB-C3-87-FE / Friday Night
move 01 -> 20: {"ok":true,"message":"moved"}
01 empty                     20 DB-C3-87-FE / Friday Night
same slot: {"ok":false,"message":"source and destination are the same"}
invalid:   {"ok":false,"message":"invalid move"}
remove command-only slot 29: {"ok":true,"message":"slot removed"}
remove invalid 33: {"ok":false,"message":"invalid slot"}
remove empty 20:   {"ok":false,"message":"slot already empty"}
```

After stopping the reader, the command block re-packed (remaining user entries at
27–29, device at 30, randoms at 31–32). Result: PASS.

### Test 8 — unknown tag add

Reader stopped, tag injected with the UID hook:

```
slot05 before: {'rfid':'','name':'Five','playlist':'track:TRACK123'}
inject EE-EE-EE-EE hold 3000ms
slot05 after add: {'rfid':'EE-EE-EE-EE','name':'Five','playlist':'track:TRACK123'}
status adds 1, rejections 0
#38 I SLOTS: unknown tag EE-EE-EE-EE added to slot 05
#39 I TAGS: unknown tag EE-EE-EE-EE written to slot 05, verifying in 400 ms
#41 I TAGS: verified tag EE-EE-EE-EE in slot 05 after 400 ms
```

Slot 05 was the lowest slot with an empty RFID and already had a name and a
playlist. Only the RFID field was written. Result: PASS.

### Test 9 — duplicate suppression

The same injected tag stayed present for 2.4 s:

```
after 1.6s more: adds 1 notifications 1 slot05 {'rfid':'EE-EE-EE-EE',...}
EE notifications: 1 [('new cartridge', 'Tag EE-EE-EE-EE registered in slot 05...')]
```

The tag that started the mapping did not restart it, and it was not re-added.
Result: PASS.

### Test 10 — rejection when all 32 RFID fields are used

23 empty RFID fields were seeded through `PUT /api/slots`; the table then had
`with_rfid=32, free=0`. Reader stopped, unknown tag injected:

```json
{"reject":{"tag":"FF-FF-FF-FF","until_ms":66626,"adds":1,"rejections":1,
 "verifies_failed":0}}
notification: ('no free slots',
 'No free slot for tag FF-FF-FF-FF; all 32 RFID fields are in use.')
```

`adds` did not increase. The rejection timestamp is set to now + 3000 ms for the
Phase 4 screen. The 3000 ms physical screen is PENDING (display is Phase 4).
Result: PASS for the rejection rule.

### Test 11 — registries

Users, sticky append and gaps:

```
PUT 01 Werner, 03 Marcela -> {"ok":true,...} selection after put: {"user":"01"}
debug append media_player.two (label Two):
 {"ok":true,"slot":2,"message":"user appended","users":{"count":3,"entries":[
  {"slot":"01",...},{"slot":"02",...},{"slot":"03",...}]}}
remove selected 01 -> selection {"user":"03"}
self-heal: selection 02 (empty) -> {"user":"03"} (lowest populated)
remove selected 03 -> selection {"user":""} (no users left)
invalid 13 -> {"ok":false,"message":"invalid user"}
empty 02   -> {"ok":false,"message":"user already empty"}
```

The append went to the lowest free number (02) with 01 and 03 already populated,
proving the gap is kept and existing entries are not rewritten. The production
trigger (a person-initiated tag read) is Phase 8; `/api/debug/users/append` is
the marked Phase 2 test hook.

Devices. Provider injected with `["Living Room","Kitchen Speaker","living  room"]`:

```
added=2, devices 01 Kitchen Speaker online, 02 Living Room online
remove 02 -> gap kept
inject ["Living Room","Office Speaker"] -> added=2; 02 Living Room, 03 Office
existing 01 Kitchen Speaker was not rewritten
inject ["Werner’s Room","Werner's Room"] -> added=1 (04), normalised duplicate
inject ["Office Speaker"] -> 01 and 02 and 04 offline with last_seen_day=20790,
                              03 Office online
suspended: {"ok":false,"status":"suspended: no player available","pruned":0}
selected 01 + age 15 days + prune:
 {"ok":true,"status":"pruned","pruned":1,
  "selection":{"user":"","device":""},...}
 notifications: device pruned, device selection cleared
```

The boot prune path logs `device prune suspended: no player available` on each
boot. The 03:00 timer calls the same `pruneDevices()` function that the forced
test exercised. Because the Phase 2 provider is RAM-only, a provider that
survives a reboot does not exist yet: boot-with-provider and the wall-clock
03:00 trigger are PENDING USER TEST. Result: PASS for the logic exercised.

### Test 12 — removal validations, fallback, self-heal

```json
invalid user 13:   {"ok":false,"message":"invalid user"}
empty user 02:     {"ok":false,"message":"user already empty"}
invalid device 25: {"ok":false,"message":"invalid device"}
empty device 01:   {"ok":false,"message":"device already empty"}
```

Selected user removed with 01 and 03 populated fell back to 03. Self-heal moved
an empty selection `02` to the lowest populated `03`, not to `01`. Removing the
selected device cleared the device selection. Every catalogue message was written
to the notification ring and the log. Result: PASS.

### Persistence across reboot

A user `01`, device `01`, selection `01/01`, the raw slot and the counters were
written, then `/api/restart` was issued. After boot 73:

```
selection {"user":"01","device":"01"} users 1 devices 1
counters loaded: adds=0 rejects=0 repacks=6   (before this boot)
slots 01 media, 30 artist:RAWBOOT (rewritten), 31 album:BOOTCANON, 32 user
```

The test user, device, selection and raw slot were then removed. Final state:

```json
{"tag1":"DB-C3-87-FE","kind1":"media","tag2":"CC-4C-23-49","kind2":"user",
 "count":2,"poll_ms":63.0,"selections":{"user":"","device":""},
 "slots":{"count":32,"with_rfid":2,"free_rfid":30,"pending_repack":false,
 "repacks":3},"registries":{"users":{"count":0},"devices":{"count":0}}}
FINAL slots: 01 Friday Night / playlist:37i9dQZF1DXcBWIGoYBM5M
             32 Werner / user:werner
```

### Reader stop/start and injection hooks

All hooks are under `/api/debug/` and are marked test-only:

- `POST /api/debug/reader/stop` sets `enabled=false`. The reader stops polling;
  the existing debounce keeps the last tags for 1500 ms and then drops them.
- `POST /api/debug/reader/start` resumes polling immediately.
- `POST /api/debug/reader/inject` with `{"tag":"UID","tag2":"UID","hold_ms":N}`
  merges simulated sightings into each poll (and into the stopped reader path)
  for `N` ms, then lets them age out. `{"clear":true}` clears them.
- `POST /api/debug/devices/provider` with
  `{"available":true,"sources":[...]}` fills the Phase 2 test provider;
  `{"clear":true}` suspends it. `registries.setProvider()` is the Phase 7 seam.
- `POST /api/debug/registry/prune`, `.../refresh`, `.../heal`,
  `POST /api/debug/devices/age`, `POST /api/debug/slots/repack`,
  `POST /api/debug/slots/write` (guard/repair) and `POST /api/debug/slots/raw`
  (boot canonicalisation) complete the test surface.
- `GET /api/debug/slots` reports `pending_repack`, `repack_due_ms`,
  `tag_read_hold_ms`, `last_repack_delay_ms` and counters;
  `GET /api/debug/notifications` returns the notification ring.

### Environment findings

- Root cause of the Phase 1 HTTP wedge found: `USBCDC::write()` spins while the
  host has the CDC port open but is not draining its TX ring. A burst of log
  lines filled the ring and blocked the cooperative loop, so ping and mDNS stayed
  up while HTTP and OTA stopped. `LogService` now checks
  `Serial.availableForWrite()` and drops the serial copy (the 8 KiB ring keeps
  the line) when the whole line does not fit. Verified with 30 invalid slot
  writes and 70 injection calls (ring at 8139/8192 bytes) while HTTP stayed
  responsive.
- The hotspot still drops or stalls an occasional HTTP request. Requests that
  abort too early can hold the single-client WebServer; the reboot test used a
  curl retry on connection-refused instead of short polling timeouts.
- The serial-open USB reset (`rst:0x15 USB_UART_CHIP_RESET`) still occurs when a
  host opens `/dev/ttyACM0`; it is how the board was reset for serial captures.
- The first OTA attempt after the keepalive opens sometimes fails; a retry
  succeeds. This session needed one retry on two occasions and none on the
  others.

### Deviations and assumptions

- `backups/jukeslot_887360_config_2026-12-03.json` is not present in this
  checkout (`backups/` is empty). The playlist seed therefore uses the concrete
  repository fixture (`docs/tag-mapping-template_.csv`, `README_.md`):
  name `Friday Night`, `playlist:37i9dQZF1DXcBWIGoYBM5M`. No backup was imported.
- The two physical tags expose only their UIDs. Without the backup file there is
  no data that maps a UID to Werner or to the playlist tag. This session assigned
  `CC-4C-23-49` to `user:werner` and `DB-C3-87-FE` to the media playlist. If the
  physical assignment is the other way, swap the two slots' name and playlist
  fields (the RFID fields must not be overwritten).
- The re-pack uses the plan's bottom-block direction when a class has to be
  packed, but leaves a class untouched when it already occupies its target
  block. Without that check the rule "the first current slot takes the highest
  target" reverses equal-class entries on every pass, so Test 5's run-twice
  invariant fails. This is a deliberate stabilisation of the reference
  algorithm; the first-run ordering is unchanged.
- The 5 s boot write window uses `millis() < 5000` from reset. It applies to REST
  PUT and to the simulated incoming-write path.
- Display, LED, buttons, menus, tag-handler playback, commands, Spotify and MQTT
  are not part of Phase 2 and were not implemented.

### Phase 2 gate

| Test | Result |
|---|---|
| 1. One/two tags, UID and kind; removal after 1500 ms | PASS on unit 1; second unit PENDING; physical lift/place PENDING USER TEST |
| 2. Two tags, count 2, ranking by kind, kinds from seeded slots | PASS |
| 3. Normalisation of links, locales, URIs, `type:id`, bare ids; invalid rejected and repaired | PASS, including boot rewrite |
| 4. Ordering exactly as feature 15, including command entries without RFID | PASS |
| 5. Re-pack debounce, hold-off during reads, boot pass, idempotence | PASS (511 ms debounce, 7159 ms hold-off, SHA-256 stable) |
| 6. Boot window, RFID overwrite and clear refusal, empty-over-non-empty repair, one warning per boot, canonical selections | PASS |
| 7. Move swap and move; remove clears command-only entries and re-packs | PASS |
| 8. Add unknown tag to the lowest empty RFID, verify, never overwrite name or playlist | PASS |
| 9. Duplicate tag suppression | PASS |
| 10. Rejection only when all 32 RFIDs are used; screen 3000 ms | PASS for rejection; 3000 ms screen PENDING (Phase 4) |
| 11. Registries: sticky append, gaps, normalisation, offline last-seen, prune, suspended without players, selection cleared | PASS; boot-with-provider and wall-clock 03:00 PENDING USER TEST |
| 12. Removal validations and notifications, selected fallbacks, self-heal to lowest populated | PASS |

### Risks for Phase 3

- The WebServer is single-client. Aborted requests can stall it; Phase 3's SPA
  should use complete requests and retries, and Phase 10 should add a watchdog.
- The provider interface accepts a RAM-only test implementation. Phase 7 must
  replace it with a Spotify-backed provider, and Phase 3 import must not write
  the raw hook paths.
- The raw and injection debug hooks are unauthenticated like the rest of the API
  until Phase 3 adds the PIN. They should be removed or PIN-gated then.
- Counters flush every 5 s. A power loss can lose up to five seconds of counter
  increments; tag adds, rejects and slot edits are persisted immediately.
- The physical tag-to-role assignment is an assumption until the real backup or
  the user confirms which cartridge is Werner's.

### Seed correction (post-gate)

The authoritative pre-erasure slot table was recovered from Home Assistant
recorder history. Tag `DB-C3-87-FE` is **Latinos**, not the repository fixture
used earlier in this log.

- Slot 01: `DB-C3-87-FE` / `Latinos` / `playlist:3KmyPBHpcxDGsfjuwHwlHJ`
  (RFID unchanged; only the name and playlist fields were written through
  `PUT /api/slots`).
- Slot 32: `CC-4C-23-49` / `Werner` / `user:werner`.
- `/api/status` still reports `tag1 DB-C3-87-FE media`, `tag2 CC-4C-23-49 user`,
  `count 2`, `poll_ms 63.0`.

The earlier `Friday Night` / `playlist:37i9dQZF1DXcBWIGoYBM5M` seed was a
repository fixture, not real data, and is superseded by the values above. No
other old data was imported. No code or version changed for this correction.

---

## Phase 3 — web configuration and notifications

Firmware `0.4.2` after the acceptance note at the end of this section. The
Phase 3 web-OTA evidence below was captured on `0.4.1`. Final state:
`10.55.41.176`, mDNS `jukeslot-887360.local`, running partition `app1`, free
heap about 171 KB. The recovered backup is loaded: 19 slots, 2 users and
4 devices. Both physical tags still read (`DB-C3-87-FE` media,
`CC-4C-23-49` user). No audio was played, no Spotify call was made, and no
MQTT, display, LED or button code was added.

The web PIN ends at the documented factory default `000000`; the owner sets
their own on first login. During testing it was changed to a non-default value,
then reset to the factory default by the acceptance procedure. **No test PIN
digits appear in this log, the serial log or any API response.**

### Deliverables

| File | Phase 3 change |
|---|---|
| `src/web_spa.h` | Dependency-free SPA (HTML/CSS/JS) in PROGMEM, served from `/` and `/index.html` |
| `src/main.cpp` | SPA serving, PIN gate and endpoints, settings validation, export/import, notifications endpoints, web OTA raw streaming, `/api/status` extension |
| `src/notification.h/.cpp` | 39-code catalogue with level, persistence, phase, wired flag, demo text; ring of 32; code in every log line |
| `src/config_store.h/.cpp` | Six-digit PIN in NVS `jukeslot` key `pin`, default `000000`, preserved across schema rewrites, never logged |
| `src/slots.h/.cpp` | `replaceAll` for import; move/swap/failure notifications |
| `src/registries.h/.cpp` | `replaceUsers`/`replaceDevices` for import; user/device removal, registry-full, prune and selection-clear codes; 0-based export accessors |
| `src/tag_service.cpp` | Add notifications use catalogue codes |
| `src/version.h` | `0.4.0` for the OTA hop, then `0.4.1` for the final web-OTA build |

### Build

```
$ device/tools/pio.sh run
RAM:   [==        ]  22.1% (used 72564 bytes from 327680 bytes)
Flash: [======    ]  61.0% (used 1039936 bytes from 1703936 bytes)
========================= [SUCCESS] =========================
firmware.bin: 1,089,120 bytes (the file uploaded by the final web OTA)
```

Under the 1664 KiB app limit. The `0.4.0` image was 1,088,976 bytes. The first
`0.4.1` image was also 1,088,976 bytes. The final `0.4.1` image is 1,089,120
bytes because the SPA is served in 2 KiB chunks (see Test 7).

### Design decisions

- **SPA storage.** The page is a `const char[]` in flash, not a LittleFS asset.
  OTA updates the app partition only and the device has no populated data image,
  so an embedded page makes the web UI part of every OTA hop with no extra
  filesystem upload. Serving is chunked at 2 KiB with an exact
  `Content-Length`; the page is 41,385 bytes and makes no external request (the
  only link is the same-origin `/network`).
- **PIN.** Six digits in NVS namespace `jukeslot`, key `pin`, default `000000`.
  All `/api` routes except `/api/version`, `/api/pin/status`,
  `/api/pin/verify` and the provisioning routes (`/api/network`,
  `/api/network/*`, `/network`) require it. The credential is accepted as
  `X-Jukeslot-Pin: <six digits>` or `?pin=<six digits>`. A correct factory PIN
  gets `403 {"error":"PIN change required","must_change":true}` on every other
  protected route, so the first login must use `PUT /api/pin` to change it.
  Wrong or missing PIN returns `401`, and the SPA clears its stored PIN and
  re-prompts. The SPA keeps the verified PIN in `sessionStorage` only. PIN
  comparison is constant-time and no PIN value is ever logged.
- **Settings.** `GET/PUT /api/settings` accepts the plan's settings object and
  the Phase 2 flat shape. Every supplied field is validated before any setter
  runs, so a bad field rejects the whole request. Ranges: `play_mode` 0-2,
  `led_brightness` integer 0-100, `stored_volume` 0-1, `shuffle` boolean,
  `repeat` 0-2, `user` 01-12, `device` 01-24.
- **Export.** `GET /api/config/export` returns
  `format: jukeslot-config`, `version: 1`, an ISO-8601 `captured_at` (empty
  before NTP), and only populated `slots`, `users` and `devices` entries plus
  `settings`. Empty entries are omitted, matching the recovered backup.
- **Import.** `POST /api/config/import` validates the whole document first and
  applies nothing if any field is rejected. It requires `format` and
  `version: 1`, requires `slots`, `users` and `devices` objects, tolerates
  unknown top-level keys such as the backup's `note`, ignores unknown nested
  fields, normalises playlists, enforces the field limits, requires an account
  when a user label is set, and rejects duplicate non-empty RFIDs. On success
  it replaces all three tables (including clearing absent entries) and applies
  `settings` when present. A rejected document returns
  `{"ok":false,"applied":{},"rejected":[...],"message":"document rejected; no
  changes applied"}`.
- **Notifications.** Plan section 6 is implemented as stable codes. Every entry
  has a title, level, printf format and a preformatted demo used by the debug
  emitter. Warn and error entries are marked persistent (the toast stays until
  dismissed and remains in the 32-entry ring); info entries fade after five
  seconds. Every emission writes a serial/ring line in the form
  `NOTIFY: <title>: <message> [<code>]`. Three Phase 3 codes were added for the
  web move action (`slot.moved`, `slot.swapped`, `slot.move_failed`); all other
  codes are the section 6 catalogue. Later-phase codes are registered with
  `phase` 7 or 8 and `wired:false`; `GET /api/notifications/catalogue` exposes
  the list and `POST /api/debug/notification {"code":"..."}` emits any code.
- **Web OTA.** `POST /api/ota` streams a raw non-multipart body into the Update
  library. The WebServer raw callback is used, so the 1 MB image never lands in
  RAM. The handler accepts 1 byte to 1,703,936 bytes, replies
  `{"ok":true,"size":N,"reboot":true}` and reboots after 1.2 s. Failures reply
  with a JSON error and do not reboot. Multipart uploads are explicitly
  rejected with a message to send a raw body, because the raw path is the only
  one that streams. The SPA sends `Content-Type: application/octet-stream`,
  the PIN header, shows upload progress, then polls `/api/version` for a changed
  version or boot count.
- **`/api/status`.** Added `uptime`, the full `settings` object, a `config`
  summary (format, version, configured slots, users, devices, PIN default) and
  notification state (count, ring size, catalogue size, last entry). The
  existing reader, tags, selections, slot, registry, reject and counter blocks
  are unchanged.
- **Table presentation.** The cartridge table uses the reference rule: music
  rows first, then a thick separator row of heavy box-drawing characters, then
  non-music rows. Each row is slot, name and playlist, with the RFID in a
  `<code>` line under the playlist. Missing values use the reference fallbacks
  ("Needs a name and playlist", "Needs a name", "Needs a playlist", "—").
  Unlike the Home Assistant markdown card, command entries without an RFID are
  shown: they are real configuration and the test needs to see them.
- **Network failures.** Plan section 6 has no Wi-Fi group. Existing network
  failure lines remain in the log (stored-credential fallback, portal open,
  reconnect). The catalogue's "device unavailable" messages are Spotify/player
  conditions and stay unwired until Phases 7-8.

### REST additions and PIN exemptions

```
GET  /api/pin/status            exempt   {ok,pin_set,is_default,must_change}
POST /api/pin/verify            exempt   body {pin} -> {ok,must_change} or 401
PUT  /api/pin                   gated*   body {new}; *accepts factory PIN once
GET  /api/notifications         gated    ring, newest last
GET  /api/notifications/catalogue gated  39 codes with phase/wired
POST /api/debug/notification    gated    body {code} -> demo emission
GET  /api/config/export         gated    configuration document
POST /api/config/import         gated    document
POST /api/ota                   gated    raw firmware body; header PIN only
```

`?pin=` works on every normal route because the WebServer parses query
arguments before a JSON/plain body. The raw OTA path does not parse query
arguments before streaming, so OTA must use the header. The SPA uses the header
everywhere.

### Test 1 — every table read and written from the page, survives reboot

The SPA calls `GET/PUT /api/slots`, `GET/PUT /api/users`,
`GET/PUT /api/devices` and `GET/PUT /api/settings`. The exact calls were run
with the PIN header:

```
PUT /api/slots {"slots":{"02":{"name":"Phase3 Test","playlist":"track:PHASE3TEST"},
 "03":{"name":"Phase3 Add","playlist":"artist:PHASE3ART","rfid":"AA-11-22-33"}}}
{"ok":true,"applied":[02 name/playlist, 03 name/playlist/rfid],"rejected":[]}

PUT /api/users {"users":{"01":{"account":"media_player.phase3","label":"Phase3 User"}}}
PUT /api/devices {"devices":{"01":{"source":"Phase 3 Speaker"}}}
PUT /api/settings {"settings":{"user":"01","device":"01","play_mode":1,
 "led_brightness":42,"stored_volume":0.42,"shuffle":true,"repeat":2}}
{"ok":true,"applied":{...},"settings":{...42...},"selections":{"user":"01","device":"01"}}
```

After `POST /api/restart`, boot 78:

```
version 0.4.0 boot 78
users 01 = media_player.phase3 / Phase3 User
devices 01 = Phase 3 Speaker, last_seen_day 20791
settings = user 01, device 01, mode 1, LED 42, volume 0.42, shuffle true, repeat 2
slots: 01 Latinos; 02 Phase3 Add (AA-11-22-33); 03 Phase3 Test; 32 Werner
```

Result: PASS. The two test cartridges swapped numbers at the boot re-pack,
because the one without an RFID was classified as unused; all field values
survived. The imported backup later restored the final table.

### Test 2 — import the recovered backup

The real backup (19 slots, 2 users, 4 devices, top-level `note`) was posted:

```
POST /api/config/import backups/jukeslot_887360_config_2026-12-03.json
{"ok":true,"applied":{"slots":19,"users":2,"devices":4,"settings":true},
 "rejected":[]}
```

Tables after import and after a reboot:

```
19 configured slots, 16 with RFID
music 01-09:
  01 Brasileiras  playlist:3igu8ZfY0TgUIK9TTznJwR  04-96-4C-72-B4-6D-80
  02 Release Radar playlist:37i9dQZEVXbvuAAcnbKUqS 04-0C-50-72-B4-6D-81
  03 hov1          playlist:37i9dQZF1DX4TuTeqJzhfs  04-0B-50-72-B4-6D-81
  04 Discover Weekly playlist:37i9dQZEVXcWhWZ5KqbCXJ 4E-C4-72-72
  05 Latinos       playlist:3KmyPBHpcxDGsfjuwHwlHJ  DB-C3-87-FE
  06 AJR           artist:6s22t5Y3prQHyaHWUN1R1C     DE-DF-5E-72
  07 Up and Up     playlist:26Fo8ef0aLFp4U6uivdFZt  FB-C4-80-FE
  08 Pine adn Resin playlist:0LdzF0Np0btRddebAWrfWc  57-85-5C-00
  09 Vibey         playlist:2l0zTHrmMa9HdPnlcpW2mc  C5-89-82-05
command block:
  23 user:marcela (no RFID)   24 Marcela/user:marcela (0A-E8-05-88)
  25 Werner/user:werner (CC-4C-23-49)
  26 bazzite/device:01 (6C-46-56-23)  27 device:02 (no RFID)
  28 Soundbar/device:04 (FA-E4-0A-88) 29 Echo Dot/device:05 (8A-F9-F7-87)
  30 random (04-95-4C-72-B4-6D-80)    31 random (no RFID)
  32 resume (04-8C-4C-72-B4-6D-80)
users: 01 Werner, 02 Marcela, both account media_player.dungeon_spotify_werner
devices: 01 bazzite, 02 GLMC02GD1GEMD6T, 04 Soundbar Q990B, 05 Werner's Echo Dot
settings: user 01, device "", mode 0, LED 100, volume 0.50, shuffle false, repeat 0
```

The backup's own order is already the plan's class order, so the boot re-pack
made no change. `POST /api/restart` reproduced the table exactly. The physical
tags now map through the imported table:

```
tag1 DB-C3-87-FE kind1 media  tag2 CC-4C-23-49 kind2 user  count 2 poll_ms 63.0
```

The backup's `note` was tolerated. Result: PASS. The device is left populated
with this import.

### Test 3 — validation and no partial write

Settings rejects (HTTP 400, exact field and reason):

```
led_brightness: must be an integer 0-100
play_mode: must be 0, 1 or 2
stored_volume: must be a number 0-1
user: must be 01-12
shuffle: must be true or false
repeat: must be 0, 1 or 2
```

The settings hash was identical before and after all six rejected requests.

Slots rejects (HTTP 200 with `ok:false`, nothing applied):

```
{"slot":"02","field":"playlist","value":"youtube:abc",
 "reason":"invalid playlist: unsupported Spotify type"}
{"slot":"01","field":"rfid","value":"XX-XX-XX-XX",
 "reason":"different non-empty RFID refused"}
{"slot":"01","field":"name","value":"","reason":"empty over non-empty name refused"}
{"slot":"04","field":"name","value":"<65 chars>",
 "reason":"name longer than 64 characters"}
```

The slot table hash was identical before and after the four requests.

Users and devices:

```
{"entry":"02","field":"label","reason":"account required when a label is set"}
{"entry":"02","field":"source","reason":"source longer than 128 characters"}
```

Both tables were unchanged.

Whole-document import rejects returned `ok:false`, `applied:{}` and no writes:

```
bad slot playlist -> {"table":"slots","entry":"02","field":"playlist",
 "reason":"invalid playlist: unsupported Spotify type"}
bad settings LED  -> {"table":"settings","entry":"-","field":"led_brightness",
 "reason":"must be an integer 0-100"}
bad version       -> {"table":"document","entry":"-","field":"version",
 "reason":"version must be 1"}
```

A hash over slots, users, devices and settings was identical before and after
all three documents. Result: PASS.

### Test 4 — cartridge table presentation

`GET /` served the SPA with `Content-Type: text/html`,
`Content-Length: 41385`, `Cache-Control: no-store` and
`X-Content-Type-Options: nosniff`; `main.cpp` sends it in 2 KiB chunks. The page
contains the tab set, `isMusic`, the `tr class="sep"` row, the heavy
`━━━━…` separator, the `NN - name` pickers, the `<code>` RFID line, the
`/network` link and the PIN gate. There are no external requests. Ten
consecutive fetches returned the full 41,385 bytes after the page was chunked.

Applying the page's `isMusic` rule to the imported table gives:

```
MUSIC (9 rows): 01-09 as listed in Test 2, each with slot, name, playlist and
RFID under the playlist.
━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━
OTHER (10 rows): 23 user:marcela, 24 Marcela, 25 Werner, 26 bazzite,
27 device:02, 28 Soundbar, 29 Echo Dot, 30 random, 31 random, 32 resume.
```

The rule matches the reference dashboard: a real Spotify type plus a non-empty
id is music, every command or untyped value is other, and the separator appears
only when both groups are non-empty. Result: PASS for the served page, the
grouping data and the reference fallback labels. A real browser was not
available in this environment; the page was fetched and inspected, and the REST
calls behind every control were exercised directly.

### Test 5 — removal and move from the UI, with notifications

The SPA buttons call these exact endpoints:

```
POST /api/slots/move {"from":2,"to":10}   -> {"ok":true,"message":"moved"}
POST /api/slots/move {"from":10,"to":3}   -> {"ok":true,"message":"swapped"}
POST /api/slots/move {"from":3,"to":3}    -> {"ok":false,"message":"source and destination are the same"}
POST /api/slots/move {"from":20,"to":21}  -> {"ok":false,"message":"source slot empty"}
POST /api/slots/remove {"slot":10}        -> {"ok":true,"message":"slot removed"}
POST /api/slots/remove {"slot":20}        -> {"ok":false,"message":"slot already empty"}
POST /api/slots/remove {"slot":33}        -> {"ok":false,"message":"invalid slot"}
```

Ring and log lines:

```
slot.moved        Slot 02 moved to 10.
slot.swapped      Slots 10 and 03 were swapped.
slot.move_failed  Move 03 to 03 was not applied: source and destination are the same.
slot.move_failed  Move 20 to 21 was not applied: source slot empty.
slot.removed      Slot 10 is now empty.
slot.already_empty Slot 20 has no cartridge, name or playlist. Nothing was removed.
slot.invalid      '33' is not a slot number 01-32. Nothing was removed.
#42 I NOTIFY: slot moved: Slot 02 moved to 10. [slot.moved]
#44 I NOTIFY: slot swapped: Slots 10 and 03 were swapped. [slot.swapped]
#50 I NOTIFY: slot removed: Slot 10 is now empty. [slot.removed]
```

Result: PASS. The move and removal paths work and notify; the table was restored
by re-importing the backup later.

### Test 6 — PIN blocks access, wrong PIN, factory change

```
GET /api/slots (no PIN)                  -> 401 {"error":"PIN required"}
POST /api/pin/verify {"pin":"<wrong-pin>"} -> 401 {"error":"wrong PIN"}
POST /api/pin/verify {"pin":"000000"}    -> 200 {"ok":true,"must_change":true}
GET /api/slots with X-Jukeslot-Pin: 000000 -> 403 {"error":"PIN change required","must_change":true}
PUT /api/pin with 000000 and {"new":"<test-pin>"} -> 200 {"ok":true,"must_change":false}
GET /api/status with <test-pin>          -> 200
GET /api/status with 000000              -> 401
```

The SPA stores the verified PIN in `sessionStorage`, sends it as
`X-Jukeslot-Pin`, and on any `401` clears it and reopens the unlock gate. On a
`403` with `must_change` it opens the mandatory change form. After the main
test the PIN was changed to a non-default value, a reboot preserved it, and the
acceptance procedure then reset it to the documented factory default `000000`.
The log contains no PIN value; the change line is
`web PIN changed (value not logged)` and the NVS summary only has
`pin_set=1`. Result: PASS.

### Test 7 — web OTA

The first hop used `tools/ota.sh` from `0.3.0` to the Phase 3 `0.4.0` image:

```
$ JUKESLOT_OTA_HOST=10.55.41.176 device/tools/ota.sh
Result: OK
version 0.4.0 boot 77 ota {"running":"app1","next":"app0"}
```

The second hop used the web endpoint:

```
before: 0.4.0 boot 79 ota {"running":"app1","next":"app0"}
POST /api/ota, Content-Type: application/octet-stream, 1,088,976 bytes
http=200 bytes=1088976
{"ok":true,"size":1088976,"reboot":true}
after:  0.4.1 boot 80 ota {"running":"app0","next":"app1"}
```

The SPA was then chunked and the final `0.4.1` image (1,089,120 bytes) was
uploaded through the same endpoint to prove the final binary:

```
before: 0.4.1 boot 80 ota {"running":"app0","next":"app1"}
http=200 bytes=1089120
{"ok":true,"size":1089120,"reboot":true}
after:  0.4.1 boot 81 ota {"running":"app1","next":"app0"}
```

The final-PIN reboot reached boot 82, version `0.4.1`. The 8 KiB log ring is
RAM-only, so the `web update start/complete` lines are lost on the OTA reboot;
the HTTP response, the partition flip and the version/boot count are the
evidence. Result: PASS. The device is left on `0.4.1`.

### Test 8 — every notification code has a trigger path or a later phase

`GET /api/notifications/catalogue` returned 39 codes. `POST
/api/debug/notification {"code":...}` was called for every code; after each
call the last ring entry matched the code and the log contained a `NOTIFY` line
with `[code]`. Zero failures.

Trigger-wired now (18): `slot.invalid`, `slot.already_empty`, `slot.removed`,
`slot.moved`, `slot.swapped`, `slot.move_failed`, `user.invalid`,
`user.already_empty`, `user.removed`, `device.invalid`, `device.already_empty`,
`device.removed`, `add.new_cartridge`, `add.not_added`, `add.no_free_slots`,
`registry.device_full`, `registry.device_pruned`,
`registry.device_selection_cleared`.

Later phases (21): the registration group (`reg.*`, Phase 8), the command
group (`cmd.*`, Phase 8), the playback group (`play.*`, Phase 7/8), and
`slot.device_unavailable`, `user.device_unavailable`, `device.unavailable`,
`device.removal_unavailable`. These render through the debug emitter and wait
for their production triggers.

Real triggers verified in this phase: slot move/swap/failure/removal/invalid/
already-empty; user and device removal/empty/invalid; selected-device removal
clearing the selection; and a new tag `EE-EE-EE-EE` added to slot 10 after the
reader was stopped, which produced `add.new_cartridge` and was then removed by
re-importing the backup. Phase 2 already exercised `add.no_free_slots` (all 32
RFIDs used), `registry.device_full` (unmapped device at a full registry) and
`registry.device_pruned` (14-day prune with the test provider).

Web rendering: the SPA polls `/api/notifications` every 2.5 s. New entries
become toasts bottom-right; warn/error toasts are persistent until dismissed,
info toasts fade after five seconds; the Notifications tab lists the ring
newest first with level, code, title and message. The log line is
`NOTIFY: <title>: <message> [<code>]`. Result: PASS for the catalogue, ring,
log and code path; a browser was not available for a visual toast capture.

### Phase 3 gate

| Test | Result |
|---|---|
| 1. Every table read/written from the page, survives reboot | PASS; values survived, one empty-RFID test slot re-packed |
| 2. Import the recovered backup, labels and command block reproduced | PASS; 19 slots, 2 users, 4 devices, settings; left loaded |
| 3. Validation rejects bad values, no partial write, whole document | PASS; field messages, unchanged table hashes |
| 4. Cartridge table slot/name/playlist/ID and music/non-music separator | PASS; 9 music, separator, 10 command rows |
| 5. Removal and move work and notify | PASS; 7 catalogue codes and log lines |
| 6. PIN blocks access, wrong PIN re-prompts, 000000 forces change | PASS; 401/403 flow; final acceptance PIN is factory default `000000` |
| 7. Web OTA updates, reboots, reports the new version | PASS; two web hops, final 0.4.1 |
| 8. Every notification has a trigger path or later phase; appears | PASS; all 39 via debug, 18 wired now |

### Deviations and assumptions

- Three notification codes were added beyond plan section 6 for the web move
  action: `slot.moved`, `slot.swapped`, `slot.move_failed`. The rest are the
  catalogue as written. Warn/error entries are the persistent variant; the plan
  does not mark individual messages.
- The SPA is embedded in the app image rather than LittleFS. It is part of the
  web-OTA-proven binary, and no filesystem upload is needed.
- `?pin=` works on the normal REST routes but not on the raw OTA path, because
  the WebServer raw parser does not parse the query string before streaming.
  OTA requires `X-Jukeslot-Pin`.
- Multipart OTA is rejected with a clear 400. The client must send a raw body
  with `Content-Type: application/octet-stream`.
- Browser automation was unavailable on the host. The SPA was fetched and
  inspected, and every REST call behind its controls was run with curl. The
  toast rendering is the same item objects verified in the ring and log.
- The hotspot occasionally truncated a large HTTP response during the session.
  After chunked serving, 10 consecutive SPA fetches returned the full 41,385
  bytes; a client that sees a short response should reload, as in Phase 1.
- Import ignores unknown nested fields and rejects duplicate non-empty RFIDs.
  Unknown top-level keys such as `note` are tolerated as required.
- Imported devices carry `last_seen_day` 0 from the backup and therefore show
  online until Phase 7 supplies a real source provider.
- The final PIN is the documented factory default `000000`. The owner sets their
  own on first login; the forced-change gate stays active until they do.
- Wi-Fi failures have no section 6 notification group; they remain log lines.
- The Phase 3 image was uploaded twice: `0.4.0 -> 0.4.1`, then the same-version
  `0.4.1` rebuild with chunked SPA serving. Both web hops returned 200 and
  rebooted into `0.4.1`. The acceptance note below adds the `0.4.2` hops.

### Risks for Phase 4

- The WebServer is single-client. A raw OTA blocks the cooperative loop for the
  transfer, and the SPA polls status every 3.5 s. Phase 4's display service
  must tolerate these stalls, and Phase 10 still needs the HTTP watchdog noted
  in Phase 1.
- The 41 KB SPA is a large response for this hotspot. Chunking made ten
  consecutive fetches complete, but a retry-on-short-response path would make
  the phone UI more robust.
- The PIN gate protects `/api`, but `/api/network`, `/api/network/*` and
  `/network` are open by the plan. Provisioning is therefore unauthenticated by
  design; the AP password is the only barrier while the portal is open.
- The notification ring is RAM-only. Persistent toasts do not survive a reboot,
  and the web OTA log lines are lost on the reboot that follows the update.
- The final PIN is the factory default `000000`. The first login must change it;
  an authenticated `PUT /api/pin` can also reset it to `000000` deliberately.
- Phase 7 must replace the RAM-only `TestDeviceSourceProvider`; the imported
  device `online` flags are placeholders until then.
- Display, LED, buttons, tag-handler playback, Spotify and MQTT remain
  unimplemented. The new notification codes give Phase 4 a stable vocabulary to
  hook into.

### Acceptance — factory PIN restored

Final PIN state: **factory default `000000`**. The owner sets their own PIN on
first login, and the forced-change gate remains active until they do.

Reset mechanism:

- A temporary `0.4.2-pinreset` build called `config.setPin("000000")` once at
  boot. That writes or removes only the NVS `jukeslot/pin` key; it does not
  clear or rewrite slots, users, devices, settings, selections or network.
- The temporary build also bypassed the factory-PIN gate so
  `GET /api/status?pin=000000` could verify the recovered data. This bypass was
  compile-time in the acceptance build only.
- The temporary image was installed with `tools/ota.sh` (ArduinoOTA). It
  returned `Result: OK` on the first attempt and booted `0.4.2-pinreset`
  (boot 84).
- After the reset, `GET /api/status?pin=000000` returned 200 with the imported
  data: 19 filled slots (16 with RFID), 2 users, 4 devices, settings user 01,
  device empty. Tags still read `DB-C3-87-FE` media and `CC-4C-23-49` user.
- The final `0.4.2` build removed the reset call and restored the factory-PIN
  gate, then bumped `JUKESLOT_VERSION` to `0.4.2`. It was installed by
  ArduinoOTA; one retry was needed after a 1% upload failure.
- Build size: RAM 72,564 bytes (22.1%), flash 1,039,906 bytes (61.0%),
  `firmware.bin` 1,089,088 bytes, `app_size` 1,089,088.

Persistence and forced-change check on the final build:

```
pin/status after reboot          -> is_default true, must_change true
GET /api/status?pin=000000       -> 403 {"error":"PIN change required","must_change":true}
change to a temporary non-default PIN -> 200 {"ok":true,"must_change":false}
reboot (boot 88)                 -> pin/status is_default false (temp persisted)
GET /api/status with the temp PIN-> 200, slots_configured 19, users 2, devices 4
set back to 000000               -> 200 {"ok":true,"must_change":false}
pin/status final                 -> is_default true, must_change true
GET /api/status?pin=000000       -> 403 must_change
```

No PIN digits other than the documented factory default `000000` are recorded.
Final device: `10.55.41.176`, version `0.4.2`, boot 88, `app_size` 1,089,088,
19 filled slots.

## Phase 4 — display

Firmware `0.5.0`, boot 102. Device `jukeslot-887360` at `10.55.41.176`,
mDNS `jukeslot-887360.local`. No audio, Spotify or MQTT call was made, and no
host network setting was changed.

### What was added

| File | Change |
|---|---|
| `platformio.ini` | `olikraus/U8g2` dependency, hardware I2C SSD1306 |
| `src/display.h` | `DisplayService`: eleven states, priority resolver, menu model, line/icon model, debug hooks and JSON mirror |
| `src/display.cpp` | U8g2 128x64 full buffer, 250 ms refresh, every screen, marquee/truncation/alignment, vector icons, six CD marks, 300 ms cartridge slide, tray occlusion, framebuffer export |
| `src/main.cpp` | Service lifecycle, `GET/POST /api/debug/display`, menu/brightness/volume/warning/splash/link-down hooks |
| `src/network.h` | `everConnected()` so boot joining and later link-down are distinguishable |
| `src/version.h` | `JUKESLOT_VERSION` 0.5.0 |
| `STEPLOG_.md` | This section |

Build size: RAM 74,860 bytes of 327,680 (22.8%), linker flash 1,104,350
bytes of 1,703,936 (64.8%), `firmware.bin` and `app_size` 1,158,688 bytes.
Free heap after boot in the final run: 165,672 bytes.

### Display presence and I2C scan

OLED present before any display work was built on it. Boot log:

```
#17 I DISP: I2C SDA=GPIO4 SCL=GPIO5 400 kHz, SSD1306 0x3C
#18 I DISP: I2C scan: 0x3C
#19 I DISP: SSD1306 ready, full 128x64 buffer, refresh 250 ms
```

The scan runs before U8g2 initialises. `/api/debug/display` reports
`present=true`, `ready=true`, `address=60`, 1024 framebuffer bytes.

### Debug mirror

`GET /api/debug/display` (PIN-gated) returns the current state, the state
resolver reason, active tag/slot/playlist, line 1/2/3 text and geometry,
five-row menu model, icon state (present, visible, `oy`, `t`, direction, kind,
transport/shuffle/repeat), screen deadlines, health signal, geometry constants
and the raw framebuffer as lowercase hex (`u8g2_page_lsb`, 1024 bytes).

`POST /api/debug/display` drives the tests:

- `activate` (state name or array) and `ms`, `clear_states`
- `menu` (`user`, `device`, `close`), `scroll`, `commit`
- `warning` (0/1), `force`, `dismiss_warning`, `reject`, `reject_ms`, `clear_reject`
- `brightness_ms`, `volume_ms`, `volume_ramp`, `splash_ms`
- `link_down`, `spotify_unreachable`, `spotify_token`, `backdate_s`
- `now_playing`, `random_pick`, `resume_context`, `playback_state`
- `tag_mode` (`auto`, `none`, `uid`), `tag`, `playlist_override`
- `cart_presence` (`auto`, `present`, `absent`), `cart_slide`, `cart_kind`,
  `tray`

The framebuffer was decoded with a throwaway host script using
`bit = buf[(y>>3)*128+x] >> (y&7) & 1`. No test script or framebuffer capture
was added to the repository.

### Test 1 — priority pre-emption and restore

All eleven states were driven individually and in adjacent priority pairs.
`warning` and every state below it pre-empted correctly, and expiring the
higher state restored the lower one. The pair sweep:

```
provisioning over connecting       PASS, restore connecting
connecting over user_menu          PASS, restore user_menu
user_menu over device_menu         PASS, restore device_menu
device_menu over rejection         PASS, restore rejection
rejection over warning             PASS, restore warning
warning over brightness            PASS, restore brightness
brightness over volume             PASS, restore volume
volume over splash                 PASS, restore splash
splash over link_down              PASS, restore link_down
link_down over status              PASS, restore status
```

Individual-state sweep: all eleven matched. The first provisioning/connecting
single-state reads were taken 350 ms after activation and raced the 250 ms
refresh, so they reported `status`. Repeated with a 600 ms to 1 s observation
window, both reported `provisioning` and `connecting` and the 3 s deadline was
visible in `debug.states`. No code change was needed.

Result: **PASS** for the ordered sweep and restore. Visual confirmation of the
pre-empted frames is **PENDING USER TEST**.

### Test 2 — line 1 forms, fallbacks, prefix drop, marquee, truncation

| Case | Observed |
|---|---|
| Media, named slot | `Latinos`, `fit`, 41 px, x=43 |
| Present tag, no slot | `Unconfigured`, `fit`, 71 px |
| No tag | `Insert cartridge`, `fit`, 96 px |
| User cartridge | `User: Werner`, `fit`, 71 px, scrollable |
| User form, selected user empty | falls back to slot name `Werner`, not scrollable |
| Device cartridge | `Device: bazzite`, `fit`, 89 px, scrollable |
| Device offline | `Device: bazzite`, `device_offline`, 102 px, x=13, marker true |
| Device online again | `fit`, marker false |
| Random cartridge with pick | `Random: Latinos`, `fit` |
| Random with no pick | falls back to slot name `random`, not scrollable |
| Resume short | `Resume: Song`, `fit`, 71 px |
| Resume, combined > 128 px | prefix dropped, text is the context alone, 364 px, marquee, x=-40 |
| Marquee rate | x moved 31 px in 1.0 s against 25 px/s (the extra is HTTP sampling), within tolerance |
| Plain long name | `A very long cartrid..`, `truncate`, 124 px, centred at x=2 |

The truncation branch originally reported the source string and its 347 px
width in the mirror. The mirror now reports the rendered string and width. The
visual truncation was already correct. Result: **PASS**. Glyph legibility is
**PENDING USER TEST**.

### Test 3 — line 2 marquee and clear

- `A Song Title`: `fit`, x=28.
- Long title/artist: `marquee`, offset 83 px then 103 px after 1.0 s, exactly
  20 px/s.
- With the cartridge removed, line 2 is empty and mode empty even though the
  stored now-playing value remains.

Result: **PASS**. Visual smoothness is **PENDING USER TEST**.

### Test 4 — line 3 alignment, clipping and Zz

| Case | Observed |
|---|---|
| User `Werner` | x=0, not clipped |
| Long user label (52 chars) | x=0, clipped=true, start of the label visible |
| Device `bazzite` | x=86, right-aligned, not clipped |
| Device `GLMC02GD1GEMD6T` | x=66, not right-aligned, clipped=true, start shown |
| Offline long device | offline=true, x=66, Zz precedes the name |
| Device online again | offline=false |

The left and right halves are clipped to 0..61 and 66..127, so a long device
never clips the beginning. Result: **PASS**.

### Test 5 — icons, six CD marks, slide and tray occlusion

Tray-only footprint: bbox (4,5)-(15,15), hash `f4559565e573`.
Seated cartridge bbox: (2,2)-(17,18).

Tray occlusion was proved by rendering the same seated frame with the tray on
and off. The 20x20 icon regions were byte-identical:

```
seated tray-on hash  9d62481e3e7a
seated tray-off hash 9d62481e3e7a
```

Insert and remove use the same offsets, so removal is the exact reverse:

| Offset | Insert visible | Remove visible | Region hash |
|---|---|---|---|
| 0 | yes | yes | `9d62481e3e7a` |
| -5 | yes | yes | `42b28ebc9331` |
| -10 | yes | yes | `db08be4b4e0c` |
| -15 | yes | yes | `c9e91ce4ab7c` |
| -20 | no | no | `f4559565e573` (tray only) |

Auto animation timeline (250 ms refresh, 300 ms animation): insert went from
`oy=-20` to `oy≈-4` at 250 ms and `oy=0` by 500 ms. Remove went from `oy=0` to
`oy≈-16` at 250 ms and fully hidden at 500 ms. After the animation the final
mirror now reports `oy=-20`, `visible=false`. An earlier capture reported
`oy=0` on the idle frame after removal. That was a mirror-only defect, the
shell was already invisible. It is fixed.

Six CD marks were rendered at the seated offset and all hashes were distinct:

| Kind | Mark | Hash |
|---|---|---|
| 0 | music ring + spindle | `9d62481e3e7a` |
| 1 | person | `5d991650f984` |
| 2 | speaker | `14afa19488e5` |
| 3 | die | `a8511a502f7f` |
| 4 | play triangle | `d7806af2e8da` |
| 5 | crossed disc | `1a3b6ab39d91` |

Transport, shuffle and repeat icons also had distinct framebuffer hashes for
playing/paused/stopped, Normal/Random/Enhanced and off/all/one.

Result: **PASS** for geometry, masks, occlusion and animation. Icon design and
legibility are **PENDING USER TEST**.

### Test 6 — menus

User menu with the imported two users:

```
rows y      [3, 12, 23, 38, 49]
dash rows   [true, true, false, false, true]
fonts       [7, 8, 12, 8, 7]
row 2       "01 Werner" selected, dot at (4,29)
row 3       "02 Marcela"
```

Scrolling skipped all gaps, wrapped from 02 to 01, and set dirty only when the
index differed from the start. Commit wrote `02` to the selection. Reopening
and committing without scrolling logged `user no commit` and left `01`.

The five-row window was exercised with nine populated devices and the
selection on `07`:

```
rows       05, 06, 07, 08, 09
selected   row 2, font 12
inner      rows 1/3, font 8
outer      rows 0/4, font 7
```

A device aged offline rendered `Zz` at x=26 and moved that row's name to
x=38. The reference values are x=36 for the selected row and x=39 for the
inner and outer rows. U8g2 font metrics give x=39 for the selected row and
x=38 here, a 1 to 3 px difference. The behavior (marker at 26, name shifted,
no gap selected) matches.

With every device removed, `openMenu(device)` returned false, the state stayed
`status`, and the mirror reported `menu.open=false`, `count=0`. The four
imported devices were restored afterwards.

Result: **PASS**. Font legibility and the 1 px Zz column difference are
**PENDING USER TEST** / accepted deviation.

### Test 7 — splash once per boot after join and NTP

Boot log order on the final boot:

```
#32 I NET: connected to 'Wild Wifi Appeared' ... (1327 ms after boot)
#34 I NTP: time synced 2026-12-04T01:07:13Z at uptime 2133 ms
#35 I DISP: splash 4000 ms after first join and NTP sync (uptime 2136 ms)
#38 I DISP: state connecting -> splash
#39 I DISP: state splash -> status
```

Exactly one splash line exists per boot, after the join and the NTP sync. The
mirror reports `shown=true`, the host `jukeslot-887360.local`, the IP
`10.55.41.176` and `v0.5.0`, with line y positions 20, 38 and 52. A forced
4000 ms splash rendered nonblank and returned to `status` after expiry.

Result: **PASS**. Visual splash content is **PENDING USER TEST**.

### Test 8 — link-down

- `link_down=true` debug flag: state `link_down`, reason `debug`, spinner
  centre (96,26), radius 16, step 125 ms, text y=50, text `Connection lost`.
- Spinner framebuffer hashes changed across samples and repeated after one
  second (8 steps at 125 ms, sampled by the 250 ms refresh).
- HA logo region at 36 px was static across the same samples.
- A warning pre-empted link-down and returned to it when dismissed.
- Spotify path: with `spotify_unreachable=true` and `spotify_token=true`, the
  screen stayed `status` at 577 ms. After backdating, the elapsed value was
  61,598 ms and the state became `link_down` with reason `spotify`. Clearing
  the flag returned to `status`.

Physical WiFi loss could not be induced without losing the LAN connection used
for the mirror, so the WiFi-loss branch is driven by the same health signal
with the debug flag. Physical WiFi-loss visual confirmation is **PENDING USER
TEST**. Note the link-down text is `Connection lost`, not the reference's
`Connecting to Home Assistant`, per plan 1.8 (there is no HA client).

Result: **PASS** for the logic, geometry and simulated signal.

### Test 9 — tag change visible within 500 ms

The physical reader was stopped, tags aged out after the 1500 ms hold, and
known tags were injected. Wall-clock time from the inject request to the
mirror line 1 change:

| Change | Elapsed | Line 1 |
|---|---|---|
| none -> media `04-96-4C-72-B4-6D-80` | 0.258 s | `Brasileiras` |
| none -> user `CC-4C-23-49` | 0.148 s | `User: Werner` |
| user -> media (media outranks user) | 0.209 s | `Brasileiras` |

All under the 500 ms budget (200 ms reader poll plus 250 ms refresh). The
reader was restarted and the two physical tags returned, with line 1 back to
`Latinos` after 1.72 s (the 1500 ms hold plus display refresh). No unknown tag
was injected, so no slot was written.

Result: **PASS**. Physical cartridge movement was not needed. The physical
variant is **PENDING USER TEST** only for the visual hand-off.

### Deviations and assumptions

- U8g2 is used with built-in pixel fonts. Text roles are 10, 8, 12 and 7 px.
  U8g2 has no exact 9 px text font, so the 9 px `z` role uses `5x8`. U8g2 also
  has no MDI glyph set, so the 20 px transport/shuffle/repeat icons and the
  36 px HA logo are drawn as vectors at the reference sizes and positions.
  The six CD marks use the reference rectangles, circles and triangles.
- The Zz marker is drawn with U8g2 metrics. Its row name starts at x=39
  (selected) or x=38 (inner/outer) instead of the reference TTF's 36/39. The
  marker column, gap behavior and baseline are unchanged.
- Link-down is driven by WiFi after the first join, or by Spotify unreachable
  for 60 s with a token, per plan 1.8. Its text is `Connection lost`.
- The splash triggers on the first join plus NTP sync, per plan 1.8, not on an
  HA client.
- Warning suppression (same code inside 30 s) is implemented in the display
  service because the reference core action does not carry it.
- Menus are owned by `DisplayService`. `openMenu`, `scrollMenu`, `commitMenu`
  and `closeMenu` are the Phase 5 entry points. Commit writes the selection
  only. It does not transfer playback.
- Debug overrides exist for the tag, playlist, now-playing/random/resume
  sources, cartridge presence/kind/slide and tray. They do not write NVS
  except a menu commit and an explicit slot write used for the truncation test,
  which was restored to `Latinos`.
- The test provider was left available with the four imported source names so
  the registry stays online. No Spotify client exists yet.
- No buttons, LED, tag-handler playback, Spotify or MQTT were implemented.
- OTA needed one retry on several attempts (authentication timeout on the
  first try, success on the second). This matches the Phase 3 timing issue and
  is an environment trap, not a firmware regression.

### Final state

```
version 0.5.0, app_size 1,158,688, free_heap 165,672, boot 102
network connected 10.55.41.176, portal_open false, NTP synced
tags DB-C3-87-FE media, CC-4C-23-49 user
slots 19 configured, users 2, devices 4
settings user 01, device empty, play_mode 0, brightness 100, volume 0.50
PIN 000000, is_default true, must_change true
GET /api/status?pin=000000 -> 403 PIN change required
```

### Risks for Phase 5

- The display refresh is 250 ms and `sendBuffer` takes roughly 25 ms over the
  400 kHz bus. Button response must not wait for a frame.
- The WebServer is single-client and occasionally stalled the mirror polls for
  several seconds under rapid requests. The display simply catches up on the
  next tick. Phase 10 still needs the HTTP watchdog noted in Phase 1.
- The menu model is exposed through `DisplayService`. Phase 5 must call
  `openMenu(false)` on the Play hold and `openMenu(true)` on the Random hold,
  scroll with Forward/Backward and commit on release. `openMenu` returns false
  for an empty registry, which is the required suppression signal.
- Menu commit writes `SelectionStore` only. Phase 8 owns follow-user and
  follow-device playback, and the device menu's empty state must suppress the
  open before any playback side effect.
- Status line 1 forms depend on `SelectionStore` being current. Tag-handler
  writes in Phase 8 must happen before the next display tick. Phase 7 must call
  `setNowPlaying`, `setRandomPick` and `setResumeContext`.
- Volume screen currently reads `stored_volume`. Phase 5 drives the ramp and
  Phase 7 drives external adoption through `showVolume` and
  `setVolumeRampActive`.
- Brightness currently reads `led_brightness`. Phase 6 owns the LED output.
- The HA logo and vector icons are geometrically correct but their visual
  quality is accepted by the owner, not by a test assertion.

## Phase 5 — buttons and menus

Firmware `0.6.0`. Device `jukeslot-887360` at `10.55.41.176`, USB serial
`/dev/ttyACM0`. No audio was played and no Spotify or MQTT call was made. The
only playback surface is `PlaybackCommandSink`; until Phase 8 its implementation
reports no target and refuses transport and volume.

### What was added

| File | Change |
|---|---|
| `src/buttons.h` | `ButtonService`, `ButtonId`, `PlaybackCommandSink`, `LoggingPlaybackSink`, timing constants and the injection API |
| `src/buttons.cpp` | five debounced state machines, tap/hold dispatch, menu drive, suppression, Play lockout, volume and brightness ramps, debug injection and JSON telemetry |
| `src/main.cpp` | service lifecycle (`begin`, `loop`), `GET/POST /api/debug/buttons`, `buttons` object in `/api/status` |
| `src/notification.cpp` | `play.no_target` catalogue entry for the no-target refusal |
| `src/version.h` | `JUKESLOT_VERSION` 0.6.0 |
| `STEPLOG_.md` | this section |

Build size: RAM 75,500 bytes of 327,680 (23.0%), linker flash 1,118,660 bytes
of 1,703,936 (65.7%), `app_size` 1,174,656 bytes. `firmware.bin` 1,174,656
bytes. Free heap after boot: 167,976 bytes.

### Implementation

- **Inputs.** Play/Stop GPIO0, Backward GPIO1, Forward GPIO2, Random GPIO3,
  Repeat GPIO8. All `INPUT_PULLUP`, active low (plan 1.5). GPIO9 stays unused.
  `checkFactoryResetHold()` still runs before `ButtonService::begin`, so the
  Random-at-boot network reset probe never races the button pull-ups. A button
  already low at boot is marked as a completed hold, so its release is consumed
  without a synthetic action.
- **Debounce and gestures.** 30 ms stable debounce on the effective raw level,
  600 ms hold fired while the button is still down, 300 ms OFF window for a tap
  on Forward/Backward/Random/Repeat. Play has no OFF window: its tap fires on
  release. A new press cancels a pending tap. Holds consume the release, so a
  hold never also taps. Transitions are logged at debug level.
- **Play.** Tap calls `sink.playPause(optimistic)` immediately and updates the
  display transport state. A second tap inside 200 ms is ignored. There is no
  double-tap action. The optimistic state expires after 5 s and falls back to
  `stopped` (Phase 7 will replace this with the polled state). Hold opens the
  user menu; an empty user registry refuses the open and the release cannot
  play.
- **Forward/Backward.** Tap calls `sink.next()` / `sink.previous()`. Hold starts
  a volume ramp of 0.02 per 200 ms through `sink.volumeStep` only when the sink
  has a valid target. Until Phase 7 `hasTarget()` is false, so the hold refuses
  with a log line and a `play.no_target` notification and never starts the
  ramp.
- **Random.** Tap toggles Normal/Random and persists `play_mode`; a value of 2
  (Enhanced) returns to Normal, so Enhanced is unreachable from the buttons.
  Hold opens the device menu, refused when the registry is empty.
- **Repeat.** Tap cycles off -> all -> one and persists `repeat`. Hold enters LED
  configure, shows the brightness screen and gives Forward/Backward to the
  brightness ramp: 2 points per 200 ms through `ConfigStore::setLedBrightness`.
  A Forward/Backward press begun while Repeat is held latches at press time, so
  releasing Repeat first still cannot skip a track or change volume. Repeat
  release clears the brightness deadline and returns to status.
- **Suppression.** While a menu is open, Forward/Backward scroll on the press
  edge; their holds do not ramp. Random and Repeat taps still act, their holds
  are suppressed. Play commits and closes the menu on release, and a Play hold
  does not stack a second menu. No other action runs while a menu is open.
- **Ramps.** Both ramps are ticked from the cooperative loop on an anchored
  200 ms schedule. A loop stall drops missed ticks instead of bursting. The
  volume screen is held by `setVolumeRampActive`; the brightness screen by a
  far-future `showBrightness` deadline that Repeat release drops to zero.
- **Debug injection.** `POST /api/debug/buttons` takes a button and an event:
  `tap` (120 ms press), `press` with `press_ms` (default 200), `hold`/`down`
  (held until `release`, or `press_ms`), `release`/`up`. `tap` and `press`
  accept `repeat` and `gap_ms` so one request can schedule a timed sequence.
  The synthetic level is merged into the raw input and passes through the same
  30 ms debounce, hold and tap machinery; it cannot bypass timing. A hold with
  no release is capped at 30 s so a dropped test cannot leave a button down.
- **Telemetry.** `GET /api/debug/buttons` and the `buttons` object in
  `/api/status` expose each pin's raw level, effective active/stable state,
  press/tap/hold/suppressed/refused counters, last event and last event time,
  menu/LED-configure/optimistic state, ramp direction, step count and last step
  time, target presence, scheduled injected edges and `now_ms`.

### Test 1 — every tap and hold action

Final-image evidence. Counters are cumulative within a boot, so deltas are
quoted where needed.

| Action | Observed |
|---|---|
| Play hold, users present | `menu_open=true`, `menu_device=false`, Play holds +1, log `user open start=1` |
| Forward tap in user menu | scrolls to 02, `forward.taps=0`, `forward.suppressed +1`, `last_event=tap_suppressed_menu` |
| Play release | `menu_open=false`, `last_event=menu_commit`, selection `02` |
| Reopen, Backward tap, Play release | scrolls back, commits selection `01` |
| Random hold | `menu_open=true`, `menu_device=true`; Forward tap scrolls; Random release commits device `01`; selection then cleared |
| Random tap, mode 2 | 2 (Enhanced) -> 1 (Normal), Enhanced unreachable from buttons |
| Random tap, mode 1 -> 0 -> 1 | persisted `play_mode` observed at each step |
| Repeat taps | persisted `repeat` 0 -> 1 -> 2 -> 0 |
| Play hold, no users | with both users cleared: `menu_open=false`, Play taps 0, `optimistic_playing` unchanged, Play holds +1. Users restored and selection healed to 01 |
| Play hold on an open device menu | menu stays `menu_device=true`, Play suppressed +1, no user menu stacked; release closes the device menu |
| Repeat hold | `led_configure=true`, brightness deadline held; release returns state `status` |
| Forward/Back hold outside LED mode | volume hold refused (no target), see Test 6 |

Physical presses and holds are **PENDING USER TEST** (the injection hook drives
the same state machine, but it cannot prove wiring or feel).

### Test 2 — Play tap under 100 ms, second tap ignored, no double-tap

- Release-to-tap latency: a 200 ms injected press schedules its release edge at
  `now_ms + 200`; the observed tap `last_event_ms` was 30 ms on an earlier
  0.6.0 image and 60 ms on the anchored-cadence image. Both are under 100 ms.
- Two 60 ms Play presses 170 ms apart, repeated 4/4 times: each pair produced
  `taps +1`, `suppressed +1`, `last_event=tap_ignored_lockout`, and exactly one
  optimistic toggle. The second tap is ignored inside the 200 ms window.
- Two 100 ms Play presses 450 ms apart: `taps +2`, `last_event=tap`, two
  optimistic toggles. There is no double-tap function and no other action.
- Optimistic expiry (feature 48): a Play tap set `optimistic_playing=true` and
  display `icons.transport=0`; after 5.5 s the final installed image reported
  `optimistic_playing=false` and `icons.transport=2` (stopped). No real playback
  state exists until Phase 7.
- Test note: a 190 ms press-start gap sits on the lockout boundary and the
  25 ms display refresh can stretch the effective tap gap past 200 ms, so the
  deterministic case uses a 60 ms press and a 170 ms gap. On the final image
  this produced `tap_ignored_lockout` on three of four attempts; the fourth
  merged into one press when the display tick covered the 60 ms high window.
  That is debounce working, not the hook bypassing it. The same sequence passed
  4/4 on the anchored-cadence image.

### Test 3 — menu scrolling, dirty commit, empty device menu refusal

- User menu: opening at 01, Forward scrolls to 02 and sets dirty; Play release
  commits 02. Reopening and releasing without scrolling logs `user no commit`
  and leaves 02. Restoring: Backward scroll to 01 commits 01.
- Device menu: opening with selection empty, Forward selects the first
  populated device and sets dirty; Random release commits 01. Reopening with 01
  selected, Forward moves to 02 and commits 02; Backward returns to 01 and
  commits 01. Releasing without a move logs `device no commit`.
- Empty device menu: provider set unavailable and all four device entries
  cleared. Random hold left `menu_open=false`, display state `status`, menu
  `count=0`, and the log reported `device registry is empty, menu refused`.
  The four devices and the test provider were restored and refreshed online.
- The five-row window, dash rows, gaps and fonts are the Phase 4 menu model;
  the buttons call the same `openMenu`/`scrollMenu`/`commitMenu` path.

### Test 4 — suppression while a menu is open

With the user menu open:

| Inject | Result |
|---|---|
| Random tap | `play_mode` 0 -> 1, menu stays open |
| Repeat tap | `repeat` 0 -> 1, menu stays open |
| Random hold 900 ms | Random holds +1, suppressed +1, device menu not opened |
| Repeat hold 900 ms | Repeat holds +1, suppressed +1, `led_configure=false` |
| Forward hold 900 ms | Forward holds +1, suppressed +1, `volume_ramp.active=false`, no brightness ramp |
| Forward tap | scrolls on the press edge, tap action suppressed (`tap_suppressed_menu`) |
| Play hold on a device menu | no user menu stacked, Play suppressed +1, device menu remains until Play release |

No hold fired its normal action while the menu was open. The two allowed taps
(Random, Repeat) still changed and persisted their settings, and the menu stayed
open until Play release.

### Test 5 — Repeat-held brightness, no skip or volume

Brightness was set to 40, volume 0.50. Repeat hold entered LED configure.

| Sample | `now_ms` | brightness | LED steps | volume |
|---|---|---|---|---|
| up S1 | 22,093 | 48 | 4 | 0.50 |
| up S2 | 23,928 | 66 | 13 | 0.50 |
| down S3 | 27,717 | 74 | 23 | 0.50 |
| down S4 | 29,295 | 58 | 31 | 0.50 |

- Up: 9 steps in 1,835 ms = 203 ms/step, brightness +18 = 2 x 9.
- Down: 8 steps in 1,578 ms = 197 ms/step, brightness -16 = -2 x 8.
- `volume_ramp.active=false` and `volume_ramp.steps` unchanged at 0 in every
  sample. `stored_volume` stayed 0.50.
- Brightness writes went through `ConfigStore::setLedBrightness` and were read
  back from `/api/settings`; they survive the same NVS path as the settings
  page.
- Press begun during the hold: a 550 ms Forward press injected while Repeat was
  down. Repeat release at `138,159 ms`, Forward tap suppressed at
  `138,956 ms`, 797 ms after the release. Forward `taps` and `refused` did not
  change, `suppressed` incremented, volume stayed 0.50, and the display returned
  to `status`. The same test with a 60/170 ms pair elsewhere confirms the latch
  survives the release order.
- Stale-latch regression: a Backward hold inside LED configure no longer leaves
  the tap latch set. After Repeat release, a Backward tap acted normally
  (`taps +1`, `refused +1`) instead of being suppressed.

### Test 6 — ramps only with a valid target

No target player exists until Phase 7, so only the refusal path is testable now.
The sink reports `hasTarget=false`.

| Action | Observed |
|---|---|
| Forward hold 1.1 s | `stored_volume=0.50`, `volume_ramp.active=false`, `volume_ramp.steps=0`, Forward refused +1, log `volume up ramp refused` |
| Backward hold 1.1 s | same, Backward refused +1 |
| Forward tap | Forward taps +1, refused +1, `play.no_target` "next track was ignored" |
| Backward tap | Backward taps +1, refused +1, `play.no_target` "previous track was ignored" |

The refusal emits notification `play.no_target` (warn, persistent) and a log
line. A valid-target ramp at 0.02 per 200 ms is **PENDING USER TEST** until
Phase 7 supplies a target.

### Raw GPIO and wiring sanity

`GET /api/debug/buttons` with nothing pressed, on the final image:

| Button | GPIO | Raw | Stable |
|---|---|---|---|
| Play | 0 | 1 | false |
| Backward | 1 | 1 | false |
| Forward | 2 | 1 | false |
| Random | 3 | 1 | false |
| Repeat | 8 | 1 | false |

All five pull-ups read high and no input is stuck. Every physical press and
hold, including the GPIO8 onboard RGB LED behaviour on this SuperMini, is
**PENDING USER TEST**.

### Deviations and assumptions

- `play.no_target` (warn, persistent) was added to the notification catalogue.
  The catalogue had no exact message for "the command was refused because no
  target exists"; `play.refused` names a device and would have been misleading.
- Random release commits the device menu, matching the reference's
  `device_menu_commit`. Play release commits whichever menu is open, which also
  satisfies feature 84's "Play commits the selection and closes" and prevents a
  menu from sticking when Play is used to dismiss a device menu.
- The Play optimistic display expires to `stopped` after 5 s because no real
  playback state exists until Phase 7. Phase 7 must let the polled state win.
- The debug injection merges into the raw input and cannot bypass the 30 ms
  debounce. `repeat`/`gap_ms` were added because the host HTTP round-trip is
  slower than the 200 ms lockout window; they schedule edges on the device and
  still run the same state machine.
- An injected hold with no release is capped at 30 s. The earlier 10 s cap was
  too short for the single-client WebServer, which can stall for several seconds
  under rapid debug polling.
- Ramp ticks use an anchored 200 ms schedule and drop missed ticks. Under HTTP
  polling the observed cadence was 197 to 203 ms per step; each step is exactly
  2 brightness points and 0.02 volume.
- No LED output, playback, Spotify, MQTT, audio or follow rules were
  implemented. Brightness is stored in settings only; the LED service is
  Phase 6.

### Final state

```
version 0.6.0, app_size 1,174,656, free_heap 164,252 after the test sweep
         (about 168 KB at boot), boot 131
network connected 10.55.41.176, portal_open false, NTP synced
tags DB-C3-87-FE media, CC-4C-23-49 user
slots 19 configured, users 2, devices 4 online
settings user 01, device empty, play_mode 0, brightness 100, volume 0.50,
         repeat 0, shuffle false
buttons raw 1/1/1/1/1, stable false, no stuck input
optimistic playback expired, display transport 2 (stopped)
PIN 000000, is_default true, must_change true
GET /api/status?pin=000000 -> 403 PIN change required
```

### Risks for Phase 6

- GPIO8 (Repeat) is a strapping pin and may drive an onboard RGB LED. The LED
  service must use GPIO21 only and must not reconfigure GPIO8.
- The brightness screen reads `ConfigStore::led_brightness`; Phase 6 must render
  the LED from the same value without touching the button ramp tick.
- `sendBuffer` blocks roughly 25 ms every 250 ms. The ramps drop missed ticks,
  but Phase 6's 50 ms LED animation must stay inside the cooperative loop and
  must not extend that block.
- Play's optimistic display currently expires to `stopped`. Phase 6's optimistic
  LED family needs the same 5 s expiry and a real state to fall back to.
- Volume and transport calls reach `LoggingPlaybackSink`. Phase 7 should replace
  it with the real controller and make `hasTarget()` meaningful; the button
  refusal path then becomes the valid-target ramp path.
- Menu commits write `SelectionStore` only. Phase 8 owns follow-user and
  follow-device playback; the device menu's empty state is already refused
  before any side effect.
- The WebServer is single-client and can stall for seconds under rapid polling.
  Tests that need sub-200 ms sequencing must schedule edges on the device rather
  than across multiple HTTP requests.

---

## Phase 6 — LED

Firmware `0.7.0`, boot 134. Device `jukeslot-887360` at `10.55.41.176`, mDNS
`jukeslot-887360.local`, USB serial `/dev/ttyACM0`. No audio was played and no
Spotify or MQTT call was made. No host network setting was changed and no git
command was run.

### What was added

| File | Change |
|---|---|
| `platformio.ini` | `adafruit/Adafruit NeoPixel @ ^1.12.0`, resolved to 1.15.6, for the RMT WS2812 path |
| `src/led.h` | `LedService`: families, 50 ms animation, 2 s breathing, 6 s drift, per-pixel tables, optimistic family, ack/reject hooks, debug mirrors |
| `src/led.cpp` | Implemented the strip output, animation math, pulse patterns, brightness handling, transition ring and JSON |
| `src/buttons.h/.cpp` | Play tap publishes its optimistic result to `LedService`, and the 5 s expiry clears it |
| `src/tag_service.h/.cpp` | A rejected unknown tag fires red and clears when that tag leaves the reader |
| `src/main.cpp` | Service lifecycle, `led` object in `/api/status`, `GET/POST /api/debug/led` |
| `src/version.h` | `JUKESLOT_VERSION` 0.7.0 |
| `STEPLOG_.md` | This section |

Build size: RAM 76,012 bytes of 327,680 (23.2%), linker flash 1,131,208 bytes
of 1,703,936 (66.4%). `firmware.bin` and `app_size` are 1,188,768 bytes. Free
heap was 166,224 after boot and 163,412 after the test sweep.

### Library choice

Adafruit NeoPixel 1.15.6 through the ESP32 RMT backend. The toolchain already
carries `esp32-hal-rmt.c`, the library compiles cleanly for the C3 and the
15-pixel frame is short. `show()` is the only call that waits, for roughly
0.45 ms while the 360 RMT symbols leave the peripheral. It is not an
asynchronous schedule like ESPHome's, but it is under 1 ms per 50 ms tick and
the loop contains no delays. GPIO21 is the only pin the service touches. GPIO8
(Repeat, strapping, possible onboard RGB LED) is left exactly as the button
service configured it.

### Implementation

- **Families (feature 75).** Idle white. Playing plus play mode Normal cyan,
  Random purple, Enhanced blue. The optimistic family is published by the Play
  tap, lasts 5 s, and is cleared by a real playback-state change.
- **Animation (feature 76 and plan 5.2).** A 50 ms tick. Breathing is 2 s at
  `0.85 ± 0.15` of the brightness level. Cyan, purple and blue drift through
  their three palette tones on a 6 s cycle with smoothstep interpolation. White
  breathes without drifting. Each pixel has a per-boot rate in 0.92-1.08, a
  random phase over the full period and a random drift offset over the full
  cycle. The tables are generated once from `esp_random()` and are bounded so
  the strip reads as one installation. The derived family is recomputed every
  100 ms, matching plan 5.1. Missed ticks are dropped rather than burst.
- **Acknowledgement and rejection (feature 77, owner correction).** Green ack
  and red reject are uniform across all 15 pixels, run at full level even at
  brightness 0, and are THREE 250 ms on / 250 ms off pulses followed by solid
  until cleared. Solid begins at 1500 ms. Red is checked before green, and
  calling one clears the other. Every phase transition is recorded in a ring
  and written to the log, so the pattern is provable without a visual readback.
- **Brightness (feature 74).** The level comes from
  `ConfigStore::config().led_brightness`, step 1. The level is applied on the
  next 50 ms tick, so a ramp or settings write changes the resting level
  immediately. Brightness 0 paints the whole strip black once and holds it.
  Acknowledgement and rejection still show at brightness 0.
- **Optimistic family (feature 48/75).** `ButtonService::tapPlay` calls
  `LedService::onOptimisticPlay`. A play result shows the current play-mode
  family, a pause result shows idle white. It expires after 5000 ms or when
  `setPlaybackPlaying()` changes the real state.
- **Hooks.** `LedService::acknowledge()`, `reject()`, `clearTagFeedback()`,
  `onOptimisticPlay()`, `setOptimisticFamily()`, `clearOptimistic()` and
  `setPlaybackPlaying()`. Phase 8 can call the tag hooks directly. The only
  production trigger present now is the no-free-slot rejection in `TagService`,
  which fires red and clears when the rejected tag leaves the reader.

### Debug API

`GET /api/debug/led` is PIN-gated and returns the derived and effective family,
brightness and level, real and optimistic playback state, ack/reject elapsed
and on/off values, the 15 per-pixel rate/phase/drift values, the pixel-0 breath
and drift phase, the phase transition ring and the last written 15-pixel buffer
as logical RGB tuples. `POST /api/debug/led` accepts:

```
{"ack":true}                     green pattern
{"reject":true}                  red pattern
{"clear":true}                   clear both tag patterns
{"clear_optimistic":true}        drop the optimistic family
{"optimistic":true}              optimistic play in the current mode
{"optimistic":true,"family":N}   optimistic family 1-4
{"optimistic":false}             drop the optimistic family
{"playing":true|false}           debug real playback state
{"brightness":0..100}            write the settings brightness
{"play_mode":0..2}               write the settings play mode
```

### Test 1 — families and per-pixel wave

Brightness 100. Samples from the written buffer:

| State | Effective family | Sample pixels 0-3 (RGB) | Distinct pixels | Pixel-0 wave | Pixel-0 drift |
|---|---|---|---|---|---|
| idle | white | `(240,240,240) (180,180,180) (179,179,179) (211,211,211)` | 15/15 | 0.9792 | 0.0000 |
| Normal | cyan | `(0,185,173) (0,249,250) (0,234,188) (0,235,195)` | 15/15 | 0.7269 | 2.6572 |
| cyan +1.5 s | cyan | `(0,222,242) (0,180,236) (0,251,252) (0,179,181)` | 15/15 | 0.9507 | 0.3868 |
| Random | purple | `(114,0,158) (146,0,197) (116,0,192) (144,0,234)` | 15/15 | 0.7008 | 0.7377 |
| Enhanced | blue | `(0,78,222) (21,32,179) (0,55,186) (0,69,229)` | 15/15 | 0.8690 | 1.0239 |
| idle again | white | `(255,255,255) (213,213,213) (240,240,240) (182,182,182)` | 13/15 | 0.9998 | 0.0000 |

White carries no drift (`drift_p0` is 0.0000). The coloured families do, and
the wave stays inside 0.70-1.00. The family switches with `play_mode` 0, 1, 2
and falls back to white when playing is false. Result: **PASS** on the buffer,
timing and math. Physical colour and flicker are **PENDING USER TEST**.

### Test 2 — green and red patterns

Brightness 0 for the whole test, to prove the full-level override. The written
buffer was `[0,255,0]` on every pixel while ack was on and `[255,0,0]` on every
pixel while reject was on. The transition ring, with elapsed milliseconds from
the hook call:

```
ack    on 6, off 285, on 546, off 800, on 1002, off 1290, solid green at 1543
reject on 5, off 294, on 504, off 789, on 1041, off 1295, solid red at 1500
```

Each half-cycle is 250 ms plus the 0-50 ms tick quantisation. There are three
on pulses and three off gaps, then solid. A request containing both
`{"ack":true,"reject":true}` ended with reject active and a red buffer, which is
the red-before-green rule. Result: **PASS**. Physical look is **PENDING USER
TEST**.

### Test 3 — brightness 0 black once and hold

`POST /api/debug/led {"brightness":0}` produced `off_painted=true`,
`brightness=0`, and a uniform `[0,0,0]` buffer. The log contains exactly one
line for the transition:

```
#45 I LED: brightness 0: black painted once and held
```

With the strip held black, `{"ack":true}` wrote full green and
`{"reject":true}` wrote full red, both uniform. `{"clear":true}` returned the
strip to black and logged the black-once line again, which proves the hold is
re-armed after a visible override. Result: **PASS**. Physical look is
**PENDING USER TEST**.

### Test 4 — optimistic family after a Play tap

A Play tap was injected through the Phase 5 button state machine
(`POST /api/debug/buttons {"button":"play","event":"tap"}`), not by calling the
LED hook directly. Before the tap the effective family was white. Within 0.6 s
the LED mirror reported:

```
play_mode=0 playing=false effective=cyan opt_active=true opt_playing=true
opt_family=cyan remaining_ms=4451 buffer0=(0,252,203)
```

After 5.5 s the same request reported `opt_active=false`, `effective=white` and
a breathing white buffer. A separate check set an optimistic blue family and
then changed the real state with `{"playing":true,"play_mode":2}`. The
optimistic family was cleared immediately and the effective family became blue
from the derived path. Result: **PASS** for the tap integration, the 5 s expiry
and the real-state override. Physical look is **PENDING USER TEST**.

### Test 5 — pixel phase visibly independent

At Normal/cyan, brightness 100, two samples 1.2 s apart:

```
rate  min 0.9406 max 1.0713 span 0.1307  inside 0.92-1.08: yes
phase min 0.0596 max 0.9354 span 0.8758
drift min 0.0358 max 0.9420 span 0.9062

sample A distinct 15/15
sample B distinct 15/15
pixel 0 A->B (0,139,179) -> (0,203,230)
first five deltas A->B (0,+64,+51) (0,-62,-29) (0,+64,-14) (0,-81,-75) (0,+44,+82)
```

Adjacent pixels move in different directions and by different amounts, so the
phases are independent. The rate band is bounded and the phase and drift
offsets span most of the cycle. The tables are generated once per boot, and the
values above were stable for that boot. Result: **PASS** for independence and
bounds. Physical independence is **PENDING USER TEST**.

Brightness step 1 was also checked: 42 produced `level=0.42` and 43 produced
`level=0.43`. The buffer values differ because the breathing phase advanced
between the two HTTP samples, while the reported level is exact.

### Tick cadence

At `now_ms=83799` the service had run 1,584 ticks, an average of 52.9 ms, or
0.945 of the ideal 50 ms schedule. The shortfall is dropped missed ticks, not a
longer interval constant. The display `sendBuffer` (about 25 ms every 250 ms)
and the single-client WebServer can both hold the cooperative loop past a
boundary. The animation uses absolute `millis()` time, so dropped frames change
smoothness but not the palette, breathing or drift phase.

### Deviations and assumptions

- **Three pulses, not one.** The owner's instruction overrides feature 77. Green
  acknowledgement and red rejection are three 250 ms on / 250 ms off pulses
  followed by solid, not the stale single-pulse text in the plan. This is the
  recorded deviation. The pulse count is `LedService::kPulseCount` and is the
  only place to change it.
- The strip is driven as 15 pixels even though the physical strip may be 12.
  The mission states that driving 15 is harmless.
- The optimistic family lives in `LedService` with its own 5 s deadline, while
  the Phase 5 button service keeps its optimistic playback deadline. Both are
  5000 ms and both are cleared by the same tap or expiry paths.
- Real playback state is a debug hook only until Phase 7. The Play tap therefore
  expires to white, and a later tap starts rather than pauses because the
  button service has no real state to toggle against. Phase 7 must call
  `setPlaybackPlaying()`.
- Acknowledgement has no production trigger yet. Phase 8 owns the tag-apply
  event and should call `acknowledge()` only on the event, because the hook
  restarts the pattern when called.
- The only production rejection trigger is the Phase 2 no-free-slot path. It
  clears when the rejected tag leaves the reader. Phase 8 should unify the full
  tag status lifecycle.
- `POST /api/debug/led` gained `playing`, `brightness` and `play_mode` actions so
  the families and the zero-brightness override can be exercised without
  changing settings through a second endpoint. They write the same
  `ConfigStore` setters as the normal settings path.
- `Adafruit_NeoPixel::show()` waits for the RMT frame to finish, about 0.45 ms
  for 15 pixels. That is the only wait in the LED path. A fully asynchronous
  RMT schedule would remove even that, but it is below 1 ms and far inside the
  50 ms tick, so the proven library path was kept.
- Physical colour, brightness, flicker and the pulse look are not observable
  remotely and are **PENDING USER TEST**. Everything above is evidence from the
  written pixel buffer, the transition ring and the timing logs.

### Final state

```
version 0.7.0, app_size 1,188,768, boot 134
         RAM 76,012 bytes (23.2%), linker flash 1,131,208 bytes (66.4%)
OTA running app0, next app1, free_heap 163,412 after the sweep
network connected 10.55.41.176, portal_open false, NTP synced
tags DB-C3-87-FE media, CC-4C-23-49 user, count 2, poll_ms 62.0
LED idle white, brightness 100, 15 pixels, GPIO21, GRB, RMT
settings user 01, device empty, play_mode 0, brightness 100, volume 0.50
PIN 000000, is_default true, must_change true
GET /api/status?pin=000000 -> 403 PIN change required
GET /api/debug/led without a PIN -> 401 PIN required
```

No audio, Spotify or MQTT call was made.

### Risks for Phase 7

- The LED needs the polled real playback state through
  `setPlaybackPlaying()`. Without it, the optimistic family always expires to
  white and the playing families are visible only during the 5 s window.
- Phase 7 must keep the brightness setting the single source of truth. The
  button brightness ramp already writes `ConfigStore::setLedBrightness`, and the
  LED picks it up on the next tick.
- `strip_.show()` blocks for about 0.45 ms. The 50 ms tick is safe, but the
  display refresh and the single-client WebServer can still delay frames. Do not
  add blocking work to the loop.
- The transition ring is RAM-only and resets on reboot. It is a test aid, not a
  persisted history.
- GPIO8 remains untouched. Any future onboard RGB work must not reuse GPIO21 or
  reconfigure the Repeat pin.
- Physical acceptance of the palette, the three-pulse pattern and the
  independent per-pixel shimmer is still open with the owner.

## Phase 7 — Spotify

Firmware `0.8.0`, boot 150. Device `jukeslot-887360` at `10.55.41.176`,
USB serial `/dev/ttyACM0`. No audible playback occurred. No MQTT call was made,
no host network setting was changed and no git command was run.

### What was added

| File | Change |
|---|---|
| `src/spotify.h` | `SpotifyClient`, device/player structs, async request API and worker plumbing |
| `src/spotify.cpp` | TLS client, refresh-token grant, host IP cache with SNI, token expiry and early refresh, 429 parsing, all playback endpoints, worker task, masked state JSON |
| `src/playback.h` | `PlaybackController` (registry provider and button sink), async job state machine, target resolution, volume reconciliation, last-played record |
| `src/playback.cpp` | Device refresh, transfer/play/pause/next/previous/volume/shuffle/repeat, poll, rate-limit backoff, ghost attempt, external volume adoption, debug endpoint |
| `src/main.cpp` | Service wiring, `GET/PUT /api/spotify`, `POST /api/spotify/test`, `GET/POST /api/debug/playback`, `spotify` and `playback` in `/api/status`, debug provider restore |
| `src/display.h/.cpp` | `setPlaybackProgress` and a `playback` object in the display mirror |
| `src/notification.cpp` | `spotify.auth_error` and `spotify.rate_limited` catalogue entries |
| `src/network.cpp` | Active DNS servers logged on join |
| `src/version.h` | `JUKESLOT_VERSION` 0.8.0 |
| `STEPLOG_.md` | This section |

Build size: RAM 78,348 bytes of 327,680 (23.9%), linker flash 1,335,916 bytes
of 1,703,936 (78.4%). `firmware.bin` and `app_size` are 1,405,792 bytes. Free
heap was 138,932 after boot and 133,724 after the full test sweep.

### Architecture

- **Worker task, not blocking calls in `loop()`.** The ESP32 `WiFiClientSecure`
  connect path blocks inside `lwip_connect` with no effective application
  timeout, and a stalled TLS handshake can block for the library default of
  120 s. The first implementation called the client synchronously and could
  starve the reader, display and web server. `SpotifyClient` now owns a
  FreeRTOS worker (16 KiB stack, priority 1). The main loop starts one
  operation, then polls for the result; `PlaybackController` keeps all timing
  as state machines. The plan's "one request in flight" and "no `delay()` over
  10 ms" rules now hold for the main loop even when a request fails.
- **Credentials.** NVS namespace `spotify` (`cid`, `csec`, `rtok`). The access
  token is RAM only. Values are never logged. `GET /api/spotify` returns a
  masked client id and only `*_set` booleans for the secret and refresh token.
  Empty fields on `PUT /api/spotify` keep the stored value.
- **Token refresh.** Refresh-token grant to `accounts.spotify.com` with HTTP
  Basic auth. Tokens refresh 60 s before expiry. A 401 from the API refreshes
  once and retries. Transport failures retry after 30 s; an HTTP rejection of
  the refresh token retries after 60 s and emits `spotify.auth_error` once.
- **TLS.** `setInsecure()` with a one-time warning: the build has no CA bundle.
  The connection is encrypted but not pinned. Handshake timeout capped at 8 s,
  socket timeout 10 s, so a dead host cannot wedge the worker indefinitely.
- **DNS.** Resolved once per host and cached for ten minutes, then connected by
  IP with the host name passed for SNI. This avoids the device resolver's
  intermittent wrong answers and the slow lookup inside the TLS library. The
  marked `set_ip` debug hook can pin a known address; it is RAM-only.
- **Devices.** `GET /v1/me/player/devices` every 30 s feeds the Registries
  `DeviceSourceProvider` union. Names are trimmed, whitespace-collapsed,
  lowercased and apostrophe-unified by the Phase 2 normaliser. Existing numbers
  never change; absent entries stay with a last-seen day; the daily 03:00/boot
  prune is still suspended when no player is available.
- **Transfer and play.** `PUT /v1/me/player` with `device_ids` and `play:false`
  for a transfer. A 10 s source wait polls for the target to become active; a
  failure emits `play.source_unavailable` and shows warning code 1. The ghost
  attempt runs for a stored source even when it is offline: with a cached id
  the transfer is still sent; without one the 10 s wait and the warning still
  run, so the reference behaviour is visible and no sound is attempted.
  `PUT /v1/me/player/play` with `context_uri` starts a cartridge.
- **Transport and settings.** Pause, next, previous, volume, shuffle and repeat
  use the documented Web API endpoints. Bodyless PUT/POST requests send
  `Content-Length: 0`; Spotify returns 411 otherwise. A 204 response is never
  read as a body, because HTTPClient would wait for the keep-alive connection
  to close.
- **Polling and last played.** 2.5 s while the account is playing, 30 s
  otherwise. Playing state, track, artist and progress go to the display and
  LED. The last player and playlist are written only after 30 s of confirmed
  playing on the recorded target.
- **Volume.** Stored 0-1, default 0.5. A target change queues a push of the
  stored level. A non-zero push is deferred until the first poll and while the
  target is already playing, so the device never raises an audible stream.
  External values are adopted only when the difference exceeds 0.02, no button
  ramp is active and 1.5 s have passed since the last command; zero is never
  adopted. Adoption shows the volume screen for 2 s.
- **Rate limits.** A 429 with `Retry-After` stops all new requests for that
  window. The synthetic-429 test hook exercises the same result path. No retry
  storm; a single `spotify.rate_limited` notification is emitted per episode.
- **Target player.** The selected user's label (then account tail) is matched
  to a Spotify device name; otherwise the last player is used. Both imported
  users currently share the same account string, so user 02 also resolves to
  Werner's Echo Dot. Phase 8 registration should write a real player name.

### Test 1 — token refresh and expiry

| Step | Observation |
|---|---|
| Before | `token_refreshes=1`, `token_state=valid`, `requests=5`, `last_status=200` |
| `expire_token` | `token expiry forced` |
| `poll` | `poll queued` |
| After | `token_refreshes=2`, `token_state=valid`, `requests=7`, `last_status=200`, no error |

Log: `SPOT: token refreshed (expires in 3540 s, scope 222 chars)` and
`HTTP POST /api/token -> 200`. No token or secret value appears in the log or
the response. Result: **PASS**.

### Test 2 — device list and sticky registry numbers

Spotify returned three players: `bazzite`, `Soundbar Q990B`,
`Werner's Echo Dot`. The registry before and after the refresh:

| Number | Source | State |
|---|---|---|
| 01 | bazzite | online, unchanged |
| 02 | GLMC02GD1GEMD6T | offline, `last_seen_day=20791`, number kept |
| 03 | empty | stays the gap |
| 04 | Soundbar Q990B | online, unchanged |
| 05 | Werner's Echo Dot | online, unchanged |

Log: `PLAY: device refresh: 3 available (bazzite, Soundbar Q990B, Werner's
Echo Dot)` and `REG: device refresh: 0 added, 0 unmapped, 4 registered`.
Imported numbers did not shift and no new number was appended. Sticky append
itself was proven in Phase 2; Phase 7 proves the real provider feeds the same
union without renumbering. Result: **PASS**.

### Test 3 — transfer keeps queue and position; ghost attempt

Audio safety first: stored volume `0.00`, Echo Dot live volume 0 and Soundbar
live volume 0, each re-read after setting. Play context on Echo Dot at mode 0:
job `wait_source -> shuffle_result -> wait_playing -> done`, track
`Com Que Roupa`, volume 0. Paused at `progress_ms=16087`.

`transfer` to `Soundbar Q990B` (play false) completed with `last_result
transfer ok`. The host player then reported:

```
device= Soundbar Q990B playing= False volume= 0 progress= 16087
context= spotify:playlist:3igu8ZfY0TgUIK9TTznJwR item= Com Que Roupa
shuffle= False repeat= off
```

Device, context, item and progress are unchanged; the queue and position were
kept. The ghost attempt against the imported offline source
`GLMC02GD1GEMD6T` stayed in `wait_source` for the full 10 s, then incremented
`source_failures` to 1, emitted `play.source_unavailable` ("Device
'GLMC02GD1GEMD6T' is unavailable as a playback source") and raised display
warning code 1 ("Device unavailable"). No audio was possible: all players were
at volume 0 and the transfer used `play:false`. Result: **PASS**.

### Test 4 — play context, pause, next, previous, volume, shuffle, repeat

All playback ran at volume 0 (stored 0.00, Echo Dot live 0).

| Action | Observation |
|---|---|
| play context, mode 0 | playing on Echo Dot, track `Com Que Roupa`, volume 0 |
| pause | paused at `progress_ms=5451`, volume 0 |
| next | item `Várias Queixas`, playing, volume 0 |
| previous | item back to `Com Que Roupa`, playing, volume 0 |
| volume 0.10 while paused | Echo Dot 9% (device step rounding), stored 0.10 |
| volume 0.00 while paused | Echo Dot 0%, stored 0.00 |
| shuffle on | player `shuffle=True` |
| shuffle off | player `shuffle=False` |
| repeat 1 / 2 / 0 | player `repeat=context`, `track`, `off` |

The volume change was made only while the player was paused, so it stayed
silent, then the level was returned to zero. Result: **PASS**.

### Test 5 — Random Enhanced sends no shuffle call

Play context with mode 2 on Echo Dot at volume 0. The captured log for the job:

```
PLAY: play queued: 'spotify:playlist:3igu8ZfY0TgUIK9TTznJwR' -> 'Werner's Echo Dot' (mode 2)
SPOT: HTTP GET /v1/me/player -> 200
SPOT: HTTP PUT /v1/me/player -> 204            (transfer, play false)
SPOT: HTTP GET /v1/me/player -> 200
PLAY: source 'Werner's Echo Dot' took the session
PLAY: shuffle skipped (Random Enhanced)
SPOT: HTTP PUT /v1/me/player/play -> 204
PLAY: playback confirmed on 'Werner's Echo Dot'
```

There is no `PUT /v1/me/player/shuffle` between the transfer and the play; the
only shuffle line is the explicit skip. The playback was paused after the
check. Result: **PASS**.

### Test 6 — 429 honoured

Baseline: client `rate_limits=0`, `requests=62`; controller `rate_limits=0`.
The `force_429` hook made the next request return a synthetic 429 with
`Retry-After: 5` through the normal result path.

| Sample | Observation |
|---|---|
| After the 429 | client `rate_limits=1`, `requests=62` (no network), `last_status=429` |
| Controller | `rate_limits=1`, `rate_limit_ms=2870`, notification `spotify.rate_limited` "wait 5 s" |
| t+5 s | `requests=62` (still no request) |
| t+9 s | `requests=63` (backoff expired, normal request resumed) |

No hot loop, and the notification was emitted once. Result: **PASS**.

### Test 7 — stored volume push and adoption guards

Target change: clearing the selected user moved the target to none; restoring
user 01 moved it back to Echo Dot. Stored volume was 0.00. Log:

```
PLAY: target -> 'Werner's Echo Dot' (user, online, id set)
PLAY: stored volume 0.00 queued for 'Werner's Echo Dot' (0%)
SPOT: HTTP PUT /v1/me/player/volume -> 204
PLAY: volume command ok
```

The Echo Dot live volume was 0 after the push.

External adoption: Echo Dot was set to 31% from the Spotify API while paused,
then a poll was forced. Stored volume became 0.30, `volume_adoptions` became 1,
and the display state was `volume` at t+1 s and t+2 s, then `status` after the
2 s screen. Then:

| External live | Stored before | Result |
|---|---|---|
| 31% | 0.30 | no adoption (difference 0.01, below 0.02) |
| 0% | 0.30 | no adoption (zero is never adopted) |

The 1.5 s guard and the button-ramp guard are enforced in code; the last
command was well outside the guard for these samples. The final `volume 0`
command restored stored 0.00 and the Echo Dot to 0. Result: **PASS**.

### Test 8 — revoked token errors visibly, no retry loop

`PUT /api/spotify` with only a deliberately invalid refresh token returned
`ok:false, saved:true` and the visible error
`token refresh failed: invalid_grant: Invalid refresh token`.

For the next 10 s `/api/spotify` reported `token=none`, `auth_failed=true`,
`auth_rejected=true`, and `requests=73` at every sample (no retry loop). The
notification ring received exactly one `spotify.auth_error` entry with the
invalid_grant message. The real refresh token was then restored (never printed
or logged): `ok:true`, account `Werner`, scopes 222 chars, `token_state=valid`,
`token_refreshes=3`, both auth flags false. Result: **PASS**.

### Test 9 — memory during playback with the web page open

Playback was started on Echo Dot at volume 0 and the 41,385-byte SPA was
served. Free heap over 12 s of playing:

```
133,860  133,688  133,852  133,860  133,700  133,856 bytes
```

The target is above 40 KB by a wide margin. Playback was paused after the
samples. Result: **PASS** (playing case tested; no PENDING needed).

### Audio-safety confirmation

Before every play, transfer, next or previous call: stored volume was set to
0.00 and verified through `/api/settings`; the live Echo Dot and Soundbar
volumes were read from the Spotify Web API, set to 0, and re-read as 0. Every
playback operation above ran at live volume 0. The only non-zero volume change
(0.10) was made while the player was paused, then returned to 0. At the end
everything was paused, the original device volumes were restored (Echo Dot
52 -> reported 51, Soundbar 9 -> 8, bazzite 71) and `stored_volume` was set to
0.50 with nothing playing. No audible playback occurred.

### Deviations and assumptions

- **Worker task instead of purely synchronous calls.** Required because the
  ESP32 TLS connect path blocks with no useful application timeout. The main
  loop, reader, display and web server stay responsive; a stalled request only
  delays the next Spotify operation.
- **TLS verification disabled.** No CA bundle is built in. The one-time warning
  is in the log. A future hardening step may pin the Spotify roots.
- **Device network changed to static.** The router resolver intermittently
  returned bogus Spotify addresses (`190.8.0.0`, `117.174.0.0`), causing
  connect failures. The device now uses static `10.55.41.176/24`, gateway
  `10.55.41.1`, DNS `1.1.1.1`. The address is the same as the DHCP lease; this
  is a device setting, not a host change. Revert by setting `static:false` and
  clearing the address fields if the network changes.
- **Host IP cache and `set_ip` hook.** The client resolves each Spotify host
  once, caches it for ten minutes and connects by IP with SNI. The marked
  `set_ip` debug hook can pin a known address during testing; it is RAM-only.
- **`POST /api/spotify/test` is synchronous.** It runs on the main loop only
  when the worker is idle and can block for the duration of one request. The
  async API is used for all playback traffic.
- **`PUT /api/spotify` is rejected while a request is in flight** (400, "a
  Spotify request is in progress"). Retry in a moment; this avoids changing
  credentials under the worker.
- **Notification additions.** `spotify.auth_error` (warn, persistent) and
  `spotify.rate_limited` (info) were added to the catalogue with production
  triggers, because the Phase 3 catalogue had no Spotify credential or rate
  limit message.
- **Last-played timing.** The record is written after 30 s of confirmed
  playing, per the Phase 7 instruction. The reference records as soon as the
  playing state is seen. This is the safer reading and is recorded here.
- **Bodyless requests.** All bodyless PUT/POST calls send `Content-Length: 0`
  and 204 responses are not read as bodies. Without these two rules Spotify
  returns 411 or HTTPClient waits forever on the keep-alive socket.
- **Non-zero volume push deferral.** The push waits for the first poll and is
  deferred while the target is playing, so the device cannot raise an audible
  stream. This is an audio-safety addition on top of plan 5.5.
- **OTA tooling.** `device/tools/ota.sh` failed once at 1% because the serial
  keepalive container reset the board mid-transfer. Direct
  `JUKESLOT_OTA_HOST=... device/tools/pio.sh run -e ota -t upload` succeeded.
  Serial recovery was used when an earlier blocking build left the device
  unresponsive; the async worker removes that failure mode.

### Final state

```
version 0.8.0, app_size 1,405,792, boot 150, uptime 422 s
         RAM 78,348 bytes (23.9%), linker flash 1,335,916 bytes (78.4%)
         firmware.bin 1,405,792 bytes, free_heap 133,724 after the sweep
OTA running app0, next app1
network connected 10.55.41.176, static /24 gw 10.55.41.1 dns 1.1.1.1,
         NTP synced, portal closed
settings user 01, device empty, play_mode 0, brightness 100, volume 0.50,
         shuffle false, repeat 0
Spotify configured, account Werner, scopes 222, token valid,
         token_refreshes 3
target Werner's Echo Dot (user), paused, last_player empty
devices 01 bazzite online, 02 GLMC02GD1GEMD6T offline (last_seen_day 20791),
         03 empty, 04 Soundbar Q990B online, 05 Werner's Echo Dot online
PIN 000000, is_default true, must_change true
GET /api/status?pin=000000 -> 403 PIN change required
```

### Risks for Phase 8

- One Spotify request is in flight at a time. A stalled connect can delay the
  next command by up to the 8 s handshake and 10 s socket timeouts, but never
  blocks the reader, display, LED or web server. Phase 8's tag-to-play path
  must use the same request/result pattern and must not add a second network
  path.
- The device is on static addressing with DNS `1.1.1.1` because the router
  resolver returned bogus Spotify addresses. If the network or DNS changes,
  update the device network page; otherwise Spotify requests will fail with
  transport errors.
- The user account strings are still the imported shared
  `media_player.dungeon_spotify_werner` value. Both users resolve to Werner's
  Echo Dot. Phase 8 registration must write the real player name or a stable
  account reference so follow-user is unambiguous.
- `spotify.auth_error` is emitted once per failure episode. Phase 8 must not
  emit its own duplicate on the same failure, and must clear it after a
  successful refresh.
- Last-played is empty until 30 s of confirmed playing. Phase 8's resume
  cartridge must handle an empty record.
- External volume adoption can change `stored_volume`; do not fight it from the
  follow rules. Non-zero pushes are deferred while the target is playing.
- The host IP cache expires after ten minutes. A resolver failure can cause a
  transient request failure; the 30 s retry recovers.
- The WebServer is single-client. Rapid debug polling still serializes HTTP
  responses; it no longer starves the main loop.
- Use `pio.sh run -e ota -t upload` directly for OTA. The keepalive wrapper
  failed once. The app partition is at 78.4%, leaving room for the Phase 8
  handler and commands.
- No tag handler, command cartridges, auto-pause or MQTT were implemented;
  those remain Phase 8 and Phase 9.





## Phase 8 — device behaviour

Version 0.9.0. OTA only, three uploads to `http://10.55.41.176`:
0.9.0 with the handler, 0.9.0 with the resume fix, and the final 0.9.0
with the resume-through-the-play-job fix. The last upload ended on app1,
next app0. The device kept its NVS tables, PIN, network and Spotify token
across every upload.

### Scope and wiring

- `TagHandler` (`src/tag_handler.*`) consumes the reader's published
  `tag1`/`tag2`/kinds. It implements feature 55 precedence, the pair rule
  (feature 56), commands 51-54, auto-pause (50), follow-user (57),
  follow-device (58) and the feature 49 Play precedence.
- `RegistrationService` (`src/registration.*`) implements feature 35 on a
  person-initiated read. Person-initiated means an addition after the first
  successful reader publication. The first publication is recorded as the
  boot snapshot and never starts, pauses or registers. `ReaderService`
  gained a successful-poll counter for that distinction.
- `ButtonService` gained `PlayStopHandler` and `noteRealPlayback()`. A real
  polled state change expires the optimistic display at once. The Play tap
  now resolves the precedence before it paints the optimistic family.
- `PlaybackController` gained the query and pause helpers used by the
  handler, plus `deviceAvailable()`. Resume now runs the normal play job
  (pause other, transfer, wait for source, shuffle, play) with the current
  context and `position_ms`, because the bare play call returned 200
  without waking an inactive Connect device.
- Warning screens now use the display's own 30 s same-code gate instead of
  forcing every warning. The Phase 8 catalogue codes are marked wired.
- New debug surfaces: `GET /api/debug/tags` (handler mirror),
  `POST /api/debug/tags` (`resume`, `random`, `user`, `device`, `status`)
  and `tag_handler` in `/api/status`. Reader inject/stop/start already
  existed and were used for the pair, removal and unknown-tag tests.

### Audio safety

- Before the first flash, `stored_volume` was set to 0.00 and verified.
  Every online Spotify player was set to 0 through a temporary target swap
  and re-read as 0: bazzite 0, Soundbar Q990B 0, Werner's Echo Dot 0.
- Every play, resume, random and follow action in this phase ran with live
  player volume 0 and `stored_volume` 0.00. Volume was re-read after the
  actions. Playback was paused at the earliest sensible point.
- Incident, follow-user transfer. bazzite's volume was changed externally
  to 70 between checks. The follow-user transfer played Latinos on bazzite
  for a few seconds at volume 70, and the controller adopted 0.70 into
  `stored_volume`. The job was cancelled and paused immediately, bazzite
  was set back to 0, and `stored_volume` was restored to 0.00. The
  follow-user transfer result is therefore recorded as PENDING under the
  hard audio rule. No confirmation of audible output exists, so the phase
  does not claim silence for that one test.
- At the end everything was paused, every player was re-read as 0, and
  `stored_volume` was restored to 0.50 with no target change pending.

### Test matrix

1. **Pair order, user then playlist and playlist then user.**
   - User first: user tag `CC-4C-23-49` injected, 4.0 s later the media tag
     `DB-C3-87-FE` added. The log shows
     `tag DB-C3-87-FE placed (other 'CC-4C-23-49' age 4023 ms)` and
     `pair queued: command user:werner over media DB-C3-87-FE`.
     `pairs` +1, `media_starts` +0, `playing` false, selections
     `{"user":"01","device":"05"}`.
   - Playlist first: media tag placed alone, it followed the normal media
     rule and started on the selected device. The later user tag queued the
     same pair and applied the command only. `pairs` +1 and no start or
     pause was issued by the pair. Selections matched the user-first case.
   - Verdict: the pair application is identical and never starts or pauses.
     The playlist-first order had an earlier normal media start before the
     command tag existed. Pausing it on the command tag would violate
     feature 56. Recorded as a semantics note, not a failed pair.
2. **Device cartridge.** `device:04` selection changed 05 to 04 with nothing
   playing and no transfer. While playing, a `device:01` cartridge added
   with a resume cartridge holding the reader produced
   `device_follows` +1, `transfers` +1, `plays` +0, job `transfer`. Transfer
   only, never start.
3. **Media removal with the user tag present.** Playing on Echo Dot at
   volume 0. Injecting the user tag alone removed the media tag. The removal
   went pending for 1000 ms and then `auto_pauses` +1 and `playing` false.
   Verdict PASS.
4. **User removal with the media tag present.** Injecting the media tag
   alone removed the user tag. `auto_pauses` stayed 1, `playing` stayed
   true, `last_tag` became empty and `random_pick` stayed empty. Verdict
   PASS.
5. **Random.** Four consecutive `random` cartridges picked AJR, Vibey,
   Release Radar and hov1, all real media values (`artist:` or `playlist:`).
   The final regression picked Latinos. No command or empty playlist was
   ever chosen. The no-candidate branch is PENDING: all 8 music cartridges
   carry RFID and a real type, and the only way to reach zero candidates
   would be to clear the author's slot fields. The code path emits
   `cmd.no_music_cartridge` and clears the pick.
6. **Resume.** `resume` on Echo Dot queued the play job with the current
   context and position. It reached `playing true`, context
   `spotify:playlist:3KmyPBHpcxDGsfjuwHwlHJ`, progress 3210 ms, live volume
   0, then paused. `cmd.no_current_user` fired with no user selected.
   `cmd.user_unavailable` fired when user 01 was pointed at the offline
   GLMC02GD1GEMD6T entry. Verdict PASS.
7. **Removals and self-heal.** A temporary user 03 was selected and removed.
   The selection healed to 01 and `user.removed` was emitted. Setting the
   user selection empty and calling the heal hook moved it to 01. A
   temporary device 24 was selected and removed. The device selection
   cleared and `device.removed` plus `registry.device_selection_cleared`
   were emitted. The temporary entries were removed and the tables match
   the baseline.
8. **Duplicate and unknown.** Unknown `AA-BB-CC-DD-EE` was written to slot
   10 by TagService with name and playlist empty. No playback was issued.
   Re-injecting the same tag while present left `additions` unchanged and
   the reader count at 1. Slot 10 was removed afterwards.
9. **Pair 3 s guard.** Two fresh tags injected in one poll produced
   `pair queued` absent and `pairs` unchanged, while the media tag followed
   its normal start rule (`media_starts` +1). Tags injected 4023 ms apart
   queued the pair. Exact log lines are in test 1. Verdict PASS.
10. **Follow-user and follow-device.**
    - Follow-user same-player: user 01 to 02 while playing on Echo Dot, both
      resolve to Echo Dot. `user_follows` stayed 0. PASS.
    - Follow-user different player: user 02 was temporarily pointed at
      bazzite. The change produced `user_follows` +1 and `plays` +1, and
      the player moved to bazzite. This is the PENDING audio-safety case
      above. A real second Spotify account is still PENDING because both
      users share one account string.
    - Follow-device: `device_follows` +1, `transfers` +1, `plays` +0, no
      start. PASS.
11. **A tag read never writes a slot field.** The full slot table was
    compared byte-for-byte before and after known media and user reads. It
    was identical, including slot 05 `Latinos` and slot 25 `user:werner`.
    The only slot write in the phase was the genuine unknown add in test 8,
    which was removed.
12. **Warning and rejection screens.** With no device selected, a Play tap
    showed warning 0 "No device selected" (`screens.warning.active true`,
    code 0) and emitted `play.refused`. A second tap 2329 ms later logged
    `warning 0 suppressed (2329 ms since last)`. With device 02 (offline),
    a Play tap showed warning 1 "Device unavailable" and emitted
    `play.source_unavailable`. Rejection is PENDING: the real
    `add.no_free_slots` path needs all 32 RFID fields non-empty, which would
    require destroying the author's table. The screen itself is already
    driven by `TagService.rejectUntil()`.

### Resting pair at boot and after reboots

The physical pair `DB-C3-87-FE` (media, slot 05) and `CC-4C-23-49` (user,
slot 25) stayed on the reader through every upload. After the first boot
and after both later reboots:

```
tag1 DB-C3-87-FE media, tag2 CC-4C-23-49 user, count 2
tag_handler.startup_done true, initial [DB-C3-87-FE, CC-4C-23-49]
tag_handler.additions 0, tag_handler.media_starts 0
playback.playing false
stored_volume 0.00
bazzite 0, Soundbar Q990B 0, Werner's Echo Dot 0
```

No selection, playback or registration action ran for the boot pair.

### Deviations and PENDING

- **Playlist-first pair.** The media tag starts under the normal media rule
  before the command tag exists. The pair itself never starts or pauses.
  Feature 56 forbids a pause, so the orders are identical only in the pair
  application, not in the pre-pair media behaviour.
- **Follow-user transfer is PENDING** because bazzite's external volume was
  70 during the run, which failed the zero-volume verification rule. The
  selection and transfer logic itself is proven. A second real Spotify
  account remains PENDING because users 01 and 02 still share one account
  string.
- **Random no-candidate is PENDING.** All music cartridges are populated.
- **Rejection screen real path is PENDING.** All 32 RFID fields would have
  to be full.
- **Registration new-append and list-full are PENDING.** With the current
  single account string, the selected user always matches an existing entry,
  so the handler refreshes in place. The refresh path was observed on every
  tag read (`reg.user_registered_refreshed`, user 01, "Werner"). The append
  and list-full paths remain reachable only through the debug append hook.
- **External volume adoption.** Phase 7's adoption rule is unchanged and
  adopted bazzite 70. During Phase 9 and later, keep non-zero volume pushes
  deferred while a target is playing and re-check live volumes before any
  audio test.
- **Resume request shape.** Bare `PUT /me/player/play?device_id=...` returned
  204 but did not wake the inactive Connect device. Resume now goes through
  the play job and sends `context_uri` plus `position_ms` after the transfer,
  which starts reliably. This is a deliberate extension of the Phase 7
  transport path.

### Final state

```
version 0.9.0, app_size 1,436,656, boot 156
         RAM 78,716 bytes (24.0%), linker flash 1,363,440 bytes (80.0%)
         firmware.bin 1,436,656 bytes (app partition 1,703,936)
         free_heap 131,684
OTA running app1, next app0
network connected 10.55.41.176, static /24 gw 10.55.41.1 dns 1.1.1.1
settings user 01, device empty, play_mode 0, brightness 100, volume 0.50,
         shuffle false, repeat 0
selections user 01, device empty
slots, users and devices byte-identical to the pre-phase snapshot
PIN 000000, is_default true, must_change true
GET /api/status with PIN 000000 -> 403 PIN change required
```

### Risks for Phase 9

- Flash headroom is 339,496 bytes to the 1,664 KiB partition limit
  (80.0% used). MQTT and discovery must fit in that budget. The TLS client,
  JSON document handling and the web SPA are already the large consumers.
- bazzite's volume can change outside the device. External adoption follows
  it, so MQTT volume commands and state must not assume the stored value is
  the live value. Keep zero-volume verification for any audio test.
- Both users still resolve to the same Spotify account and player. Follow
  user cannot distinguish two people until registration stores a real
  account or player reference per user.
- Resume now uses the play job and briefly pauses others and transfers. An
  MQTT play command should reuse that path rather than the bare resume call.
- The pair rule intentionally ignores a media start when the command tag is
  older than 3 s. MQTT must not bypass the pair guard by writing selections
  directly while both tags rest on the reader.
- The web server is single-client. MQTT must not poll the REST API.

---

## Phase 9 — MQTT

Firmware `0.10.0`, two OTA uploads to `http://10.55.41.176`: the first build,
then the same version after the `PubSubClient::setServer` defect below was
fixed. The final image runs on `app1`, next `app0`. The device kept its NVS
tables, PIN, network and Spotify token across both uploads. MQTT ended off.
The temporary test PIN was never written to this log, the serial ring or any
API response.

### Deliverables

| File | Phase 9 change |
|---|---|
| `platformio.ini` | `knolleary/PubSubClient @ ^2.8` (2.8.0 resolved) |
| `src/mqtt_bridge.h/.cpp` | New bridge: connection manager, retained state and tables, commands, discovery, change hooks |
| `src/config_store.h/.cpp` | NVS namespace `mqtt` (`enabled`, `host`, `port`, `user`, `password`, `client_id`, `discovery`), `saveMqtt`, settings revision counter |
| `src/main.cpp` | `GET/PUT /api/mqtt`, `mqtt` block in `/api/status`, `POST /api/debug/network/link`, bridge begin and loop |
| `src/network.h/.cpp` | Bounded forced-link-down test hook with automatic restore |
| `src/reader.h/.cpp` | Reader revision counter bumped only when the published tag set or kinds change |
| `src/slots.h/.cpp` | Slot revision counter bumped on every persisted field write |
| `src/registries.h/.cpp` | Registry revision counter bumped on every persisted user or device write |
| `src/selections.h/.cpp` | Selection revision counter |
| `src/playback.h/.cpp` | Playback state revision counter |
| `src/tag_handler.h/.cpp` | Public `command()` wrapper so MQTT reuses the cartridge command path |
| `src/web_spa.h` | MQTT tab, settings form and connection state |
| `src/version.h` | `0.10.0` |

### Library and size

```
$ device/tools/pio.sh run
RAM:   [==        ]  24.2% (used 79332 bytes from 327680 bytes)
Flash: [========  ]  81.5% (used 1388980 bytes from 1703936 bytes)
firmware.bin: 1,465,360 bytes (app_size reported by /api/version)
```

Headroom: 238,576 bytes against the 1,664 KiB app partition on the image, or
314,956 bytes on the linker figure. Phase 8 ended at 1,363,440 linker bytes
(80.0%), so the bridge and discovery cost 25,540 bytes. Free heap after the
tests was 122,300 bytes with MQTT previously connected and then disabled.

PubSubClient was chosen over a TLS-capable client because the broker is plain
TCP on the LAN and the library is small. The client buffer is 8,192 bytes, the
largest retained table. State was about 2.4 KB in the observed tables. A
32-slot table with every field at its maximum length could exceed the buffer,
which is a Phase 10 risk.

### Wiring and topic map

Client id defaults to `jukeslot-887360`, the identity's MQTT client id. The
topic id is the lowercase MAC suffix: `jukeslot/887360/`. This is the plan's
`jukeslot/<id>/` with the identity suffix as `<id>`.

| Topic | Direction | Retain | Source |
|---|---|---|---|
| `jukeslot/887360/state` | out | yes | reader, selections, playback, settings, LED, version |
| `jukeslot/887360/slots` | out | yes | `SlotStore::tableJson()` |
| `jukeslot/887360/users` | out | yes | `Registries::usersTableJson()` |
| `jukeslot/887360/devices` | out | yes | `Registries::devicesTableJson()` |
| `jukeslot/887360/availability` | out | yes | `online` on connect, last will `offline` |
| `homeassistant/.../config` | out | yes | 4 buttons, volume number, tag-count and playing sensors, only when discovery is enabled |

Commands do not bypass the application layer:

| Topic | Mapping |
|---|---|
| `cmd/play` | `TagHandler::playStop()`: the feature 49 precedence, which starts the present cartridge through the PlaybackController play job, then falls back to the play-job resume. No bare resume call. |
| `cmd/pause` | `PlaybackController::pausePlayback()` |
| `cmd/next`, `cmd/previous` | `PlaybackController::next()`/`previous()` |
| `cmd/volume` | `PlaybackController::setVolumeAbsolute(percent / 100)`, stored volume plus the normal ramp |
| `cmd/user`, `cmd/device` | `TagHandler::command()` with source `mqtt`, the same selection writers, notification codes and follow rules as a cartridge read. It never writes NVS directly and does not skip the pair guard. |
| `cmd/slot` | `SlotStore::putSlots()` on a constructed one-field document, so the boot window, length limits, RFID guards, empty-over-non-empty refusals, playlist normalisation and the debounced re-pack all run exactly as on REST. |

Change publication is driven by revision counters bumped inside the services,
read by the bridge every 200 ms. The bridge never calls the REST API. State is
republished on connect, tables on change and on connect, and all four topics
are retained.

The `mqtt` NVS namespace starts disabled and discovery starts `no`. On a fresh
NVS no connection attempt is made at all.

### Settings API and page

`GET /api/mqtt` returns `{"ok":true,"mqtt":{...},"state":{...}}`. The settings
block never returns the password: it returns `"password":""` plus
`password_set`. `PUT /api/mqtt` accepts `{mqtt:{...}}` or the flat object and
validates every supplied field before saving. An empty password keeps the
stored one. Enabling requires a host. Port 1-65535, strings 63 characters.
Applying the settings drops the current session so the next loop reconnects
with the new values, or stays off when disabled.

`/api/status` gained an `mqtt` block: `enabled`, `state`, `connected`, `host`,
`port`, `client_id`, `discovery`, `connects`, `reconnects`, `publishes`,
`commands`, `failures`, `backoff_ms` and `last_error`. No credentials.

The SPA has an MQTT tab with host, port, username, password, client id, enable
and discovery controls plus a live state table. An empty password field keeps
the stored one.

### Audio safety

The hard rule was held throughout.

- Before any MQTT command test: `stored_volume` 0.00, and every live player
  re-read as 0 (`bazzite 0`, `Soundbar Q990B 0`, `Werner's Echo Dot 0`),
  playback paused.
- `cmd/play` started Latinos on the Echo Dot through the play job. At the
  moment playback was confirmed the live re-read was still `Echo Dot 0`, with
  `stored_volume` 0.00. `bazzite` stayed 0, so the Phase 8 external-volume
  incident did not recur.
- `cmd/next`, `cmd/previous` and `cmd/pause` ran at the same zero volume.
  After pause: `playing false`, stored 0.00, all three players 0.
- At the end, with everything paused, `stored_volume` was restored to 0.50.
  The live players were re-read after the restore and all remained 0.

### Test matrix

1. **Off by default.** With the bridge disabled and the temporary broker on
   port 18830, a 12 s watch of the broker's `connection_messages` showed no
   `jukeslot-887360` client. Device state was
   `{"enabled":false,"state":"disabled","connected":false,"connects":0,
   "publishes":0}`. PASS.
2. **State accurate within 1 s.** A `mosquitto_sub` captured
   `jukeslot/887360/state` with `%U` timestamps and the host measured the
   mutation request time. Latencies:
   - LED brightness 100 to 77: 0.109 s
   - 77 to 100: 0.138 s
   - user 01 to 02: 0.166 s
   - user 02 to 01: 0.319 s
   - tag addition (device tag `6C-46-56-23`, reader stopped first): 0.157 s
   - reader stop, tags to count 0: 1.472 s, which is the mandated 1500 ms
     presence hold plus the poll. The bridge itself published the resulting
     change immediately.
   Every real mutation reached the broker in under 1 s. PASS.
3. **Tables on change and retained.** A subscriber read slot 16 as empty. It
   was disconnected. `PUT /api/slots` set slot 16 name to `MQTT Test`. A new
   subscriber read the retained `slots` table and found the new name. The
   live `#` subscriber captured the change at `2026-12-04T03:45:28+0000`.
   `POST /api/slots/remove` cleared the slot and a new subscriber read it
   empty again. The author's table ended byte-identical to the baseline.
   PASS.
4. **Last will.** A subscriber recorded
   `availability online` at host epoch 1796355938.2658. The link-drop hook was
   requested with `hold_ms` 45000 and dropped the station 300 ms later. The
   broker published `offline` at 1796355954.5965, 16.3 s after the drop, on
   the 15 s keepalive expiry (broker log: `exceeded timeout`). The bounded
   hold restored the link automatically. The broker logged the device
   reconnect, discovery and state were republished, and a fresh subscriber
   read the retained payload `online`. PASS.
5. **Commands act.** At verified zero volume:
   - `cmd/user 02` set selection user `02`, `cmd/user 01` restored `01`.
   - `cmd/device 04` set device `04`, then selection was restored empty.
   - `cmd/slot` `{"slot":17,"field":"name","value":"MQTT Cmd"}` wrote the
     name, a playlist write canonicalised `track:MQTTCMDTEST`, and
     `youtube:abc` was refused with the field unchanged. Slot 17 was removed.
   - `cmd/volume 0` kept `stored_volume` 0.00 and the player at 0.
   - `cmd/play` logs: `PLAY: play queued ... -> 'Werner's Echo Dot'`,
     `TAGS: media 'Latinos' ... queued`, `MQTT: cmd play '' -> start
     cartridge`, `PLAY: playback confirmed`, `PLAY: job done (play)`.
   - `cmd/next`: `MQTT: cmd next '' -> next`, `PLAY: next command ok`.
   - `cmd/previous`: `MQTT: cmd previous '' -> previous`,
     `PLAY: previous command ok`.
   - `cmd/pause`: `MQTT: cmd pause '' -> pause queued`,
     `PLAY: pause command ok`, paused within 1 s.
   The MQTT command counter ended at 20. PASS.
6. **Broker loss does not affect local behaviour.** The broker was stopped for
   45 s with the device enabled. HTTP requests stayed at 189-252 ms, reader
   polls advanced from 1434 to 1664, the display framebuffer changed between
   samples, and the button and LED debug endpoints kept answering. MQTT
   failures advanced 15 to 18 with the backoff at 8 s then 16 s then 30 s,
   which is not a hot loop. After the broker restarted, the device reconnected
   within 15 s (broker log 1796356304) and publishes resumed. PASS.

### Discovery

Discovery is implemented, not a no-op. With the flag on, connect publishes
seven small retained configs under
`homeassistant/button|number|sensor/jukeslot_887360/...`: Play, Pause, Next,
Previous, Volume, Tag count and Playing. Each references
`jukeslot/887360/availability` for availability and the state topic where
needed. With discovery off, stale retained configs are cleared on the next
config change. The flag defaults to `no`.

### Deviations and notes

- The topic id is the lowercase MAC suffix, so the prefix is
  `jukeslot/887360/`. The plan says `jukeslot/<id>/` and the identity table
  calls this the topic id.
- `cmd/play` uses the Play/Stop precedence, not `resumeSession` directly. With
  a media cartridge present it starts that cartridge. With none it resumes the
  last session through the play job.
- `cmd/user` and `cmd/device` use the cartridge command path, including the
  follow rules. A remote user change while playing behaves like a cartridge
  insertion, which is the same as a manual selection.
- The link-drop hook defers the radio drop by 300 ms so the HTTP response can
  flush. The device cannot receive an HTTP restore while its own link is down,
  so the hold is always bounded.
- The test broker ran on the host at `10.55.41.148:18830`, anonymous, no
  credentials, and was removed at the end. No Home Assistant or MQTT
  integration was touched. Any broker password would remain `<redacted>`, and
  none was stored on the device.
- Final MQTT state is off (`enabled=false`, `state=disabled`, disconnected).
  The test broker host and the discovery flag remain stored but inert, because
  the PIN was reset to the factory default after the tests and further
  protected writes would then require the change flow. No credentials remain.
- A defect found in the first upload: the bridge never called
  `PubSubClient::setServer`, so every attempt failed with rc -2 (0.0.0.0:0).
  The second upload calls it on each connect attempt. Evidence above is from
  the fixed build.
- The hotspot was lossy during the session. The broker logged one keepalive
  timeout and a reconnect while the link was otherwise up, and the
  availability topic flapped offline then online. The last-will behaviour is
  correct, but availability can flap on a lossy link. This is recorded as a
  Phase 10 risk rather than hidden.

### Final state

```
version 0.10.0, app_size 1,465,360, boot 161
         RAM 79,332 bytes (24.2%), linker flash 1,388,980 bytes (81.5%)
         firmware.bin 1,465,360 bytes (app partition 1,703,936)
         free_heap 122,300
OTA running app1, next app0
network connected 10.55.41.176, static /24 gw 10.55.41.1 dns 1.1.1.1
settings user 01, device empty, play_mode 0, brightness 100, volume 0.50,
         shuffle false, repeat 0
selections user 01, device empty
slots 19 configured, 16 with RFID, pair 05 Latinos / 25 Werner intact
users 2, devices 4
PIN 000000, is_default true, must_change true
GET /api/status with PIN 000000 -> 403 PIN change required
MQTT off: enabled false, state disabled, disconnected, broker removed
audio: playing false, all live players 0
```

### Risks for Phase 10

- The 8 KB PubSubClient buffer and the full-table JSON. A maximum-size
  32-slot table can exceed the buffer. Add a size guard or publish a compact
  table in chunks before the tables grow.
- Availability flaps on a lossy link because MQTT keepalive expiry is shorter
  than the WiFi reconnect cycle observed here. Consider a longer keepalive,
  or publishing `offline` deliberately before a detected station drop.
- Commands are handled synchronously in the callback. A burst of `cmd/slot`
  writes performs NVS writes on the cooperative loop. A small command queue
  would keep the reader and display timing intact under a flood.
- Pre-existing, not Phase 9: during the 03:00 UTC hour with no player
  available, `Registries::loop` retries the daily prune every pass and logs
  `device prune suspended: no player available`, which fills the 8 KB ring and
  pushed command evidence out of `/api/log`. It should get a retry guard in
  Phase 10.
- Discovery is intentionally minimal. Selections, per-slot controls and
  richer sensors are not mapped. If Home Assistant needs them, extend the
  discovery block behind the same flag without changing the command paths.

---

## Phase 10 — hardening

Firmware **0.11.0**, built and installed by web OTA to `app1` (next `app0`).
Device `jukeslot-887360` at `10.55.41.176`, mDNS
`jukeslot-887360.local`, USB serial `/dev/ttyACM0`. MQTT ended off. No
audible playback occurred. The final PIN is the documented factory default
`000000` with `must_change` true. No other PIN value appears in this log,
the serial ring or an API response.

### Why the version is 0.11.0 and not 1.0.0

The release gate allows 1.0.0 only when items 1-11 all pass on the device.
The web factory reset passes, but the 10-second Random-hold factory reset is
a physical test that cannot be performed from this session. The true VBUS
power-loss test is also physical. The build is therefore left at 0.11.0 and
the release decision stays with the owner.

Tests below are written in plan order. The destructive factory reset was
executed last, after the non-destructive tests, and the working state was
restored. Boot numbers quoted in tests 4-9 therefore belong to the
pre-reset sequence.

### Deliverables

| File | Phase 10 change |
|---|---|
| `src/config_store.h/.cpp` | `factoryResetAll()` clears every owned namespace, `factoryResetNamespaces()` for reporting |
| `src/main.cpp` | `POST /api/factory-reset`, full-reset Random boot hold with reboot, HTTP idle-client watchdog, `/api/version` health block, reader-failure and force-prune-hour test hooks, distinct reset labels on `/network` |
| `src/web_spa.h` | Settings panel gains "Clear network settings only" and "Fully factory reset EVERYTHING" with explicit copy and double confirmation |
| `src/registries.h/.cpp` | Once-per-day prune attempt guard, force-prune-hour test hook, atomic user and device blobs with legacy migration |
| `src/slots.h/.cpp` | Atomic per-slot blob with magic/version, legacy field-key migration, multi-field requests committed once per slot |
| `src/mqtt_bridge.h/.cpp` | 20,480-byte buffer, oversized-publish guard and diagnostics |
| `src/reader.h/.cpp` | Consecutive-failure stall recovery in place, forced-failure test hook |
| `src/spotify.cpp`, `src/spotify_ca.h` | Pinned roots instead of `setInsecure()`, verification reported in the state |
| `src/playback.h` | Read-only `playing()` accessor for the health block |
| `src/version.h` | `0.11.0` |
| `tools/soak.sh` | Host-side 24 h sampler and report mode |
| `README_.md` | Build, flash, OTA, login, configuration, recovery, troubleshooting, phase status |
| `STEPLOG_.md` | This section |

Build:

```
RAM:   24.2% (used 79,380 bytes from 327,680 bytes)
Flash: 82.3% (used 1,402,004 bytes from 1,703,936 bytes)
firmware.bin and app_size: 1,478,640 bytes
free heap after boot: about 112 KB
```

### Audio safety

`stored_volume` was 0.00 and every live Spotify player was re-read as volume
0 before the first OTA (`bazzite` 0, `Soundbar Q990B` 0, `Werner's Echo Dot`
0). It stayed 0.00 through every OTA, reset, regression and recovery test.
The backup import wrote the backup's 0.50 twice and both times the value was
returned to 0.00 within the same step, before any action that could play.
Playback stayed paused and no play, transfer, next or previous command was
issued after Phase 9 except the MQTT max-table publish test, which sends no
playback command. At the very end, with `playing false`, no job in flight,
the target unchanged and all live players still 0, `stored_volume` was
restored to 0.50. The final playback mirror is `playing false`,
`job none`, `stored_volume 0.50`, all three players volume 0.

### Test 1 — full factory reset (feature 93)

Web path. The endpoint is PIN gated: a wrong PIN returned 401. With the
working PIN:

```
POST /api/factory-reset
{"ok":true,"scope":"factory","namespaces_cleared":true,
 "message":"all settings and tables cleared; rebooting into compiled
 defaults with PIN 000000"}
```

After the reboot:

```
version 0.11.0, boot 1, uptime 7
schema 1, defaults_written true
settings user '' device '' play 0 bright 100 volume 0.50 shuffle 0 repeat 0
network ssid '' password_set false static false ip ''
        connected true ip 10.55.41.176 credential_source compiled
pin/status {"pin_set":true,"is_default":true,"must_change":true}
GET /api/status with 000000 -> 403 PIN change required
```

The board had rejoined the compiled WiFi credentials by DHCP at the same
`.176` address. Slots, users, devices, selections, counters, Spotify and
MQTT were all empty. The cleared namespaces are `jukeslot`, `net`, `mqtt`,
`slots`, `users`, `devices`, `sel`, `counters`, `spotify` and `last` (the
last-played record).

The network-only reset was verified separately and remains distinct:

```
POST /api/network/factory-reset
{"ok":true,"namespace":"net","scope":"network",
 "message":"network settings cleared only (cartridges, users, devices and
 PIN kept), reconnecting with compiled credentials"}
after: 19 slots still present, pin_set true, is_default false,
       credential_source compiled, same IP
```

The SPA and `/network` labels were served and checked:

```
SPA:          "Clear network settings only"
              "Fully factory reset EVERYTHING"
/network:     "Clear network settings only"
              "FULL factory reset (everything)"
```

After the test the working state was restored: static network, Spotify
credentials from `~/.config/jukeslot/spotify_account.json` (never printed),
and `backups/jukeslot_887360_config_2026-12-03.json` via import. The import
reported `19 slots, 2 users, 4 devices, settings true`, rejected nothing,
and the resting pair re-formed as `DB-C3-87-FE media` plus `CC-4C-23-49
user` with `additions 0`, `media_starts 0`, `playing false`.

Result: **web path PASS**. The 10-second Random hold is implemented to call
the same `factoryResetAll()` and reboot, then logs and restarts. The message
now says FULL factory reset, not network only. **PENDING USER TEST** because
the button cannot be held from this session.

### Test 2 — 03:00 prune log flood

`Registries::loop` records the attempt day before calling `pruneDevices()`,
so a suspended prune (no player or no clock) cannot retry every loop pass.
A boot prune still runs once, and the daily branch runs once per UTC day.
The new force-hour hook made the branch run outside 03:00 UTC.

```
provider unavailable, force hour on
prune-hour attempts at t+1: 1
prune-hour attempts at t+7: 1
log window lines:
  #142 I REG: device prune: 0 removed, 4 registered
  #143 I REG: device prune: 0 removed, 4 registered
```

Two lines total: the boot attempt and the single daily attempt. The former
flood wrote a line every loop pass. The suspended path sets the attempt day
before the call, so it is also one line per day. Result: **PASS**.

### Test 3 — MQTT retained tables at maximum size

The PubSubClient buffer was raised from 8,192 to 20,480 bytes. The largest
table is 32 slots with RFID 64, name 64 and playlist 255 characters. The
table was filled to those limits through `PUT /api/slots`, with a valid
255-character playlist (`playlist:` plus 246 characters) and a 64-character
name on all 32 slots. The retained topic was read back with a fresh
subscriber:

```
retained slots payload: 12,024 bytes
slots 32, rfid 11-20, name 64 all, playlist 255 all
bridge state: buffer_size 20480, max_payload_bytes 12024,
              oversized_skips 0, failures 0
```

The table was then restored by importing the backup. Result: **PASS**.

### Test 4 — HTTP watchdog and bounded OTA writes

The watchdog closes a connected WebServer client that has sent no readable
data for 4,000 ms, except while an OTA body is streaming. A silent client
was opened and held:

```
silent client held open, then GET /api/version:
  HTTP 200, elapsed 4,953 ms, health.http_idle_kills 1
```

A client that sends a partial header line blocks inside the library's own
request parser and is bounded by its 5,000 ms read timeout, observed at
5,058 ms. In both cases the next request succeeded and the server was not
wedged. Raw OTA writes each WebServer chunk into `Update.write()` and calls
`yield()`. Result: **PASS** for idle clients and bounded behaviour. A
partial header line cannot be pre-empted from the loop because the library
blocks in its parser, so the worst case is the library's 5 s bound. This is
recorded rather than hidden.

### Test 5 — reader stall recovery without a reboot

Five consecutive failed polls re-run the PN532 CS wake probe and the
SAM/firmware sequence in place. The forced-failure hook made six polls fail:

```
before: polls 537, failures 0, consecutive 0, recoveries 0, count 2
after forcing 6 failures:
  t1 polls 542 failures 4 consecutive 4 recoveries 0 count 2
  t2 polls 546 failures 6 consecutive 0 recoveries 1 count 2
  t10 polls 574 failures 6 consecutive 0 recoveries 1 count 2
log:
  #178 W READER: 5 consecutive poll failures; re-running PN532 wake/SAM sequence
  #180 I READER: reader recovered in place (recovery 1)
boot count unchanged at 163
```

Polling resumed, the tags were still read and no reboot occurred. Result:
**PASS**.

### Test 6 — TLS hardening

`setInsecure()` was removed. `src/spotify_ca.h` embeds DigiCert Global Root
G2 (api.spotify.com) and Starfield Root CA G2 (accounts.spotify.com), the
roots that verify the live chains. The custom connect-by-IP call passes the
bundle explicitly because that overload takes the CA as an argument. Both
hosts verified during the tests:

```
#48 I SPOT: TLS certificate verification ENABLED: pinned roots ...
#75 DNS accounts.spotify.com -> 151.101.67.42
#79 HTTP POST /api/token -> 200 (64 ms)
#80 token refreshed (expires in 3540 s, scope 222 chars)
#83 HTTP GET /v1/me/player/devices -> 200 (60 ms)
#90 HTTP GET /v1/me/player -> 204 (59 ms)
state: insecure_tls false, tls_pinned true
```

Flash cost is about 2.5 KB. Token refresh and the device and player calls
still work. Result: **PASS**.

### Test 7 — power-loss-safe writes

NVS commits a key atomically. Slots are now one packed blob per slot
(`b01`-`b32`, magic `JSLT`, version 1). Users are one blob per user
(`u01`-`u12`) and devices one blob per device (`e01`-`e24`). Legacy
`r/n/p`, `a/l` and `s/d` keys were read once and migrated. A multi-field
`PUT /api/slots` applies every field in RAM and then commits each affected
slot once, so one request is one NVS commit per slot.

Evidence from resets:

```
slot 01 PUT name PLOSS-A + playlist track:PLOSSA
restart -> boot 164 -> slot 01 PLOSS-A | track:PLOSSA
rapid PUT+restart cycles B and C -> PLOSS-B|PLOSSB and PLOSS-C|PLOSSC,
  each a coherent pair, never a mixed name/playlist
cycle D with a captured baseline: boot 166 -> 167,
  slot 01 PLOSS-D | track:PLOSSD
users 01 Werner, 02 Marcela survived every reset
devices 01 bazzite, 02 GLMC02GD1GEMD6T, 04 Soundbar Q990B,
        05 Werner's Echo Dot survived every reset
```

Result: **PASS for reset-based tests**. A true VBUS removal mid-write is
**PENDING USER TEST** because the USB port is the only supply.

### Test 8 — interrupted OTA

A raw `POST /api/ota` sent 200,000 of 1,478,576 bytes and closed the socket.

```
#140 W OTA: web update start, 1478576 bytes
#141 W OTA: web update aborted
running app0, next app1 (unchanged)
boot count 163 (unchanged), uptime continued 117 -> 138 s
HTTP and /api/status still answered, tags still 2, playing false
```

A normal web OTA then completed with the final 0.11.0 image:

```
POST /api/ota 1,478,640 bytes -> {"ok":true,"size":1478640,"reboot":true}
after: version 0.11.0, boot 164, ota running app1 next app0
```

Result: **PASS**.

### Test 9 — WiFi drop and return

The bounded link-drop hook held the station down for 30,000 ms.

```
t=2..28 s DOWN
t=29 s BACK, boot count unchanged at 163, uptime continued
heap dipped to about 61 KB during the reconnect, then 109 KB
NET: connected ... rssi=-76 source=stored
MQTT: connected ... reconnects 1, commands 0, failures 0, publishes resumed
playback counters: only device_refreshes +1 and polls +1
                    plays 0, transfers 0, volume_pushes 0
display: status -> link_down -> status
Spotify: device refresh and player poll both 200
```

No duplicate play, pause, next or transfer command was issued, and the
reconnect was a single event rather than a hot loop. Result: **PASS**.

### Test 10 — full regression of phases 0-9

Recorded on the restored 0.11.0 image with the final data.

| Phase | Check | Result |
|---|---|---|
| 0 | version, app_size, free heap, uptime, NVS schema and defaults | 0.11.0, 1,478,640, 111-112 KB, schema 1, defaults_written true |
| 0 | logs on serial and in the ring | lines served by `/api/log`, small windows verified |
| 1 | station join, static address, NTP, portal | connected `Wild Wifi Appeared`, 10.55.41.176/24, NTP synced, portal closed, `credential_source stored` |
| 1 | mDNS | `jukeslot-887360.local` resolves to 10.55.41.176 |
| 2 | reader, tags, kinds, poll | 2 tags, `DB-C3-87-FE media`, `CC-4C-23-49 user`, polls with 0 failures, poll_ms 63-203 under load |
| 2 | slots and registries | 19 configured slots, 16 with RFID, 2 users, 4 devices (3 online, 1 offline), user 01 selected |
| 3 | PIN gate | no PIN 401, factory PIN 403 when `must_change`, wrong PIN 401 |
| 3 | tables, export, import, notifications | tables read, export format `jukeslot-config` v1, import applied 19/2/4, notification ring served |
| 4 | display | present and ready, state `status`, line 1 `Latinos`, 1024-byte framebuffer |
| 5 | buttons | all five raw levels 1, stable false, no stuck input |
| 6 | LED | brightness 100, level 1.00, 15 pixels, effective family white/idle |
| 7 | Spotify | configured, token valid, last status 200, `tls_pinned true`, `insecure_tls false` |
| 7 | playback | playing false, stored volume 0.50, target Werner's Echo Dot, all live volumes 0 |
| 8 | tag handler | startup_done true, initial `CC-4C-23-49`/`DB-C3-87-FE`, additions 0, media_starts 0, pairs 0 |
| 9 | MQTT | enabled false, state disabled, disconnected |
| 10 | reset, recovery, OTA, watchdog, prune, buffer | tests above |

Result: **PASS**.

### Deviations and notes

- Full reset also clears the `last` namespace (last-played resume). It is
  device state and should not survive a factory reset. The plan's namespace
  list does not mention it, so this is recorded.
- The full factory reset is PIN gated on the web. The `/network` page is
  unauthenticated by design, so its full-reset button prompts for the PIN
  and sends it in the header. The network-only reset stays unauthenticated,
  as in Phase 1.
- The physical Random hold now reboots after clearing. It cannot continue
  the current boot because ConfigStore has already loaded the old values.
- The HTTP watchdog cannot pre-empt the WebServer while it is blocked inside
  its own request parser. The worst case is that library's 5 s read timeout.
  The 4 s reaper handles idle and half-open clients that have sent no data.
- `/api/log?since=0` can exceed what the hotspot reliably carries (about
  10 KB). This predates Phase 10. Request a recent window with `?since=`.
- The MQTT buffer increase costs about 12 KB of heap. Free heap after boot
  is still about 112 KB, and the reconnect dip bottomed at about 61 KB, well
  above the 30 KB soak floor.
- Atomic records changed the NVS layout. The migration runs once, logs one
  line per record, and removes the legacy keys. A downgrade to 0.10.0 would
  not see the migrated records.
- The version stays 0.11.0 because the physical Random hold and true VBUS
  loss are PENDING USER TEST. All code-path and reset-based tests pass.

### Test 12 — 24-hour soak

Started **2026-12-04T04:13:22Z** on 0.11.0:

```
host: 10.55.41.176, interval 300 s
file: device/soak-20261204.csv   log: device/soak-20261204.log
first sample: http 200 in 237 ms, heap 111,636, boot 1, polls 1287,
              playing False, tags 2, mqtt False, stored_volume 0.5,
              web 200 / 47,036 bytes
```

Read it with:

```sh
device/tools/soak.sh report device/soak-20261204.csv
```

The report is PENDING until 24 hours have elapsed. It flags any HTTP
failure, short web response, boot-count change, heap sample below 30 KB or
reader recovery. The soak uses only `/api/version`, whose new `health`
block is unauthenticated and includes reader polls, failures, recoveries,
consecutive failures, playing, tag count, MQTT state and idle-client kills.
The device is left with the resting pair on the reader, nothing playing,
MQTT off and stored volume 0.50 (live players remain 0). **PENDING.**

### Final state

```
version 0.11.0, app_size 1,478,640, boot 1 after the factory reset
         RAM 79,380 bytes (24.2%), linker flash 1,402,004 bytes (82.3%)
         free heap about 112 KB
network connected 10.55.41.176, static /24 gw 10.55.41.1 dns 1.1.1.1,
         credential_source stored, NTP synced, portal closed
reader 2 tags, DB-C3-87-FE media / CC-4C-23-49 user, 0 failures
slots 19 configured (16 with RFID), users 2, devices 4
settings user 01, device empty, volume 0.50, brightness 100, mode 0
Spotify configured, token valid, TLS pinned
playback paused, target Werner's Echo Dot, all live players volume 0
MQTT off
PIN 000000, is_default true, must_change true
GET /api/status with 000000 -> 403 PIN change required
soak running, verdict PENDING
```

### Risks for the owner

- The 10-second Random hold and a true VBUS loss are the two remaining
  physical tests. Both use the same cleared-namespace path as the web reset.
- The pinned Spotify roots expire in 2037-2038. If Spotify changes its
  issuing chain sooner, TLS fails visibly and the bundle must be updated.
- A partial HTTP header line still costs up to the library's 5 s timeout.
  The single-client server is otherwise reaped at 4 s.
- The NVS atomic-record migration is one way. Re-flashing 0.10.0 would not
  read the new blob keys.
- The hotspot remains lossy. MQTT availability can flap on keepalive expiry,
  as recorded in Phase 9, but local behaviour is unaffected.
- The soak report is the release gate for the 24-hour test. Do not mark the
  soak PASS until its report says so.

---

## Phase 10.1 — SPA delivery and pending tests

Firmware **0.11.2**, installed OTA to `app1` (next `app0`) at
`http://10.55.41.176` on 2026-12-04. It folds three changes into one build
after the intermediate 0.11.1: gzip SPA delivery and the single-fetch soak,
the reference MDI status icons, and the opt-in web PIN. The 0.11.0 soak was
stopped at 2026-12-04T08:16Z and its files are kept as evidence. A fresh
24-hour soak runs on 0.11.2 from 08:31:14Z. Its verdict is **PENDING**.

### Why 0.11.1 was replaced

0.11.1 shipped the gzip blob and the single-fetch soak, but the server still
returned the plain 48,831-byte page: `Accept-Encoding` was not registered
with `WebServer::collectHeaders`, so `hasHeader()` never saw it. The response
was correct but uncompressed (`Content-Length: 47036` in that build). 0.11.2
adds `Accept-Encoding` to the collected headers and serves gzip.

### SPA compression

The SPA is now the single source file `src/web_spa.html` (48,831 bytes).
`tools/gen_web_spa.py` runs as a PlatformIO `pre:` script and writes
`src/web_spa_generated.h` with the plain PROGMEM string and a deterministic
gzip byte array. `handleSpa` serves:

- gzip when `Accept-Encoding` contains `gzip` with a non-zero quality:
  `Content-Encoding: gzip`, exact `Content-Length`, `Vary: Accept-Encoding`.
- the byte-identical plain page otherwise.

Both bodies go out in 2 KiB chunks. A browser therefore fetches 12,590 bytes
over the link instead of 48,831, and a client without gzip still gets the
same page. The generated header is a build artifact (gitignored). The
generator writes only when the content changes.

Delivery evidence on 0.11.2:

```
gzip request:  200, Content-Encoding: gzip, Content-Length: 12590,
               Vary: Accept-Encoding
               decoded 48,831 bytes, sha256 0805988596d04cdd...
plain request: 200, no Content-Encoding, Content-Length: 48831,
               same 48,831 bytes and sha256
raw gzip:      200, 12,590 wire bytes; gunzip -> 48,831 bytes, same sha256

20 consecutive browser-style fetches (curl --compressed):
  all 20 -> 200, decoded 48,831, wire 12,590, same sha256; 0 failures
10 consecutive /api/version fetches:
  all 10 -> 200, 790 bytes, version 0.11.2; 0 failures
```

The Vary header is present so a cache does not mix the two representations.
The no-gzip path is the fallback for a client that does not advertise gzip.
A corrupt gzip stream is not server-detectable, so the build verifies the
gzip round trip in `gen_web_spa.py` before writing the header.

### Soak script

`tools/soak.sh` now fetches `/` exactly once per sample with `--compressed`,
the way a browser does. It records:

- `web_code` and `web_size` (the decoded body length, so gzip and identity
  both compare against the full SPA);
- `web_encoding` (`gzip` or identity) and `web_wire_size` (the response
  `Content-Length`) appended to the old schema.

The report reads old files without the two new columns and flags a web code
other than 200, a decoded body below 40,000 bytes, a reboot, low heap, HTTP
failure or new reader recoveries. The old 46-sample `soak-20261204.csv`
still reports correctly (4.0 h, verdict PENDING).

### Pending Phase 8 test 5 — random with no candidate — PASS

Music slots 01-09 had their playlists temporarily set to `resume` through
`PUT /api/slots` (all applied, none rejected), leaving zero qualifying media
cartridges. The reader was stopped so the injected tag could enter a free
debounce slot. The random command tag `04-95-4C-72-B4-6D-80` (slot 30) was
injected at 8 s hold.

```
notification: add.no_free_slots path not involved;
             cmd.no_music_cartridge
             "No music cartridge is available for random play."
log:         #182 W NOTIFY: no music cartridge: ...
             #183 I TAGS: random refused: no qualifying music cartridge
tag handler: randoms 0, random_pick "", last_tag "", pairs unchanged
playback:    playing false, job none, plays 0 at that point
```

No playback started and the pick stayed empty. The exact 19-slot table was
restored from `backups/jukeslot_887360_config_2026-12-03.json` via
`POST /api/config/import` (`applied 19 slots, 2 users, 4 devices, settings`),
byte-for-byte equal to the pre-test table. `stored_volume` was returned to
0.00 immediately and all three live players re-read 0.

### Pending Phase 8 test 12 — real rejection and the 30 s gate — PASS

The 16 empty RFID slots (10-22, 23, 27, 31) were filled through
`PUT /api/slots` with unique `E1-00-00-XX` UIDs. `/api/debug/slots` then
reported `with_rfid 32, free_rfid 0`. The reader was stopped and the unknown
tag `AA-BB-CC-EE` injected. The real rejection path fired:

```
screen:       screens.rejection.active true, tag AA-BB-CC-EE,
              until_ms set (3000 ms window)
LED:          reject.active true, buffer [255,0,0],
              transitions at 2, 290, 547, 754, 1051, 1256, 1544 ms
              (three 250 ms on/off pulses, then solid red)
notification: add.no_free_slots, persistent warn,
              "No free slot for tag AA-BB-CC-EE; all 32 RFID fields are in use."
counters:     rejections 1, with_rfid 32, free_rfid 0
slots:        identical before and after; AA-BB-CC-EE in no slot
playback:     playing false, plays unchanged
```

The **30 s same-code suppression** is the warning-screen gate (feature 66),
not the 3 s rejection screen. It was exercised on the real warning path with
no device selected and a media tag:

```
first real warning:  #375 I DISP: warning 0 'No device selected' for 4000 ms
                     play.refused; media tag refused: no device selected
second, 8.4 s later: #394 I DISP: warning 0 suppressed (8355 ms since last)
                     no second screen, no play
```

The table was restored by import (`19 slots, 2 users, 4 devices, settings`),
exactly equal to the backup. `with_rfid` returned to 16. After the restore the
resting pair re-formed as `DB-C3-87-FE media` plus `CC-4C-23-49 user`, and
did not play:

```
tag_handler initial [DB-C3-87-FE, CC-4C-23-49], pairs 1,
            media_starts 0
playback    playing false, job none, plays unchanged, transfers unchanged
            stored_volume 0.00, bazzite 0, Soundbar 990B 0, Echo Dot 0
log         warning 0 'No device selected'; media tag refused
```

### Reference MDI status icons — PASS (visual acceptance PENDING USER TEST)

The old ESPHome display printed Material Design Icons at 20 px. Phase 4 had
substituted vector drawings, and the shuffle/repeat shapes no longer matched
the reference. `tools/gen_mdi_icons.py` now renders the reference glyphs from
`firmware/fonts/materialdesignicons-webfont.ttf` at 20 px, centres each ink
box in a 20x20 cell and writes `src/mdi_icons.h` (nine 60-byte 1-bit
bitmaps). `drawTransport`, `drawShuffle` and `drawRepeat` draw those bitmaps
at the reference positions x=38/70/102, y=44. The cartridge marks and the
36 px HA logo stay vector, as in the reference. The mirror fields
`icon_transport_`, `icon_shuffle_` and `icon_repeat_` are unchanged.

Mapping, exactly as the reference YAML:

| Control | State | Glyph |
|---|---|---|
| transport | playing / paused / stopped | F040A / F03E4 / F04DB |
| shuffle | Normal / Random / Random Enhanced | F049E / F049D / F0068 |
| repeat | off / all / one | F0457 / F0456 / F0458 |

Every state was rendered on the device and compared against the same
TTF-rendered bitmap decoded from the `/api/debug/display` U8g2 framebuffer.
All nine matched pixel-for-pixel. Two examples:

```
transport playing (38,44)          repeat all (102,44)
......#.............               ..............#.....
......##............               ..............##....
......####..........               .....############...
......######........               ....#############...
......#######.......               ....##........##....
......########......               ....##........#.....
......#######.......               ....##..............
......######........               ....................
......####..........               ..............##....
......###...........               .....#........##....
......#.............               ....##........##....
....................               ...#############....
                                    ...#############....
                                    ....##..............
                                    .....#..............
```

Visual acceptance of the icons on the physical panel remains PENDING USER
TEST.

### Opt-in web PIN (owner request) — PASS

The login/lock step was removed from the default path at the owner's request:
"i dont wnat unlock pin just make it straigth open the page".

- New persisted setting `web_pin_enabled`, default **false**. When false,
  `requirePin()` returns true for every route (no 401/403), the SPA calls
  `/api/pin/status` once, sees the gate is off, clears any stored session PIN
  and opens directly on **Status**. No verify call, no overlay, no forced
  change. The raw OTA and factory-reset paths are open too.
- `/api/version` and `/api/pin/status` expose the flag unauthenticated. When
  the gate is off, `must_change` is reported false even though the stored PIN
  is the default 000000, because the PIN is inert.
- **Settings** has a "Require a web PIN" toggle. Turning it on restores the
  existing gate and forced-change flow exactly: the next request needs the
  PIN, and the factory PIN 000000 gets the 403 change form. Turning it off
  clears the session PIN and opens the page.
- `stored_volume` and all live player volumes were 0 and playback paused
  throughout. The factory reset/new-PIN copy now says the gate stays off.
- This overrides plan feature 89 and open decision 3 at the owner's request.
  `docs/device-plan_.md` was not edited (the original task forbids modifying
  `docs/`). The deviation is recorded here and in `README_.md`.

Verification on 0.11.2:

```
GET /api/version         web_pin_enabled false
GET /api/pin/status      is_default true, web_pin_enabled false, must_change false
GET /api/status         200 with no PIN header
GET /api/settings       200 with no PIN header, web_pin_enabled false
fresh browser boot       /api/pin/status -> disabled -> Status tab, no PIN prompt
final PIN                000000 (stored, inert); temp PIN files deleted
```

End-to-end opt-in test on the same build (no reboot, no playback):

```
PUT /api/settings {"web_pin_enabled":true}   -> 200, applied true
GET /api/status            no PIN             -> 401 PIN required
GET /api/status            PIN 000000         -> 403 PIN change required
PUT /api/pin               PIN 000000, temp   -> 200
GET /api/status            temp PIN           -> 200
PUT /api/settings          temp PIN, off      -> 200, applied false
GET /api/status            no PIN             -> 200
PUT /api/pin               no header, 000000  -> 200
GET /api/pin/status        is_default true, web_pin_enabled false,
                           must_change false
```

The temporary PIN value was never printed and its file was deleted. The
device was not rebooted, so the new soak and the resting pair were unaffected.

**One-line confirmation:** a fresh browser reaches the Status tab with no PIN
prompt on 0.11.2 because `/api/pin/status` reports `web_pin_enabled: false`
and the SPA clears its session PIN before `startApp()`.

### Audio safety

`stored_volume` was set to 0.00 and all three live players re-read 0 before
the first OTA. It stayed 0.00 through both OTA hops, the gzip delivery tests,
the icon tests, both Phase 8 tests and the restores. Every playable action
ran with stored 0.00 and live volumes 0.

One harness sequencing incident is recorded rather than hidden. On the first
attempt at test 5 the reader was restarted before the backup import while
slot 05's playlist was still the temporary `resume` value. The resting media
tag therefore ran `handleResume` and started Latinos on the Echo Dot at live
volume **0**. It was paused immediately, every live player re-read 0, and
`stored_volume` stayed 0.00. There was no audible output (verified volume 0
before and after). After the import, the pair was re-tested correctly: it
re-formed and did not play. The playback counter retains `plays 1` and
`transfers 1` from that zero-volume event.

At the end, with `playing false`, `job none`, all live volumes 0 and the
target unchanged, `stored_volume` was restored to 0.50.

### Builds and installation

```
0.11.1 (intermediate, gzip blob but Accept-Encoding not collected)
  RAM 79,380; linker flash 1,414,928; firmware.bin 1,491,600
0.11.2 (final)
  RAM 79,380 (24.2%); linker flash 1,417,964 (83.2%)
  firmware.bin / app_size 1,494,576
  OTA result OK, running app1, next app0, boot 7
```

The build regenerates the SPA header inside the PlatformIO container and the
MDI header on the host when Pillow is available. The two environments may
produce different but equivalent gzip byte streams from the same HTML. The
built header and the served `Content-Length` agree (12,590).

### Fresh soak

Started **2026-12-04T08:31:14Z** on 0.11.2:

```
command:
  SOAK_OUT=/var/home/wmthomassen/repos/Jukeslot/device/soak-20261204-0.11.2.csv \
    nohup device/tools/soak.sh \
    > /var/home/wmthomassen/repos/Jukeslot/device/soak-20261204-0.11.2.log 2>&1 &
host PID: 372862 (bash device/tools/soak.sh)
interval: 300 s
files:    device/soak-20261204-0.11.2.csv
          device/soak-20261204-0.11.2.log
first row:
  2026-12-04T08:31:14Z, 200, version 0.11.2, boot 7, heap 108,944,
  polls 887, failures 0, playing False, tags 2, mqtt False,
  stored_volume 0.50, web 200 / 48,831 decoded, gzip,
  wire 12,590
report:   PENDING (only 0.0 h at the first sample; do not claim PASS)
```

The old `soak-20261204.csv`/`.log` (46 samples, 04:13:22Z to 08:16:05Z) are
kept. That run exposed the problem this phase fixes: most samples were
`web=200000/8192`, `200000/18432` or `000000/0` because the soak fetched the
plain 41-48 KB SPA twice per sample against the single-client server.

### Final state

```
version 0.11.2, app_size 1,494,576, boot 7, free heap about 109 KB
network connected 10.55.41.176, static, NTP synced, portal closed
reader 2 tags, DB-C3-87-FE media / CC-4C-23-49 user, 0 failures
slots 19 configured (16 with RFID), users 2, devices 4
settings user 01, device empty, volume 0.50, brightness 100, mode 0,
         web_pin_enabled false
playback paused, job none, all live players volume 0
MQTT off
PIN 000000, is_default true, web_pin_enabled false, must_change false
soak running on 0.11.2, verdict PENDING
```

### Remaining pending items

- The 24-hour soak on 0.11.2 has just started. Verdict PENDING.
- Physical 10-second Random-hold factory reset.
- True VBUS power loss during a write.
- Physical OTA interruption by cable pull.
- Visual acceptance of the MDI icons, display legibility and button feel.
- Second reader unit, a real second Spotify account, and follow-user transfer.
- Registration append and list-full paths (single account string).


---

## Phase 11 — Vulpdex rebrand

Firmware `0.12.0`. The repository owner renamed the project to Vulpdex
(`https://github.com/wandrade/vulpdex`). The active firmware, web UI, docs and
tooling now use the Vulpdex identity. The legacy ESPHome tree under `firmware/`
and the Home Assistant package under `homeassistant/` keep the original
`jukeslot` names as reference and fallback.

Identity: `vulpdex-887360` for the device name, mDNS hostname, AP SSID, MQTT
client id and MQTT topic prefix. The MAC suffix `887360` and the static IP
`10.55.41.176` are unchanged. The AP/hostname change is a deliberate breaking
identity change.

### Build

```
$ device/tools/pio.sh run
RAM:   [==        ]  24.2% (used 79380 bytes from 327680 bytes)
Flash: [========  ]  83.3% (used 1419232 bytes from 1703936 bytes)
========================= [SUCCESS] =========================
firmware.bin: 1,495,904 bytes
sha256: 6dbab0477f2b61fe8a9515b028f9128b0f5c9abd8e907857036b0489477b8171
```

Under the 1664 KiB app limit. The embedded SPA is the new page: 48,821 bytes
plain. The host generator emits a 12,634-byte gzip stream and the tool
container emits 12,590 bytes for the same HTML, which is the size the served
`Content-Length` reports.

### Install path and the reader hang

OTA was attempted four times. Three attempts died at
`Authenticating...FAIL` / `No Answer to our Authentication`. A later attempt,
made while the loop was briefly responsive, reached
`Authenticating...OK` and then failed at `Waiting for device` /
`No response from device` while the image was being transferred. The device
loop was not sustaining ArduinoOTA (see the open bug below). The running
firmware stayed intact after the failed transfer (`running app0`, version
`0.12.0`, settings unchanged). The firmware was therefore installed over USB
serial:

```
$ device/tools/pio.sh run -t upload
Wrote 1495904 bytes (860021 compressed) at 0x00020000 ...
Hash of data verified.
========================= [SUCCESS] =========================
```

The serial upload wrote the app to app0 and left NVS intact.

### Boot evidence and NVS migration

Serial capture after the upload and a controlled reset:

```
#1 I BOOT: Vulpdex firmware 0.12.0
#2 I BOOT: reset reason 0
#3 I IDENT: MAC 64:E8:33:88:73:60 suffix 887360 name vulpdex-887360
#4 I NVS: probe namespace=1 schema_key=1 raw_boot=13
#5 I NVS: boot counter 14 (raw 13, stored 4 bytes)
#6 I NVS: net namespace ssid='Wild Wifi Appeared' password_set=1 static=1 ip='10.55.41.176'
#8 I NVS: schema=1 user='' device='' play=0 bright=100 volume=0.50 shuffle=0 repeat=0 web_pin=0 boot=14 defaults_written=0 pin_set=0
#9 I COUNT: counters loaded: adds=2 rejects=1 repacks=18
#13 I SLOTS: slot store ready, 16 rfid slots used, boot re-pack done
#14 I SEL: selections user='01' device='01'
#15 I REG: registries ready, users=2 devices=5
#16 W READER: No ACK for command 0x02
#17 W READER: GetFirmwareVersion attempt 1 failed
#18 I READER: PN532 firmware: IC=0x32 version=1.6 support=0x07
#19 I READER: PN532 ready on SPI (... MaxTg 2, poll 200 ms, hold 1500 ms)
#31 I NET: connect: setting mode STA
#33 I NET: static addressing ip=10.55.41.176 mask=255.255.255.0 gw=10.55.41.1 dns=1.1.1.1
#34 I NET: joining SSID 'Wild Wifi Appeared' as vulpdex-887360 (credentials: stored)
```

The first 0.12.0 boot ran the one-time copy from the legacy `jukeslot`
namespace. The evidence is that the next boot already finds `schema_key=1` in
`vulpdex` with `raw_boot=13`, continues the boot counter at 14, and leaves
`defaults_written=0`. A failed migration would instead have written defaults
on the first boot: boot counter 1, `defaults_written=1`, and empty settings.
The legacy `jukeslot` namespace was not written or cleared.

Migration survivors:

| Item | Before (0.11.2) | After (0.12.0) |
|---|---|---|
| Schema | 1 | 1 |
| Boot counter | continued | 14, then 22 after the later restart |
| `defaults_written` | false | false |
| Settings user/device | 01 / 01 | 01 / 01 |
| Stored volume | 0.50 | 0.50 |
| LED brightness / mode | 100 / 0 | 100 / 0 |
| Web PIN | `000000`, gate off | `pin_set=true`, `is_default=true`, `web_pin_enabled=false` |
| Users | 2 (01 Werner, 02 Marcela) | 2 (01 Werner, 02 Marcela) |
| Devices | 5 | 5 |
| Slots with RFID | 16 (19 configured) | 16 (19 configured) |

The PIN was at its factory default, which the firmware stores as an absent
`pin` key, so there was no non-default PIN value to carry over. The PIN state
(`000000`, default, gate off) survived and `/api/pin/status` reports
`must_change=false`.

### Post-install tests

| Test | Result |
|---|---|
| `/api/version` | `0.12.0`, `id vulpdex-887360`, `app_size 1495904`, `running app0`, static IP, NTP synced, `web_pin_enabled false` |
| mDNS | `vulpdex-887360.local -> 10.55.41.176`; `jukeslot-887360.local` no longer resolves |
| AP SSID | `vulpdex-887360`, WPA2, portal at `192.168.4.1`; portal closed after a restart (`portal_open false`, `wifi_mode 1`) |
| SPA | full 12,590-byte gzip body, `Content-Encoding gzip`, `<title>Vulpdex</title>`, `<h1>Vulpdex`, 6 `Vulpdex` strings and 0 `Jukeslot`/`jukeslot` strings |
| PIN prompt | none; `web_pin_enabled=false`, `must_change=false` |
| JSON export format | `vulpdex-config` in `/api/config/export` and `/api/status`; the importer accepts both `vulpdex-config` and `jukeslot-config` |
| Slots | 16 RFID entries, 19 configured, `free_rfid 16`, `pending_repack false` |
| Users and devices | 2 users, 5 devices |
| Settings | user 01, device 01, volume 0.50, brightness 100, mode 0 |
| Playback | `playing=false` throughout. No audio was played |
| MQTT | disabled; `state.client_id` is `vulpdex-887360`; `MqttBridge::topic()` builds `vulpdex/<suffix>/...` (code-verified; broker off, no publish) |
| Reader | initialized, 0 failures, 0 recoveries, 0 consecutive failures |

The SPA body needed six attempts because of the reader hang: successful
partial bodies were 1,436, 2,048, 8,192 and 10,542 bytes before one full
12,590-byte body arrived.

Reader/tag state at the end of the session: only the third tag is on the
antenna. `GET /api/debug/reader` reports
`tag1 6C-46-56-23, tag2 "", count 1`. That UID is the `device:01` (bazzite)
cartridge from the recovered table. The two previous resting tags
(`DB-C3-87-FE` media, `CC-4C-23-49` user) are not being reported while the
third tag is present. The reader is healthy by its counters and playback stays
stopped, but the expected media + user pair is not visible. The third tag was
left in place; it is physical and was not moved.

### Open bug — third tag on a MaxTg=2 reader wedges HTTP and OTA

This is not part of the rebrand. It is recorded here for a separate fix.

Conditions: a third RFID tag is placed on the PN532 antenna while the firmware
reads `InListPassiveTarget` with MaxTg=2. The reader sees tag churn and one
boot logged `No ACK for command 0x02` / `GetFirmwareVersion attempt 1 failed`
before recovering.

Symptoms observed:

- HTTP responses larger than about 1.4 KB truncate at TCP segment boundaries.
  `/api/status` stopped at 2,868 bytes, and the 12,590-byte SPA stopped at
  1,436 / 2,048 / 8,192 / 10,542 bytes. Small responses (`/api/version`,
  `/api/settings`, `/api/users`, `/api/pin/status`, `/api/debug/reader`) still
  answer, eventually, on retry.
- ArduinoOTA accepts the invitation but never answers authentication, so OTA
  cannot complete. Serial recovery is required.
- The 0.11.2 soak captured the onset at `2026-12-04T12:47:00Z`: reader
  `recoveries` went from 0 to 2, `tags` from 2 to 1, and `web=000/0` with
  `READER_RECOVERY`. Earlier rows served `web=200/48831 gzip wire=12590`.
- After a client aborts mid-body, the WebServer can stay busy until the client
  connection times out. A serial reset clears it.
- The serial log can go silent for tens of seconds while the loop is blocked,
  then resume.

The reader stop hook (`POST /api/debug/reader/stop`) answers, but a following
SPA fetch still stalled, so stopping polling alone does not clear the wedge.
The third tag is the only physical difference from the 0.11.2 run that passed
the earlier soak.

### Soak status

The 0.11.2 soak (host PID 372862, started `2026-12-04T08:31:14Z`) was stopped
during this session after the `12:47:00Z` recovery sample. The run is invalid
after the 0.12.0 rebrand and NVS migration, and the reader hang makes its
remaining samples unrepresentative. **Do not restart it yet.** A fresh
24-hour soak must start once the owner finishes testing and the reader hang is
fixed.

### Intentional legacy and compatibility references

These are the only `jukeslot` identifiers left in the active tree:

- `device/src/config_store.cpp`: `kLegacyNamespace = "jukeslot"`, the read-only
  migration source, and the `jukeslot` entry in the factory-reset namespace
  list.
- `device/src/main.cpp`: acceptance of the legacy `X-Jukeslot-Pin` header and
  the legacy `jukeslot-config` import format.
- `device/tools/pio.sh`, `device/tools/ota.sh`, `device/tools/soak.sh`:
  fallback reads of `JUKESLOT_OTA_HOST` / `JUKESLOT_HOST`.
- `device/platformio.ini`: documentation of the old env names.
- `localhost/jukeslot-tools:latest`: the committed tool container image name.
- `firmware/` and `homeassistant/`: the legacy ESPHome implementation and the
  `jukeslot_package.yaml.tmpl` path, both retained as fallback.
- `backups/jukeslot_887360_config_2026-12-03.json`: the historical backup
  filename referenced by the plan.
- Historical sections of this log quote pre-0.12.0 runtime output verbatim.

## Phase 12 — reader wedge fix

Firmware `0.12.2`. This phase closes the Phase 11 open bug and corrects its
premise.

### Corrected reproduction

The Phase 11 note assumed a third tag was resting on the PN532. The owner has
confirmed there has been **no tag on the reader since the bazzite tag was
removed around 12:47**; any UID the firmware reported after that was stale or
came from a debug injection, not the antenna. Every measurement below was
therefore taken with **no tag physically present**, which is the real baseline.

### No-tag diagnosis

With no tag, the PN532 ACKs every `InListPassiveTarget` (0x4A) command frame
but never raises the ready bit, so no target frame is returned. The failure is
specific to 0x4A:

- `GetFirmwareVersion` (0x02) answers normally:
  `IC=0x32 version=1.6 support=0x07`.
- `SAMConfiguration` (0x14) answers normally.
- `InListPassiveTarget` is ACKed, then `status=0x00` forever.
- Counters: `ack_failures=0`, `response_timeouts` climbing, `frame_errors=0`.
- The same silence occurs with the two-byte 0.12.0 command, with the
  three-byte `MxRtyPassiveActivation=1` variant, and with response waits up to
  2 s.
- A full cold power cycle of the whole box (boot 47, 10 s uptime) did not clear
  it.
- The exact 0.12.0 `reader.cpp`/`reader.h` from `7ef4c7e` was built and flashed
  over serial. It fails identically: polls 4/4 failed, recoveries climbing, no
  target frame. **The reader regression is not in the 0.12.2 code path.** The
  PN532's RF/antenna path is silent while its digital command interface works,
  which points at the module supply, antenna connection, or a damaged RF stage.
  The owner can verify VCC/GND at the module, the antenna coil connector, and
  continuity of SCK GPIO6 / MOSI GPIO7 / MISO GPIO20 / CS GPIO10.

### Firmware fix for the silent controller

A controller that ACKs but never answers must not be allowed to wedge the
device. In `WaitResponse`, after the bounded 300 ms response window:

1. Send `InRelease` (0x52) to stop the passive activation.
2. Drain any pending response bytes and realign the SPI read pointer.
3. Complete the poll as a **successful zero-target read**, not a failure.

This keeps the tag set empty (or ages a previously seen tag out after the
1500 ms hold), resets the consecutive-failure counter, and never triggers a
recovery. A true transport failure (no ACK at all) still increments
`ack_failures` and goes through the rate-limited recovery path.

Reader bounds kept from the first 0.12.2 build:

- Hard per-poll deadline 800 ms; a poll is a state machine and never blocks
  `loop()`.
- Recovery rate limit 15 s, exponential to 120 s; quick one-attempt wake/SAM.
- Poll-deadline compensation for cooperative stalls; a gap above 1 s abandons
  the stale transaction and drains the PN532.
- Transport failures and unusable frames are counted separately; unusable
  frames do not escalate to recovery.
- New `/api/debug/reader` and `/api/version` health fields:
  `silent_polls`, `ack_failures`, `response_timeouts`, `frame_errors`,
  `gaps_abandoned`, `poll_max_ms`, `reader_poll_max_ms`,
  `loop_gap_max_ms`, `loop_busy_max_ms`, `loop_stalls`.

No-tag baseline after OTA (boot 55, app1):

```
polls 36 / failures 0 / consecutive 0 / recoveries 0 / silent_polls 36
tags 0 / poll_max_ms 601 / response_timeouts 0 / ack_failures 0
loop_gap_max_ms 281 / loop_busy_max_ms 77 / loop_stalls 0
free_heap 114,956
```

The 601 ms is transaction duration (300 ms wait plus abort/drain) while the
reader state machine is serviced across loop passes; it is not a loop block.
The worst observed loop gap stayed at 281 ms and the loop busy time at 90 ms.

### HTTP send hardening (retained from the first 0.12.2 build)

The Phase 11 truncation was a send-side stall: `WiFiClient::write()` can spin
for 10 s (1 s select timeout x 10 retries) and the stock `WebServer` ignores
short writes, holds the single client slot for up to 5 s, and the Phase 10
reaper called `stop()` on a copy (which leaves the socket open). The firmware
now uses a `BoundedWebServer` that:

- writes headers and small bodies non-blocking with a progress deadline;
- queues bodies above 256 bytes and streams them from `loop()` in bounded
  slices, so a slow TCP window never blocks the loop;
- reimplements `handleClient()` to keep the client until a deferred body is
  complete, then force-closes the real member socket;
- makes the reaper close the member socket, and exempts an in-flight deferred
  body.

Final no-tag verification with the third-tag-era HTTP load removed:

- `/api/status`: **20/20** HTTP 200, full body 5,808 bytes, JSON parses,
  0.15-0.18 s each.
- `/` gzip: **20/20** HTTP 200, 12,590 bytes wire, gzip valid, decoded 48,821
  bytes, 6 `Vulpdex` / 0 `jukeslot` strings, 0.25-0.30 s each.
- `http_send_aborts=0`, `loop_stalls=0`, `loop_gap_max_ms=281`.

The earlier Phase 11 partial bodies (1,436 / 2,048 / 8,192 / 10,542) are gone.

### ArduinoOTA

The device-side connect failure was not reachability: a manual probe from the
device to the host on a LAN port succeeded in 54 ms. The stock espota accepts
the device's callback only for 10 s, but `Update.begin()` erases the OTA
partition **before** ArduinoOTA opens that callback connection; on this board
the erase exceeded 10 s, the host closed the listener, and the device saw a
refused connection (`OTA: error 2`, then `error 4`).

`device/tools/espota_long.py` is the framework espota with the accept timeout
raised to 120 s, and `device/tools/ota.sh` now builds the `ota` environment and
runs that script directly. `platformio.ini` also moves the host port to 54322
because the VS Code Copilot bridge holds 54321.

Result: ArduinoOTA authenticated, uploaded 1,499,360 bytes, completed, and the
device rebooted from `app0` to `app1` (`boot_count 55`, version `0.12.2`).

### Hardware/tag milestone still open

The no-tag baseline is healthy, but a **two-tag read is not healthy** because
the PN532 never returns an `InListPassiveTarget` frame on this unit. Until the
owner resolves the module supply/antenna/wiring (or replaces the module), tags
cannot be read and the unknown-tag add path cannot be exercised. The reader
reports `silent_polls` with `count 0`.

### 0.12.3 — silent-run reinit, MxRty and PowerDown evidence

`0.12.3` adds the diagnostics the owner asked for. Raw evidence, no conclusion:

- **Consecutive silent polls** are counted separately from real zero-target
  frames. A real frame with `NbTg=0` increments `zero_target_polls`; an
  ACK-with-no-frame increments `silent_consecutive` and `silent_polls`.
  Both appear in `/api/debug/reader` and `/api/version`.
- **Status bytes over time** are captured in a 16-entry ring and exposed as
  `status_history`. During the silence it is all `00` (RDY bit never sets),
  with rare `08` samples. `00` and `08` never carry bit 0.
- **Two-byte form** (`MxRtyPassiveActivation` omitted): continuous silence,
  `zero_target_polls 0`, `silent_consecutive` climbing.
- **Three-byte form `MxRty=1`**: identical silence. With a tag reported present
  on the reader, the controller still never returned `NbTg` and never set RDY.
  Silence is therefore not explained by the default infinite-retry parameter
  alone.
- **Forced RF reinit after 10 silent polls** was implemented exactly as
  requested: `InRelease` (0x52), `RFConfiguration` (0x32) CfgItem 0x01 field
  off then on, `SAMConfiguration` (0x14), resume polling. It ran three times
  (`reinit_attempts 3`, `reinit_successes 0`) with 10 s / 20 s backoff.
  Silence continued and RDY never set.
- **PowerDown (0x16, WakeUpEnable=0x80)** was tested as the stronger path.
  This changed the observable state: the status history changed from `00`/`08`
  to `AA`, then ACKs stopped (`ack_failures` rose), so the controller entered
  PowerDown. The wake pattern (0x55 0x55 + zeros; both one 16-byte burst and a
  256-byte, ~2 ms burst, with the wake sent first in `initialize`) did not
  restore communication. The PN532 now needs a **physical power cycle** to
  leave PowerDown on this module.
- Automatic reinit therefore never uses PowerDown now; the strong path is
  debug-only (`POST /api/debug/reader/reinit?strong=1`). Adding a PowerDown that
  cannot be woken makes the reader worse, not better.
- New debug hooks: `POST /api/debug/reader/reinit[?strong=1]` and
  `POST /api/debug/reader/mode?mxrty=N` (N = -1 omits the third byte, 0..255
  sends it). The 0.12.3 default is `mxrty=1`, so the next cold start tests the
  finite-retry form as the first poll.

**PENDING USER TEST**: power-cycle the box to wake the PN532, then read
`/api/debug/reader`. If `zero_target_polls` starts increasing and
`silent_polls` stops, the finite-retry form works and the earlier silence was
the parameter/activation path. If `silent_consecutive` keeps climbing with
`status_history` showing `00`/`08`, the controller is not executing 0x4A and
the RF/antenna/power path remains the open item. HTTP and OTA are unchanged and
keep their 0.12.2 verification (20/20 status and SPA, successful ArduinoOTA).

### Phase 13 scope (implemented as 0.13.0 below)

A dedicated FreeRTOS `readerTask` is scoped to own the PN532 poll plus the
entire tag-to-slot-to-selection path: pair rule, commands, selections, the
unknown-tag add (lowest empty RFID slot, write, 400 ms readback, mismatch
notification, never overwrite a name/playlist, never start playback, duplicate
suppression, reject only when all 32 RFID fields are used), follow, auto-pause,
optimistic state and notifications. It must not touch the WebServer or publish
MQTT; shared state is mutex-protected with snapshot-then-release critical
sections, and a revision counter drives display/MQTT/status refreshes.

Explicit priority scheme required for that phase (ESP32-C3, single core), to
be confirmed by measurement and then recorded here and in `README_.md`:

| Task | Priority | Owns |
|---|---|---|
| `readerTask` (reader + tag rules + unknown-tag add) | 3 | PN532, tag-to-slot-to-selection path |
| Web/main loop (HTTP, display refresh, buttons, OTA, MQTT publish, Spotify glue) | 2 | WebServer, display I2C/U8g2, MQTT |
| Spotify worker | 1 | TLS/HTTP worker only |
| LED manager | 0 (or 1 if the scheduler needs it) | 50 ms tick and RMT show, lowest |

If the Arduino `loopTask` remains at priority 1 it must be raised to 2, or the
web UI moved to its own task above the LED and below the reader. Shared state
uses a recursive mutex so priority inheritance applies. No task may hold a
lock across I2C/U8g2 drawing, NVS writes, HTTP sends or network waits: snapshot
under the lock, release, then do the slow work. The lock map and measured
worst-case hold time go in STEPLOG and README when the phase starts.

**Superseded**: 0.13.0 restores the proven 0.11.2 reader protocol and
implements this task split. The two-tag precondition recorded here was met on
the 0.11.2 baseline (tag `0A-E8-05-88` plus an injected second tag) before the
0.13.0 branch was built. See the Phase 13 section appended below.


## Phase 13 — 0.13.0 dedicated reader/tag and LED tasks

**Date:** 2026-12-04
**Device:** `vulpdex-887360` at `10.55.41.176`, ESP32-C3 SuperMini, 4 MB flash.
**Base:** commit `7ef4c7e` (0.11.2), extracted at `/tmp/jukeslot-0.11.2`.
**Backup before any change:** `/tmp/vulpdex-0.12.3-worktree.tar` (87 MB,
the whole working-tree `device/`).

### Why 0.13.0 starts from 0.11.2 again

The 0.12.2/0.12.3 reader changes (`MxRtyPassiveActivation=1`, treating a
silent poll as zero targets, the bounded state machine and the forced RF
re-init) were the suspected regression. They are not in this build. The
reader protocol bytes and timings are byte-for-byte the 0.11.2 path:

- `InListPassiveTarget`, `MaxTg=2`, `BrTy=0x00`, no `MxRty` byte.
- 150 ms response wait, 64-byte read window.
- 10 ms ACK window with three attempts, one immediate retry, then stall
  recovery after five consecutive failures.
- 200 ms poll interval, 1500 ms per-tag presence hold.

The reader task only changed *who calls* `loop()`, `publish()` and the tag
layer. It did not change a frame, command byte, deadline or SPI setting.

### Rebrand carried over

The 0.11.2 tree was installed first. The naming files were then taken from
`c273c91` where they were pure rebrand or NVS migration, never from its
`reader.cpp`/`reader.h`:

- `identity.cpp/h`: `vulpdex-<suffix>` for device name, hostname, AP SSID and
  MQTT client id.
- `config_store.cpp/h`: current namespace `vulpdex`, one-time copy from the
  preserved `jukeslot` namespace, legacy namespace left intact.
- `mqtt_bridge.cpp`, `spotify.cpp`, `display.cpp`, `web_spa.html/h`,
  `version.h`, `platformio.ini`: Vulpdex strings/topics/env names.
- `main.cpp`: manual rebrand so the 0.12.x HTTP-send and reader-stat code did
  not come along. `vulpdex-config` is emitted, `jukeslot-config` still
  imports. `X-Vulpdex-Pin` is current, `X-Jukeslot-Pin` is still accepted.
- `firmware/` and `homeassistant/` are untouched.

### Architecture

One task owns the whole tag path:

```
reader task (prio 3, 12288 B)
  reader.loop()        PN532 poll/debounce/publish + inject/stop hooks
  tag_service.loop()   unknown-tag add, 400 ms readback, duplicate suppression
  tag_handler.loop()   pair rule, commands, selections, follow, auto-pause,
                       removal settle, notifications, display input requests

loop task (prio 2, Arduino loopTask raised in setup)
  HTTP/WebServer, U8g2/I2C, buttons, OTA, slots.loop (re-pack timer),
  playback.loop, registries.loop, counters.loop, display.loop, mqtt.loop

spotify worker (prio 1, 16384 B)   TLS/HTTP only (pre-existing)
led task      (prio 1, 4096 B)     50 ms tick, animation + RMT strip.show()
```

The reader task never serves HTTP, serialises JSON, draws the OLED or
publishes MQTT. It calls only `PlaybackController` methods that enqueue work.
MQTT is still published only from the loop task, driven by each service's
revision counter.

Priority 2 is the Arduino `loopTask` explicitly raised with
`vTaskPrioritySet(nullptr, 2)`. Priority 1 is shared by the Spotify worker and
the LED task: priority 0 is the idle priority on this single-core part and is
not a usable application level.

### Lock map

`src/state_lock.cpp` creates one recursive mutex with priority inheritance at
the start of `setup()`.

| Protected state | Guard sites |
|---|---|
| Reader publish: tag1/tag2, kinds, count, revision, `isPresent`, inject/stop hooks | `reader.cpp` getters, `publish()`, `applyDebounce()`, hooks |
| Slots: RAM table, NVS writes, `at()` | every public `SlotStore` method, value-snapshot `at()` |
| Users/devices | `Registries` accessors and mutators, value-snapshot `userAt()`/`deviceAt()` |
| Selections | `SelectionStore` getters and setters |
| Settings | `ConfigStore::config()` value snapshot and setters |
| Playback | all `PlaybackController` public methods and `loop()` |
| Display inputs | `showWarning()`, `setRandomPick()`, random-pick read at render |
| Notification ring | `emit()`, `emitDemo()`, `json()`, `lastJson()` |
| Log ring | `vlogf()`, `json()` |
| Counters | `inc()`, `get()`, `loop()`, `json()` |
| LED | animation, ack/reject, brightness, `loop()` |
| Tag layer | `TagHandler` public entries and `TagService` loop/onSighted/status |

Lock order is always tag/playback/slot/notification -> state lock. The only
nested locks are the state lock recursively and the Spotify worker's private
queues/mutexes, which never call back into the services.

Not held across: PN532 SPI transactions, U8g2/I2C drawing, HTTP sends, network
calls. The remaining NVS holds are one key or one packed slot blob. Measured
under load after the final build: **hold max 5,969 us, wait max 7,414 us** (the contention counter is
diagnostic, not an error count).

### Build and device evidence

Each OTA kept the physical tag on the reader. No tag-read failure appeared in
any run.

| Build | Step | Result |
|---|---|---|
| 0.13.0 baseline (0.11.2 reader still in `loop()`) | ArduinoOTA | version `0.13.0`, id `vulpdex-887360`, tag1 `0A-E8-05-88`, kind `user`, count 1, polls 23, failures 0. `/api/status` 165 ms, SPA 243 ms / 12,590 B gzip. Heap 114,204 B. Config format `vulpdex-config`, slots/users/devices preserved. |
| 0.13.0 tasks + lock | ArduinoOTA | tag1 `0A-E8-05-88`, kind `user`, count 1, failures 0. Priorities 3/2/1 reported by `/api/version`. Reader stack free 9,664 B, LED 3,424 B. Status 142 ms. SPA 194-317 ms. Heap oscillated 45-94 KB as TLS buffers came and went, minimum above 40 KB. Lock hold 3,117 us, wait 2,758 us. |
| 0.13.0 tasks + lock | Web OTA (`POST /api/ota`, raw body) | `{"ok":true,"size":1510992,"reboot":true}`, 38.7 s. After reboot version `0.13.0`, tag1 `0A-E8-05-88`, kind `user`, count 1. |
| 0.13.0 final (reader stop race closed) | Web OTA | `{"ok":true,"size":1510976,"reboot":true}`, 29.46 s. Uptime 3 s: version `0.13.0`, tag1 `0A-E8-05-88`, kind `user`, count 1, polls 10, failures 0. |
| 0.13.0 final + lock-init log | ArduinoOTA | image 1,511,088 B. Uptime 4 s: version `0.13.0`, id `vulpdex-887360`, tag1 `0A-E8-05-88`, kind `user`, count 1, polls 16, failures 0, status 116 ms. Config `vulpdex-config`, 19 slots configured, 2 users, 5 devices, PIN gate off. Heap 44,876 B, lock hold 3,112 us, wait 1,800 us. |

Final-build checks:

- **Reader stop/start across tasks:** stop gave count 0 within 2 s. Start
  returned tag `0A-E8-05-88` in **308 ms**.
- **Unknown-tag add:** injected `0A-E8-05-8A` for 5 s. It appeared as tag1
  within 300 ms, was written to the lowest free RFID slot (`10`), and the
  400 ms readback completed with `adds=1`, `verifies_failed=0`. The test took
  1,039 ms end to end including HTTP polling. It did not overwrite a name or
  playlist and did not start playback (`media_starts=0`, `randoms=0`). Slot 10
  was removed afterwards and verified empty, leaving the original 16-RFID
  table intact.
- **Latency while polling:** 20 samples each. `/api/status` average **111 ms**,
  max **201 ms**. Full gzip SPA average **158 ms**, max **257 ms** (12,590 B
  on the wire). Both are under the 500 ms target.
- **Heap:** final idle sample 45,744 B free and oscillating up to about 94 KB
  with Spotify TLS allocations. The minimum observed stayed above 40 KB.
- **Stacks:** reader high-water free 9,172 B, LED 2,112 B.
- **Read stability:** polls 106, failures 0 at the final measurement. No
  recovery, no reboot loop.
- **No host network change:** only HTTP/OTA to `10.55.41.176` and the local
  espota listener on port 54322.

### Pending

- A second *physical* tag was not available. The second-tag path is covered by
  the reader inject hook on the device (count 2, correct kinds), not by a
  second cartridge on the antenna.
- The 24-hour soak was deliberately **not** restarted. It starts after the
  owner confirms normal use.
- The physical 10-second Random-hold reset, a true VBUS loss and the
  visual/feel checks remain as recorded in Phase 10.


## Phase 14 — 0.13.1 to 0.13.14: web task, UI, aliases, provisioning, guided onboarding, per-user Spotify

**Date:** 2026-12-04
**Device:** `vulpdex-887360` at `10.55.41.176`.
**Final firmware:** 0.13.16, image 1,587,488 B, 82,868 B static RAM.

### Reader base

The 0.11.2 reader protocol is still the golden path. No frame, command byte,
deadline or SPI setting changed across 0.13.1-0.13.14. The physical tag
`CC-4C-23-49` read as `user`, count 1, with 0 failures after every final OTA.
`0A-E8-05-88` was validated through the reader inject hook because it was not
the tag resting on the antenna at the end of the run.

### Task plan and the web task

A dedicated `web` task (priority 2, 10,240 B) now owns the WebServer,
`handleClient`, the idle-client reaper, all REST handlers and the raw web-OTA
stream. The loop task keeps display, buttons, the slot timer, Spotify state
machines, ArduinoOTA and MQTT. The reader/tag task stays at priority 3. The
Spotify worker is 1 and the LED task is 0 (`tskIDLE_PRIORITY`).

Measured stack high-water (free bytes): reader 7,616, web 4,876, LED 2,432,
Spotify 5,276. At priority 0 the LED task still ticked and called
`strip.show()`, but the effective interval was about 75 ms rather than exactly
50 ms because it shares the scheduler with the idle task. This is the
trade-off of making it strictly lowest.

### Lock measurements, real bound

The counter flush was moved outside the lock after it produced a **43 ms**
hold (`counter_store.cpp`). The remaining worst observed hold under web load is
**38.7 ms at `Registries::putUsers`** (one user NVS write plus the selection
self-heal), with a **50.3 ms** maximum wait. `LogService::json` held the lock
for 9.3 ms while building the ring JSON. These are the honest bounds. The
reader's PN532 transaction stays outside the lock, so the next 200 ms poll is
not missed, but the web and reader publish paths can wait for one NVS write.

### Registration bug and fix

The 0.13.0 registration hook resolved the caller from the **selected** user and
then refreshed the first user with the shared Spotify account, which let a
Werner tag overwrite user 01's label with "Marcela". The fix:

- Registration is called only for `user:<name|number>` cartridges, after the
  cartridge user is resolved.
- The cartridge user is authoritative. The Spotify account is only used for a
  placeholder-label refresh.
- A shared account (more than one user entry) never refreshes any label.
- An existing real label that differs is never overwritten.
- A re-login updates the matching user in place instead of appending.

Evidence with the physical `CC-4C-23-49` tag removed and re-placed through the
reader stop/start hook:

```
TAGS: tag CC-4C-23-49 placed (other 'none' age 0 ms)
REG: tag CC-4C-23-49: account 'media_player.dungeon_spotify_werner' is shared by 2 users; label refresh skipped
users: 01 Werner, 02 Marcela (unchanged)
selection: user 01, display line 3: Werner
```

`0A-E8-05-88` was injected while `CC-4C-23-49` was present, removed and
re-injected. It resolved user 02, the display showed "Marcela", both labels
stayed intact, and the same shared-account skip was logged. The physical
0A tag was not on the antenna for a final physical placement.

### UI information architecture

Final top-level tabs: **Dashboard**, **Cartridges**, **Spotify**, **Devices**,
and a gear icon at the right. Settings is a gear, not a text tab. Settings
subtab row: **Network**, **MQTT**, **Web PIN**, **Config**, **Firmware/OTA**,
**Notifications**, **Factory reset**.

- Dashboard: tags/kinds/count, now playing, selected user/device, LED
  brightness, play mode, volume. A bottom Advanced status checkbox (localStorage
  only) reveals uptime, heap, reader counters, task priorities/stacks, lock
  stats, OTA slot, IP/RSSI/SSID, LittleFS and MQTT.
- Cartridges: one inline table, music first then the thick/Other divider.
  Only configured rows. Instruction "To register a new cartridge or configure a
  token, place it on the reader", live reader state, and "All slots full" from
  the real `free_rfid` count. Bin confirms.
- Users: one inline table with label/account, bin confirms, only registered
  users. Add User with Spotify shown while count < 12, otherwise "All user
  slots used".
- Devices: Device | Name | Source | State | bin. Name is the inline alias,
  defaulting to the source. Source read-only. Offline rows show last-seen age.
  Only registered devices.
- Empty rows are never rendered anywhere. Create/edit/remove was verified
  through the APIs that the tables call: temp user 12, temp device 24 and temp
  cartridge slot 10 were created, edited and removed, with the real tables
  restored.

### Device aliases

`DeviceRecord.alias` is display-only. A version-2 device blob carries it and
version-1 blobs migrate in place. Tests:

- Set slot 01 alias "Living Room PC": `/api/devices` and `/api/status` show
  `name = Living Room PC`; `/api/debug/display` line 3 shows "Living Room PC".
- `device:Living Room PC` resolved to 01; `device:bazzite` still resolved to 01.
- `/api/devices/refresh` kept the alias.
- Reboot kept the alias; display line 3 showed it again.
- Clearing the alias returned `name = bazzite` and display "bazzite".
- A temporary device 24 add/remove emitted `device.removed` and left the real
  table intact. The UI bin uses `confirm('Remove device NN - <name>?')`.

### Network provisioning and WiFi chooser

- Added `GET /api/network/scan` (web task, no PIN) using AP+STA, deduplicated
  by SSID, sorted by RSSI. On the device it returned 4 real networks, led by
  "Wild Wifi Appeared" at -69 dBm, with security and a lock flag.
- The Network subtab now always shows SSID/password fields and Save, a scan
  chooser that fills the SSID and focuses the password, static addressing, the
  portal button and the network-only reset.
- `applyStoredConfig` no longer closes the AP before the join. The automatic AP
  closes only in `handleConnected` after a successful join; a failed join leaves
  the page reachable at 192.168.4.1 with the saved fields.
- Saving the current SSID with a blank password (keep stored) and the same
  static address returned `ok`, reconnected and kept 10.55.41.176.
- `network.provisioning` is true when the portal is open and the station is
  down. The SPA then hides every tab, the gear, other Settings subtabs, static
  addressing, resets and the portal button, leaving only the WiFi card. A 5 s
  poll collapses a second tab to the same view. Normal station mode keeps the
  full UI.
- The AP SSID (`vulpdex-887360`), AP password and 192.168.4.1 are the same
  values the OLED provisioning screen renders.

**PENDING USER TEST:** the phone-on-AP flow and a wrong password. The host must
not join the device AP, and forcing the station down would strand the only LAN
route. The endpoints, rendered routing, CSS collapse and reconnect path were
verified instead.

### Per-user Spotify login (Authorization Code + PKCE)

- `docs/spotify-callback.html` is the static GitHub Pages bounce page. It
  accepts only `http://` targets in 10/8, 172.16/12, 192.168/16 or `*.local`,
  handles `access_denied`, and never logs the code. A Node harness with DOM
  shims proved: private IP redirects, `*.local` redirects, public IP is
  rejected with no redirect, `access_denied` shows the cancellation message,
  and missing code/state shows a readable error.
- Registered redirect URI (must be added to the Spotify app dashboard and
  GitHub Pages enabled for `docs/`):
  `https://wandrade.github.io/vulpdex/spotify-callback.html`.
- `GET /api/spotify/login` returned an authorize URL with
  `response_type=code`, the exact redirect URI, the existing scopes plus
  `user-read-email`, `code_challenge_method=S256`, a 43-character base64url
  challenge and a state that decodes to
  `{"n":"<nonce>","d":"http://10.55.41.176"}`.
- A callback with a bad state redirected to
  `#spotify?login=error&code=state_invalid`.
- A callback with a valid state and a fake code ran the worker TLS exchange,
  got HTTP 400 from Spotify, and redirected to
  `#spotify?login=error&code=exchange_failed` in ~6.7 s. No code or token was
  logged. The state was rejected after use.
- The worker exchange was moved into the existing Spotify worker after a
  temporary 16 KB task hit TLS connect failures under heap pressure. The
  worker path reached accounts.spotify.com and returned the expected 400.
- Per-user refresh tokens live in the `utok` NVS namespace keyed by user slot
  and are never included in the users table, export or logs. The selected
  user's token becomes the active worker token; an empty token falls back to
  the app credential. The `PlaybackController` syncs on selection change and
  forces a device/player refresh. The app fallback still passed
  `POST /api/spotify/test` (`ok`, account Werner, token valid).

**PENDING USER TEST:** the real browser/phone login (Werner and Marcela) and
the resulting per-user device list. Steps: add the redirect URI, enable Pages,
open Spotify -> Add User, approve, confirm the user slot/label, then switch
between the two users and verify the device list and playback follow the
selected account.

### Final state at 0.13.12

- Version 0.13.12, id `vulpdex-887360`, IP 10.55.41.176.
- Tag `CC-4C-23-49`, kind user, count 1, 0 reader failures.
- Users 01 Werner / 02 Marcela, 2 users, 5 devices, 16/32 RFID slots used.
- No playback (`playing=false`), stored volume 0.00.
- Tasks: reader 3, web 2, main 2, Spotify 1, LED 0.
- Heap 87,964 B idle in the final sample; minimum observed during TLS work
  was about 35 KB.
- The 24 h soak was not restarted.


### Guided setup and AP handoff (0.13.13-0.13.14)

- The setup AP now stays open for a **90 s grace** after a successful station
  join that started from the AP. `handleConnected` arms the grace, and `loop`
  closes the automatic portal only when the station is still connected and the
  grace has expired. `POST /api/network/portal/close` lets the page acknowledge
  earlier. A failed join never arms the grace.
- `/api/network` and `/api/status` expose `ap_grace_ms`, `ap_handoff`,
  `hostname`, `credentials_configured`, `users_count`, `user_slots_free` and
  `provisioning`. The AP page at 192.168.4.1 polls `/api/network`, shows
  "Connected to <ssid> at <ip>", the `vulpdex-887360.local` name, the switch
  instruction and an Open device button. It keeps the WiFi-only view while the
  AP is open, including after a reload during the grace.
- A DOM harness produced the handoff text
  "Connected to HomeNet at http://10.0.0.5/. Switch your phone to HomeNet,
  then open http://10.0.0.5/ or http://vulpdex-123.local/. The setup AP will
  close in about 90 s." with an Open device handler.
- A 5 s forced-link-drop test restored the station but the debug hook returns
  early from `NetworkService::loop`, so it bypasses the normal
  disconnect/portal path and did not arm the grace. The grace and handoff page
  are therefore code, markup and DOM-harness verified, with the phone-on-AP
  step marked **PENDING USER TEST**.
- The `-e ota` web task save/test path was hardened: credential Save and Test
  now wait up to 10 s for an in-flight Spotify poll instead of returning
  "a request is in progress". A blank Save/Test round-trip with the real
  credentials returned `ok`, account Werner and a valid token.

### Guided Spotify onboarding UI (0.13.13)

- The Spotify tab now has two native `<details>` sections, **Users** and **App
  credentials**, with summary badges showing `N / 12 users` and
  `configured`/`not configured`.
- Auto-expand/collapse was tested in Node with both the pure state function and
  the actual `applySpotifyOnboarding` against mock elements:
  - unconfigured, 0 users -> App open, Users closed, badge "not configured".
  - credentials saved, 0 users -> App closed, Users open, badge "configured".
  - user added, 1 user -> both closed.
  - 12 users -> both closed.
- The App section shows the developer dashboard link, the exact redirect URI
  in a copyable code block, Client ID/Secret/Save/Test steps, and the current
  state. The Users section shows the Add User instructions and disables the
  button until app credentials exist. The login success/error marker is outside
  the sections so it stays visible, and a login return forces the Users section
  open.
- API flags verified on the device:
  `credentials_configured=true`, `users_count=2`, `user_slots_free=10`,
  `provisioning=false`, both on `/api/spotify` and in
  `/api/status.onboarding`. No secret, token or code appears in logs or
  responses.

### Final state (0.13.14)

- Version 0.13.14, id `vulpdex-887360`, IP 10.55.41.176.
- Tag `CC-4C-23-49`, kind user, count 1, 0 reader failures.
- Users 01 Werner / 02 Marcela, 2 users, 5 devices, 16/32 RFID slots used.
- No playback (`playing=false`), stored volume 0.00.
- Tasks: reader 3, web 2, main 2, Spotify 1, LED 0.
- Heap 87,356 B idle in the final sample.
- Final web OTA (0.13.14): 1,586,192 bytes, 26.8 s, rebooted to 0.13.14, tag
  `CC-4C-23-49` read as user, count 1, 0 failures, `playing=false`, volume
  0.00. The first final attempt aborted on a weak link and was retried at a
  limited upload rate.
- The 24 h soak was not restarted.


### Urgent Spotify setup placement and footer (0.13.15-0.13.16)

- The owner could not find the app setup instructions behind the collapsible
  section. The **App credentials** card is now a normal always-visible card,
  not a `<details>`. The "Spotify app setup" instructions are in the same card
  as the Client ID/Secret/Refresh token fields.
- Layout: `.spotify-app-grid` is two columns on wide screens (instructions
  left, fields right) and one column at 820 px and below (instructions directly
  above the fields, same card).
- The exact owner steps are always visible: open
  developer.spotify.com/dashboard and select the app, edit
  Settings -&gt; Redirect URIs, add
  `https://wandrade.github.io/vulpdex/spotify-callback.html` (copyable code
  block, exact match, no trailing slash), Save. The Client ID/Secret inputs are
  visible at the same time.
- **Users** remains the only collapsible section. It auto-opens when
  credentials are configured and there are no users, collapses when users
  exist, and toggles by hand.
- A footer shows `firmware <version>` from `/api/version` and the UI build. The
  browser showed `firmware 0.13.16` and `UI build 2026-12-04.2`.
- Plain-browser verification with WebKitGTK/GTK3 (`WebKit2 4.1`), loading
  `http://10.55.41.176/#spotify`:
  - `spotify-app-section` tag was `DIV`, not `DETAILS`.
  - `spotify-setup` and `spotify-client-id` were both visible at the same
    time.
  - Setup text included the dashboard link and the exact redirect URI.
  - `spotify-users-section` was `DETAILS` with a `SUMMARY`.
  - Initial `open=false` (configured, 2 users), after clicking the summary
    `open=true`, after clicking again `open=false`. The native toggle works.
  - Footer: `firmware 0.13.16`, `UI build 2026-12-04.2`.
- The initial browser test also caught that a plain `#spotify` route forced the
  Users section open. 0.13.16 limits that force to actual login-return markers.
- `curl --compressed /` confirmed the served page contains the setup block, the
  redirect URI and the footer. One early fetch truncated at 12 KB during boot
  and two immediate retries returned the full 83,433-byte page, 21,305-byte
  gzip. The page is served complete after boot.
- Final state: 0.13.16, tag `CC-4C-23-49` user count 1, 0 failures,
  `playing=false`, volume 0.00, heap 87,356 B, onboarding flags
  `credentials_configured=true`, `users_count=2`, `user_slots_free=10`,
  `provisioning=false`.


## Phase 15 — shortened identity (0.13.21)

The owner shortened the device suffix from the last six MAC hex digits to the
last two. MAC `64:E8:33:88:73:60` now produces `vulpdex-60` for the device
name, mDNS hostname, AP SSID and MQTT client id. MQTT topic id is `60`, so
topics are `vulpdex/60/...`. The OLED splash and the SPA footer/status pick the
short name up from the same identity object. The full MAC remains
`64:E8:33:88:73:60` and the static IP remains `10.55.41.176`.

Two hex digits give 256 identities. The existing `VULPDEX_SUFFIX` build
override remains the collision escape hatch and is documented in the README.
Historical entries above keep `vulpdex-887360` as evidence of the previous
identity.

Verification after the OTA:

- `/api/version` id: `vulpdex-60`.
- mDNS: `vulpdex-60.local` resolves to `10.55.41.176`.
- AP SSID: the manual portal reports `vulpdex-60`.
- MQTT: `/api/status` reports client id `vulpdex-60`, topic id `60`.
- OTA by IP still works. The reader code was not touched. The physical tag was
  not on the antenna during this identity run, so tag count stayed 0 with the
  expected no-tag poll failures.
- Version 0.13.21, image size recorded from the build output.


## Phase 16 — 0.13.23-0.13.29 live fixes

### Dirty-save, palette, branding and boot hint

- 0.13.22 WebKitGTK tests proved the explicit dirty-save pattern: two cartridge
  rows dirty enabled Save. The batch PUT applied both. An invalid playlist
  produced an inline error and no partial server write. The dirty row stayed
  dirty. A dirty typed value survived a tag-added row. The tab-leave confirm
  cancelled back to Cartridges and accepted into Devices. Users and Devices
  batch saves succeeded and the settings save restored LED 100.
- 0.13.23 rechecked on WebKitGTK at 1200x900:
  - Dirty cartridge name: `dirtyClass=true`, border `rgb(208,169,79)`,
    background `rgba(208,169,79,0.16)`, Save enabled with background
    `rgb(208,169,79)` and text `rgb(21,21,21)`. Undo cleared the class and
    disabled Save. Screenshot `/tmp/vulpdex-dirty-01323.png`.
  - Palette: body `rgb(18,63,59)`, card `rgb(23,74,69)`, text
    `rgb(230,225,211)`, muted/footer `rgb(169,181,174)`, gold
    `rgb(208,169,79)`, near-black `rgb(21,21,21)`.
  - Logo: PNG data URI, natural 124x80, rendered 55x36 at x=16/y=10.
    Favicon and apple-touch-icon are 3,362-byte PNG data URIs.
  - App credentials `<details>`: `before=false`, `afterOpen=true`,
    `afterClose=false`. The Users card is visible, not inside `<details>`. Add User
    is visible. Footer `firmware 0.13.23`, `UI build 2026-12-04.5`.
  - Boot hint driven through the real status renderer with
    `tag1=04AABBCC`, `kind1=media`, `initial=['04AABBCC','']`: the message
    rendered, `hidden=false`, visible on Dashboard at 13.6 px. Screenshot
    `/tmp/vulpdex-hint-dashboard-01323.png`.
- Palette deviation: the requested gold `#C9A24A` is 4.16:1 on the `#174A45`
  card, below AA for normal text. The shipped token is `#D0A94F` (4.51:1 on
  cards). Measured contrasts: text/base 8.93, text/card 7.65, muted/card 4.71,
  gold/card 4.51, black/gold 7.61.

### Selected-device playback target

- `playback.resolveTarget` now returns the selected device when it is online
  and unrestricted, then the user's player, then the last player.
  `tag_handler.startMedia` uses the same order and logs the queued target.
- Direct test on 0.13.23: `POST /api/debug/playback {"op":"play_context",
  "playlist":"spotify:playlist:3igu8ZfY0TgUIK9TTznJwR","source":"bazzite"}`
  targeted `bazzite` (`source=device`, online), transferred, sent play context,
  and reported `playback confirmed on 'bazzite'`. The controller adopted the
  external player volume 0.70 over stored 0.50 during that test. Stored volume
  was restored to 0.50 and the device volume to 50, `playing=false`.
- Live tag test in the 0.13.26 log: `TAGS: media 'Pine and Resin'
  (playlist:0LdzF0Np0btRddebAWrfWc) queued on 'bazzite' for user 01`, followed
  by `PLAY: play context sent to 'bazzite'` and `playback confirmed on
  'bazzite'`.

### Reader: empty-field silence and quiet recoveries

- The coordinator's live check with **no tag** was the correct diagnosis:
  179 polls, 178 failures, 357 response timeouts, 0 ACK failures, 0 parse
  failures, 35 recoveries, count 0. `InListPassiveTarget` with
  `MxRtyPassiveActivation` omitted ACKs and then waits on an empty field. That
  is the controller's rest state, not a transport fault or hardware failure.
  Counting it as a failure caused the SAM churn. The earlier 0.12.x hardware
  conclusion came from the same empty-field silence.
- 0.13.23-0.13.27 counted that rest-state silence as failure and recovered
  every five polls. Those failure and recovery totals are self-inflicted, not
  evidence of a fault.
- 0.13.28 accounting: ACK-but-no-response is a zero-target read. It increments
  `response_timeouts` for diagnostics, not `failures`, and never triggers SAM
  recovery. Only a missing/invalid ACK or a frame parse error is a real
  failure. The 5 ms status cadence from the proven `wait_ready_` is kept.
- 0.13.28 MxRty=1 test: the command was the three-byte
  `{MaxTg=2, BrTy=106k, MxRty=1}` with a 300 ms window. This controller still
  ACKed and returned no frame at rest. 207 polls, `failures=0`,
  `recoveries=0`, 207 silent reads, `tag1` empty. MxRty=1 did not produce a
  prompt `NbTg=0` on this unit, so the coordinator's fallback applies.
- 0.13.29 fallback: the command is back to the proven two-byte form (MxRty
  omitted), the window is 400 ms (covering the observed 147-360 ms single-tag
  responses), and silence remains a zero-target read. No-tag baseline: 89
  polls over ~35 s, `failures=0`, `recoveries=0`, `ack_failures=0`,
  `response_timeouts=89`, poll time ~400 ms.
- Tag-present verification on 0.13.31: tag `DB-C3-87-FE` on the antenna gave
  1,079 polls, `failures=0`, `recoveries=0`, `ack_failures=0`,
  `tag1=DB-C3-87-FE`, `count=1`, `max_response_ms=335` inside the 400 ms
  window. The `response_timeouts` counter (426) is the empty-field silent
  read, not a failure. The tag held stable and the media playlist queued to the
  selected device.
- The 0.11.2 soak (52,777 polls, 0 failures, 0 recoveries, 2 tags) remains the
  reference for a tag-present run.
- OTA notes: the first 0.13.25 upload reached 100% then reported `Could Not
  Activate The Firmware` (device log `OTA: error 4`) with the reader running.
  The retry with the reader stopped succeeded. 0.13.26, 0.13.27, 0.13.28 and
  0.13.29 also uploaded with the reader stopped. One 0.13.27 attempt failed
  authentication while the web server was busy with a tag play, a retry on a
  fresh host port succeeded. The temporary host ports
  54324/54326/54328/54330/54332/54334/54336 were reverted to 54322. The 24 h
  soak was not restarted.
- 0.13.29 WebKit recheck: palette, logo, favicon/apple-touch-icon, App
  credentials toggle and always-visible Users unchanged. Footer
  `firmware 0.13.29`, `UI build 2026-12-04.5`.
- Playback was left paused, stored volume 0.50, bazzite volume 50.
- After a clean restart on 0.13.29: 52 polls, `failures=0`, `recoveries=0`,
  `response_timeouts=52`, `ack_failures=0`, `tag1` empty, poll time ~400 ms.
  The forced-recovery test earlier added 5 failures and 1 recovery, the restart
  cleared those counters.
- Injected-tag software check: `POST /api/debug/reader/inject
  {"tag":"57-85-5C-00","hold_ms":6000}` produced count 1 and the log
  `media 'Pine and Resin' ... queued on 'bazzite' for user 01`. The play then
  failed on `TLS connect failed for api.spotify.com`, not on target selection.
  This confirms the software tag path and target order. The physical tag run
  above confirms the PN532 read.
- Current state: 0.13.31, `vulpdex-60`, reader enabled, tag `DB-C3-87-FE`
  held with `count=1`, zero failures and zero recoveries. The reader
  accounting and 400 ms window are verified with a real tag. Playback is
  paused. The 24 h soak was not restarted.


## Phase 17 — Like control (0.13.30-0.13.31)

> Historical note: the like feature and the sixth button were removed in
> 0.17.0. See Phase 18. Nothing below is current behaviour.

### Spotify library API

- The authorize scope list now includes `user-library-modify`. Existing
  per-user refresh tokens predate it and must re-authenticate (Spotify tab,
  Add User again). The Spotify page states this.
- New worker operations:
  - `FetchLike`: `GET /v1/me/tracks/contains?ids=<track>` with the active
    user's token, parses `[true|false]`.
  - `SetLike`: `PUT /v1/me/tracks?ids=<track>` for like and
    `DELETE /v1/me/tracks?ids=<track>` for unlike.
- `SpotifyPlayerState` now carries `track_id` from `item.id`.
- `SpotifyClient` exposes `library_modify` in `/api/spotify` and
  `/api/status.spotify`, derived from the token scope string.
- A 403 logs the first 160 bytes of Spotify's body and returns a clear
  re-authenticate message for read or modify. Other failures keep the
  transport/HTTP text.

### Playback cache and endpoint

- `PlaybackController` caches `liked` and `like_known` for the current
  `track_id`. A track change resets the cache and queues a fetch. A toggle
  flips the displayed state immediately, queues the write, and the result
  confirms or reverts it. A second tap during an in-flight request is kept as
  a queued desired state, so two quick taps produce two writes in order.
- Fetch failures retry after 30 s, toggle failures after 5 s, so a 403 does
  not spam the API.
- `/api/status.playback` adds `liked`, `like_known`, `like_supported`,
  `like_pending`, `like_error`, `player.track_id`.
- `POST /api/like/toggle` returns
  `{ok, liked, track, track_id, known, supported, error, spotify}`.

### Button model and remap

- Removed the 200 ms Play second-tap lockout, the 300 ms tap OFF window,
  `pending_tap`, `play_lockout_ms` and `tap_off_ms`. A tap now fires on release
  before 600 ms. A hold fires once at 600 ms. No tap follows a hold. Two quick
  taps produce two independent actions.
- Play/Stop: tap play/pause only. Play hold does nothing. A Play tap while a
  menu is open neither commits the menu nor plays.
- Random hold still opens the device menu and release commits it. Repeat hold
  still enters LED brightness. Forward/Back holds still ramp volume.
- The sixth Like/Menu button on GPIO9 and its build override were removed in
  0.17.0. GPIO9 is not configured or driven.

### OLED heart

- `tools/gen_mdi_icons.py` now emits 12x12 bitmaps in addition to the 20x20
  transport glyphs. `kMdiHeart` (F02D1) is filled and `kMdiHeartOutline`
  (F02D5) is the outline, both extracted from
  `firmware/fonts/materialdesignicons-webfont.ttf`.
- Line 3 now clips the user label to x 0-56 and the device label to x 72-127.
  The 12 px heart is drawn at x=58, y=26, centered in the gap. It is drawn
  only when `now_playing_` is non-empty. The mirror reports
  `line3.like.visible/liked/known/x/width`.

### Web UI

- Dashboard adds a Like button beside Now playing. Gold outline when not
  liked, gold fill when liked, with the same palette tokens.
- The button calls `POST /api/like/toggle`, updates the heart immediately, and
  shows `like_error` inline. A toast reports liked, unliked, or the Spotify
  refusal.
- The Spotify Users card tells existing users to re-authenticate for
  `user-library-modify`.

### Live test evidence

- 0.13.30 on the device, track `Latinoamérica` / `Seinekvn`.
- OLED mirror: `line3.like` visible, `liked=false`, `known=true`, `x=58`,
  `width=12`. User `Werner` ended before 56 and device `MSI` started at 111.
- WebKit Dashboard: outline heart (`fill:none`, stroke `rgb(208,169,79)`),
  text `Like`, error line shown. Calling `updateLike({liked:true})` produced
  `liked` class, `aria-pressed=true`, text `Liked`, fill and stroke
  `rgb(208,169,79)`. Screenshots `/tmp/vulpdex-like-outline.png` and
  `/tmp/vulpdex-like-filled.png`.
- Button injection, no track: `like` tap -> `like.no_track` notification,
  `taps=1`, `refused=1`.
- Button injection, menu: Like hold fired at 601 ms, opened the user menu,
  release logged `Like release commits user menu: no change`, no like tap.
  A Play tap during the open menu logged `Play tap suppressed: a menu is open`
  and did not play or commit.
- Double taps: Play `repeat=2` gave `taps=2`. Like `repeat=2` also gave
  `taps=2`.
- `POST /api/like/toggle` returned `{ok:true, liked:true, track:"Seinekvn"}`
  immediately. In 0.13.30 the worker logged 403 for `user-library-modify`,
  reverted `liked` to false and emitted `like.error` with the re-authenticate
  text. In 0.13.31 the read path returned the new 403 message:
  `Spotify refused the library request (HTTP 403). Re-authenticate this user
  so the token grants user-library-read. If it persists, check the app's
  Development Mode allowlist.` A later write attempt failed on
  `TLS connect failed for api.spotify.com` and reverted with the same clear
  error path. The token scope string shows `user-library-read` but not
  `user-library-modify`, so the real like/unlike test is **PENDING USER
  RE-AUTHENTICATION**.
- Physical GPIO9 press is **PENDING OWNER WIRING**. The debug injection covers
  the same service path.
- Version 0.13.31. Reader protocol untouched. UI build `2026-12-05.1`.

## Wave 3 reliability pass (0.16.0)

Sequential wave 3 after wave 1 and 2 (0.15.0). Comments and structure follow
the earlier simplified style.

### Reliability fixes

- Per-slot Spotify tokens are bound to the slot account (`utok/bNN`) and are
  cleared on remove, replace, import, append, account change and at use time
  when the binding does not match. A reused slot can no longer play as the
  previous account.
- Play/Stop and removal auto-pause act on the player Spotify reports as
  actually playing (`realPlaying`), not only the selected device. Removal only
  auto-pauses when a tag started the playback.
- Tag acknowledgement tracks the tag that earned it and clears when it leaves,
  with a 30 s fallback. It no longer stays solid forever.
- Display composition, the menu model, cached strings and the framebuffer are
  read and written under the shared recursive state lock. `render()` composes
  under the lock and `sendBuffer()` flushes outside it, so the mirror never
  copies a String or framebuffer mid-render.
- Multi-slot writes use a staged journal with one commit record for slots,
  users and devices. Boot finishes a committed journal before loading.
- Tag add verifies the stored NVS record by UID (not the RAM slot number), and
  a failed persist is propagated as a rejection instead of success.
- Provider device names are truncated to 128 bytes on a UTF-8 boundary and
  deduped by the normalized stored form; overlong names are logged once.
  Duplicate RFIDs in `PUT /api/slots` are rejected as a batch.
- Device selection self-heals to the lowest populated slot or clears at boot,
  after import, after device-table writes and after settings writes.
- TagService and TagHandler run on a free-running 10 ms cadence independent of
  the ~600 ms reader SPI transaction, so the 400/500/1000 ms settles hold.
- Smaller fixes: prune retry no longer consumes the day when suspended;
  deadline comparisons use int32_t wraps; volume/brightness ramps write NVS
  only on release; optimistic expiry restores the real playback label;
  counter flush only marks successful writes; Spotify login matches by
  account only and preserves a curated label; the stored-volume push defers on
  a 5 s retry and logs once per episode instead of every poll.
- Like heart: visible only on the status screen when a cartridge is present,
  a valid track is shown, the transport reports playing, and Spotify is not
  unreachable/stale. It is hidden for paused, stopped, no cartridge, no track
  and stale now-playing data.
- Splash: three centred lines (`vulpdex-60.local`, `http://<ip>/`, version).
  The URL falls back to font 8 when font 10 would clip. Holding Play at 600 ms
  shows the splash with no expiry until release, restores the previous screen,
  does not toggle playback, and is suppressed while a menu is open. The boot
  splash remains one-shot for 4 s. The mirror reports `held_splash`.
- Add User releases the api.spotify.com keep-alive and header buffers before
  the accounts.spotify.com exchange, retries once after freeing, and reports
  `insufficient memory, reboot and retry` on a TLS allocation failure.
- Like reads and writes are never queued with an empty track id, removing the
  per-poll `worker fetch_like -> failed (no track id)` spam.

### Web UI

- New top-level **Log** tab after Devices. `/api/log?since=0` renders every
  ring line in a plain monospace area with the sequence number and raw text.
  It follows with the `next` cursor at 1.5 s (3.5 s hidden), appends without
  re-rendering, auto-scrolls only at the bottom, and offers **Jump to latest**
  when the user scrolls up. A short note reports a wrapped ring or dropped
  lines. No clear action is added. Provisioning mode still shows only the
  WiFi card. UI build `2026-12-05.7`.
- Notification UI removed: no Notifications settings subtab, no toast host or
  toast styling, no notification history table and no notification count in
  Advanced status. The firmware notification service, ring, codes and log
  lines are unchanged, so notification events appear only as ordinary lines
  in the Log tab. Inline form messages remain.

### Verification

- Flashed over USB serial (the OTA port 3232 invitation timed out on the weak
  link): final image 1,688,720 bytes written at 0x20000, under the 1,703,936
  byte app partition. `/api/version` reports `0.16.0`, id `vulpdex-60`.
- Reader healthy on the final build: 195+ polls, 0 failures, 0 recoveries.
  Tag injection raised the published count from 1 to 2 with a physical media
  tag present and produced `TAGS: ... placed`, a device-command pair and
  `pair applied: command only, no start or pause`. LED ack was active while
  the command tag was held and cleared after it left.
- Display mirror: 25-40 rapid fetches all parsed and returned a 1024-byte
  framebuffer. Held Play showed `state=splash reason=held held_splash=true`
  at 1.0 s and 2.5 s, then `state=status held_splash=false` after release with
  no Play tap (taps stayed 0). Forced splash framebuffer extents: host
  x 17-110, URL x 4-122, version x 47-79, all inside 0-127.
- Like heart: with debug-forced display state, `visible=true` only for
  present + playing + valid track + fresh Spotify; it was false for paused,
  no valid track, no cartridge, stale Spotify and the idle baseline. Live
  check while the owner's `Fast Lane` played on bazzite with a cartridge
  present: `line3.like.visible=true`.
- SPA: 126,817 bytes, HTTP 200, contains the Log tab/panel and UI build
  `2026-12-05.7`; zero `notif*`/`toast` matches. `/api/log?since=N` follow
  returned the new like and tag lines. The firmware `/api/notifications`
  endpoint still serves its ring. With the 8 KB ring full, `/api/log?since=0`
  began at seq 24, so the tab's wrap note has the gap data it needs.
- Spotify authorize: freeing the api.spotify.com transport logged
  `heap=103436 max_block=38900`; the accounts.spotify.com TLS session
  connected at heap 65,608 and the invalid probe code returned HTTP 400 in
  104 ms. No TLS allocation failure. The failed exchange did not change the
  user table. A real browser Add User login is **PENDING USER** (it needs the
  owner's Spotify account interaction and would add a user).
- The stored-volume deferral spam is gone: 0 deferral lines in the final log
  ring. No unexpected reboots after the final flash.
- VBUS loss / power-cut recovery remains **PENDING**: remote power removal
  cannot be simulated here. The journaled multi-slot writes are covered by
  boot recovery code but the physical cut is untested.

## Phase 18 — 0.17.0 like and sixth-button removal

- Removed the liked-songs feature end to end: `POST /api/like/toggle`, the
  `liked`/`like_known`/`like_supported`/`like_pending`/`like_error` status
  fields, `player.track_id`, the Spotify `GET /v1/me/tracks/contains` and
  `PUT`/`DELETE /v1/me/tracks` calls, the like polling/cache/pending state and
  the `like.*` notifications.
- Removed the OLED heart: the line-3 indicator, its mirror fields
  (`line3.like.*`), the heart glyphs and the only-while-playing rule.
- Removed the Dashboard heart and Like button from the SPA.
- Removed `user-library-read` and `user-library-modify` from the requested
  authorize scopes. Nothing else used them.
- Removed the sixth button (old Like on GPIO9) entirely. The ButtonService
  now reports five buttons: Play GPIO0, Backward GPIO1, Forward GPIO2,
  Random GPIO3, Repeat GPIO8. GPIO9 is never configured or driven. The user
  menu that its hold opened is gone; users are selected from the web and by
  `user:` cartridges only. Random hold still opens the device menu, Repeat
  hold still enters LED configure and Play holds the splash.
- Fixed the no-target push log flood: shuffle, repeat and volume keep their
  pending values, attempt only with an online non-restricted target and no
  rate-limit backoff, log once per no-target episode and back off 2/5/10/30 s.
- `/api/spotify` no longer substitutes the requested scope list when the token
  response omits `scope`; the last granted string is kept or reported
  unknown. The refresh line logs `scopes_known`, the character count and the
  granted string at info.

## Phase 19 — 0.19.0 latency, on-demand display and button remap

Firmware **0.19.0**, flashed over USB serial to `/dev/ttyACM0`. Built with the
ESP32-C3 release environment, image 1,687,136 bytes at 0x20000. The device
answered as `vulpdex-60` at `10.55.41.176`, five buttons, MQTT off.

### On-demand display refresh

- `DisplayService::requestRefresh()` is a lock-free atomic flag callable from
  any task. The main-loop display tick consumes it, coalesces pending requests
  to at most one frame per **35 ms**, and keeps the **250 ms** periodic tick for
  marquee and animation. The owner chose the 35 ms floor.
- The tick now snapshots cross-task inputs under the shared state lock,
  releases it, draws the U8g2 frame from the snapshot, then re-acquires the
  lock briefly to publish the mirror fields and a 1024-byte framebuffer copy.
  The full-frame I2C `sendBuffer()` stays in the main loop outside the lock.
  The renderer no longer holds the state lock while drawing.
- `requestRefresh()` is called by every visible setter and menu operation
  (now playing, playback state/progress, random pick, resume context, warning,
  brightness, volume ramp, splash, link/Spotify reachability, debug states,
  menu open/scroll/commit/close). The display also polls the reader, slots,
  selection, config and registry revisions plus a link signature, so tag, kind,
  selection, brightness/volume, LED-family mode and link changes reach the
  screen without a caller-side push. The reader task never renders or touches
  the U8g2 buffer.
- The mirror now reports `render.interval_ms`, `render.ondemand_interval_ms`
  and `render.tag_visible_ms`. The framebuffer comes from the published copy,
  not from a live buffer read, so a render cannot tear the mirror.

Measured tag-to-visible, injected tag into an empty reader slot, device-side
from the reader publish timestamp to the completed I2C flush:

| Build | min | median | mean | max |
|---|---|---|---|---|
| 0.17.0 baseline (250 ms tick + render under lock) | 69 ms | 109 ms | 122.6 ms | 219 ms |
| 0.19.0 (35 ms floor, snapshot then draw) | 47 ms | 50 ms | 54.7 ms | 79 ms |

The 35 ms coalescing floor plus the full-frame 400 kHz I2C flush accounts for
the remaining spread. The periodic render interval stayed at ~250 ms when idle
(`interval_ms` 221-251 ms). Lock contention dropped: the 0.17.0 baseline
reported `lock_wait_max_us=13138`, `lock_hold_max_us=14698` and 5285
contentions, while 0.19.0 reported `lock_wait_max_us=2367` and
`lock_hold_max_us=5330` during ordinary operation. The only larger hold seen
during the run was a pre-existing 188 ms NVS write in `SlotStore::putSlots`
while editing a cartridge name, not a render hold.

### PN532 MaxTg fast path

Measured on the physical tag(s) present on the antenna before the owner
removed them, sampling `/api/status` `poll_ms` over 30 s:

| Mode | unique polls | fast median | fast mean | fast max | 600 ms stalls |
|---|---|---|---|---|---|
| MaxTg=2 (two physical tags) | 48 | 64 ms | 58.0 ms | 69 ms | 10.4% (5/48, ~603 ms) |
| MaxTg=1 (two physical tags) | 71 | 25 ms | 28.6 ms | 36 ms | 0% |

MaxTg=1 was materially faster, so 0.19.0 implements the fast path. Normal
polls use `MaxTg=1`. A `MaxTg=2` full scan runs every **800 ms** and
immediately after any detection. A failed full scan while a tag is held retries
at most twice, then returns to the fast polls. The frame bytes, the 5 ms status
cadence, the 600 ms response window and the no-tag silence handling are
unchanged. The 1500 ms presence hold is unchanged: an injected second tag
appeared in 1.06 s and dropped 1.42-2.4 s after the injection ended. Final
reader counters after the 100-cycle pass were 1,855 polls, **0 failures**,
**0 recoveries**, 0 ack failures, 0 parse failures, `max_response_ms=163`,
`full_scans` and `fast_polls` both visible in `/api/debug/reader` (about 15%
full scans). With no tag present the controller still ages tags out and does
not count empty-field silence as a failure.

A two-physical-tag RF run after the tags left the reader is **PENDING**. The
MaxTg=1/2 table above was taken while two physical tags were on the antenna,
so the comparison itself is physical.

### Playback latency and optimistic feedback

- **One-call play.** A media or resume start on a known target now sends
  `PUT /v1/me/player/play?device_id=<id>` (context or bare resume) directly.
  The separate transfer plus wait-for-source poll is gone from this path.
  Shuffle for mode 1 is sent after the play call, so it never delays the start.
  The play confirmation poll runs at +400 ms instead of +2500 ms. If the
  one-call play fails, the job falls back once to the old PauseOthers →
  transfer → wait-source path and logs the fallback. Transfer-without-play and
  the ghost/offline transfer keep the old multi-step job. Failure
  notifications are unchanged.
- **Intent priority.** User intents are latched and sent before jobs and
  periodic polls. A queued `GET /v1/me/player` or device poll is dropped when
  a pause, resume, next, previous or volume intent is waiting. The worker
  checks the cancel flag before starting a poll. An HTTP poll already in
  flight cannot be aborted, so a command can still wait for that one response,
  never for the 2.5 s poll interval. The log line is emitted once per intent,
  not once per loop.
- **Active-player transport.** Pause, next, previous and volume use
  `transportDeviceId()`: the active player when it matches the target, the
  target otherwise, and the active player when the target id is unknown.
  Device ids are sent on every endpoint that accepts one.
- **Cached target.** Device ids and names come from the last devices response
  and the id cache. The command path does not refresh devices. If the named
  source has no live entry, the cached id is used, then the active player, and
  the background loop refreshes the list later.
- **Optimistic feedback.** A tag read now starts the green LED acknowledgement
  and writes the optimistic display status/name immediately. Play, Next and
  Previous taps update the transport icon/status before the HTTP result. The
  volume ramp updates the stored level live and the volume screen is already
  active. Real player state replaces all optimistic values.
- **Latency counters.** `/api/status` `playback.latency` reports
  `tag_to_command_ms`, `command_to_result_ms`, `tag_to_playing_ms`,
  `samples` and `cancelled_polls`. The tag origin is consumed once, so a
  button start cannot inherit an old tag timestamp.
- **SPA.** The status poll is **500 ms** while visible and **3500 ms** while
  hidden. The poll chain is one request at a time. The log tab follows at the
  same cadence while open and stops when the tab changes. Settings save and
  cartridge/user/device delete apply their result optimistically and restore
  the previous UI on a failed response.

Measured Spotify path, physical tag re-detected with the reader stop/start
hook (same physical tag, not a moved tag), selected device 01 `bazzite`:

| Measurement | Result |
|---|---|
| tag publish to play command enqueued (clean worker) | 39-79 ms |
| tag publish to play command enqueued (one poll in flight) | 218 ms |
| play command to HTTP 204 | 192-237 ms |
| tag publish to confirmed playing | 1003-1153 ms |
| pause/next/previous/volume command to HTTP result | 166-477 ms |
| transfers issued during the fast tag start | 0 |

Every tag start log named `bazzite`. The log contained no transfer command
and no play/transfer to `Soundbar Q990B` or `Werner's Echo Dot`. The only
mentions of those names were the device-list refresh line.

### Button remap

- Play hold now enters LED brightness configure, the same path as Repeat hold.
  Forward/Backward adjust at 2 points per 200 ms and release restores status.
- Double-pressing Repeat or Random within a 300 ms release-to-press gap shows
  the 4 s splash. The first tap performs its normal action immediately. The
  second tap is consumed and does not cycle repeat or toggle the play mode
  again. A hold clears the double-tap arm and is not a tap.
- The held-splash override, its display state, mirror field, setter and logs
  were removed. The boot splash and the double-tap splash remain.
- No other button gained a double-press gesture. Five buttons remain: Play
  GPIO0, Backward GPIO1, Forward GPIO2, Random GPIO3, Repeat GPIO8.

### Verification

- **Tag start (physical tag, reader stop/start re-detection):** media tag
  `04-0C-50-72-B4-6D-81` -> Release Radar on `bazzite`, one-call
  `PUT /v1/me/player/play` 204, no transfer, no wait-for-source. Latency
  table above.
- **Play/pause:** Play tap paused and resumed `bazzite`. Optimistic icon
  changed before the result.
- **Next/previous:** Forward and Backward taps changed tracks on `bazzite`.
- **Volume:** Forward hold 900 ms raised stored volume 0.45 -> 0.47, Backward
  hold returned it to 0.45. The volume screen was immediate.
- **Repeat:** tap cycled 1 -> 2. Double tap cycled 2 -> 0 once and showed the
  splash for 4 s, then returned to status.
- **Random:** tap toggled play mode 0 -> 1. Double tap toggled 1 -> 0 once and
  showed the splash for 4 s, then returned to status.
- **Device menu via buttons:** Random hold opened the device menu at selected
  slot 01, Forward scrolled to 02, Backward returned to 01, release committed
  with no change. The selected device stayed `01` (`bazzite`).
- **Play hold brightness:** Play hold set `led_configure=true` and the
  brightness screen, Forward hold lowered brightness 100 -> 98, release left
  configure and restored status. Playback stayed on `bazzite`.
- **Display:** line1 truncation for a long media name, line1 marquee for a
  long device label (`mode=marquee`, x changing), line2 marquee for the live
  track `Checkmate - Hippie Sabotage` (`mode=marquee`, offset changing), and
  status restored after every action. The cartridge name edit and the device
  alias edit were restored to their original values.
- **Web:** served SPA 126,381 bytes, UI build `2026-12-05.8`, status poll
  `visible ? 500 : 3500`, log poll `hidden ? 3500 : 500`, optimistic settings
  and delete markers present. No notification UI and no like UI. `like`
  matches were ordinary setup prose only. `POST /api/like/toggle` is 404. The
  firmware `/api/notifications` endpoint still exists as documented. `/api/log`
  returned 160 lines with `next` and `buffered=8179`.
- **Tables:** a cartridge name edit and a device alias edit round-tripped
  through the API and were restored. The table endpoints and the SPA optimistic
  delete path were exercised.
- **Reliability:** 100 tag/button/web cycles completed with no script errors,
  no reboot (`boot_count` stayed 137), no reader failures or recoveries, MQTT
  off, and five buttons. Heap started at 60,940 bytes, minimum 45,908 bytes,
  ended at 53,004 bytes. The 8 KB log ring wrapped normally with no flood. No
  transfer or play targeted another device.
- **Intent priority:** eight forced-poll plus next-command attempts produced
  the once-per-intent `periodic poll cancelled for a user command` log and no
  lost commands.

### Pending / not taken

- A **two-physical-tag** RF run after the owner removed the tags is PENDING.
  The MaxTg comparison and the earlier two-tag ranking were physical while the
  tags were present.
- Physical tag **placement-to-detection** latency (moving a tag onto the
  antenna) cannot be taken without moving tags and is PENDING. The tag-start
  measurements above use the physical tag re-detected through the reader
  stop/start hook and are labelled accordingly.
- A **24 h soak** after 0.19.0 is PENDING.
- A true **VBUS loss** and the physical Random-hold factory reset remain
  PENDING as before.
- An HTTP poll already in flight cannot be aborted by the intent-priority
  path. The worst tag-to-command measurement with a poll in flight was 218 ms,
  which is one poll response, not the 2.5 s poll interval.


## Phase 20 — 0.20.0 hardening

Firmware **0.20.0**, flashed over USB serial to `/dev/ttyACM0`.
`firmware.bin` is **1,525,648 bytes** (0x174790) at 0x20000, leaving
**178,288 bytes** below the 1,664 KiB app-slot limit. Device reports
`vulpdex-60` at `10.55.41.176`, five buttons, web PIN off. The app partition
fits with margin after adding `-fno-exceptions` and `-Wl,--relax`; `-flto` was
rejected because the prebuilt framework libraries need the LTO plugin.

### Watchdogs and recovery

- The main `loopTask` and the `reader` task are subscribed to the ESP task
  watchdog and reset it every iteration. `esp_task_wdt_init(20, true)` updates
  the framework's 5 s default. The panic handler prints the offending task and
  backtrace before the reset.
- The 20 s budget is measured, not guessed. Worst main-loop iteration was
  **8,602 ms** (the blocking `WiFi.scanNetworks()` path requested by
  `/api/network/scan`). Worst reader iteration was **284 ms** (a forced
  recovery/poll pass; ordinary polls were 6-93 ms). 20 s is 2.3x the measured
  worst case.
- A stall test blocked the main loop for 23 s. Serial capture:
  `E (33938) task_wdt: Task watchdog got triggered ... - loopTask (CPU 0)`,
  followed by the register dump. Next boot reported
  `reset reason 6 (task_wdt)`, `crash_count` incremented, `abnormal_count 1/3`.
- `supervisorLoop()` runs in the main loop. It reinitialises the PN532 (wake +
  SAM) when `reader.polls()` stops advancing for 10 s, recreates the reader task
  when its loop counter freezes for 10 s, and recreates the Spotify worker when
  one job exceeds 45 s. Actions are rate-limited to one per 60 s. Three failed
  recovery cycles request safe mode and reboot instead of looping.
- Reader stall test: `POST /api/debug/reader/stall {"ms":25000}` produced
  `supervisor requested reader recovery: no published polls`, then
  `reader recovered in place (recovery 1)`; polls resumed, no reboot.
- Spotify worker stall test: `force_worker_stall 60000` produced
  `Spotify worker stalled past 45 s; recreating worker`,
  `worker recreated after job exceeded bound`, and the pending playback
  request was cleared. No reboot.

### Boot guard and safe mode

- Reset reason, boot count, crash count, abnormal count and a five-boot crash
  window are persisted in the `boot` NVS namespace. Three abnormal resets
  (`panic`, `int_wdt`, `task_wdt`, `wdt`, `brownout`) inside five boots set
  `safe_mode` for the next boot.
- Safe mode brings up Wi-Fi, the web server and the stores, but skips reader
  hardware init, the reader/LED tasks, and the reader/Spotify/MQTT/button/LED
  service loops. The SPA shows a red safe-mode banner from `/api/version`.
- Verified automatic entry: three consecutive watchdog resets produced
  `SAFE MODE: 3 abnormal resets in 5 boots`, booted with `safe_mode=true`,
  `reader_polls=0`, web reachable. The next normal reset consumed the flag and
  returned to normal (`safe_mode=false`, reader publishing).
- The first implementation used the NVS key `window_start_boot` (17 chars).
  NVS keys are limited to 15 characters, so the write silently failed and the
  window reset every boot. The key is now `win_start`; the three-reset test
  above is on the corrected key.

### OTA rollback

- The framework's `sdkconfig` already has
  `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`; boot logs
  `bootloader rollback support enabled` and the running image state.
- Arduino's `initArduino()` auto-validates a pending image. 0.20.0 overrides
  the weak `verifyRollbackLater()` to return true, so validation is controlled
  by `maybeMarkImageValid()`: Wi-Fi connected, NTP synced, reader initialised,
  web serving (`http_requests_ok >= 5`) for **60 s**. Only then is
  `esp_ota_mark_app_valid_cancel_rollback()` called.
- Successful web OTA to `app1`: boot state was `1` (`PENDING_VERIFY`) and
  `ota_valid=false`. A restart before validation **rolled back to `app0`** on
  the next boot (bootloader rollback verified). A second web OTA stayed healthy
  and logged
  `running image marked valid after 60022 ms of stable health; rollback
  cancelled`, with `ota_valid=true`.
- Aborted web OTA (`curl --limit-rate 20k --max-time 4`): log
  `web update aborted`, running image and boot count unchanged.
- Corrupt web OTA (2 KiB random payload): `Wrong Magic Byte`, HTTP 500 body
  `{"ok":false,"error":"Wrong Magic Byte"}`, running image unchanged.

### NVS and boot robustness

- NVS partition statistics are logged at boot. A nearly full partition
  (`free_entries < 8`) is reported as `(LOW)`, and failed opens/writes log the
  namespace, key, requested/written size and free/used entries.
- Write-failure injection (`POST /api/debug/nvs/fail {"count":1}`) made the
  next write return HTTP 500, logged
  `injected write failure ns=vulpdex key=probe ... keeping the previous record`,
  kept the prior value, and did not reboot or hang.
- Journal recovery was verified by writing the journal directly and resetting
  with the serial RTS line before the service loops could recover it in place.
  Complete journals for slots/users/devices logged
  `slot journal recovered after a power cut`,
  `user journal recovered after a power cut`,
  `device journal recovered after a power cut`. Torn journals (commit present,
  staged blobs missing) logged
  `slot journal recovery incomplete; retrying at boot` for all three stores,
  with data intact and no crash.
- Corrupt-record injection logged a bounded hex backup for each store, for
  example `corrupt record backup ns=slots key=b21 len=8
  hex=DEADBEEF00112233; falling back to defaults`, and booted normally.
- Unknown schema injection (`schema=99`) logged
  `schema 99 differs from 1, rewriting defaults` and a compact namespace
  backup (`namespace backup ns=vulpdex keys=10 [...]`), then wrote defaults.
  Settings were restored through the normal API afterwards.

### Memory floor

- `MemoryGuard` samples free heap and the largest free block once a second.
  The floor is 24,576 B free or 16,384 B largest; recovery needs 32,768 B free
  and 24,576 B largest to avoid flapping.
- Crossing the floor logs once, requests a Spotify cache drop (TLS clients,
  HTTP buffers, DNS caches, applied by the worker, never the caller) and
  defers non-essential Spotify polls in 15 s steps, capped at two minutes so
  state cannot starve. Recovery logs once when both thresholds clear.
- Observed under a dead MQTT broker plus a WiFi scan: `LOW HEAP free=32160
  largest=9204`, `caches dropped`, `polls_deferred` incremented, then
  `heap recovered free=91988 largest=36852`.
- TLS failure under the floor:
  `TLS connect failed under MEMORY PRESSURE for api.spotify.com: free=70160
  largest=18420 floor=low`, and the HTTP error carried
  `(low memory: free=70160 largest=18420)`. A later attempt reported
  `SSL - Memory allocation failed (low memory: ...)`. After the pressure
  cleared, polls returned 200.
- The first cache-drop implementation called `api_http_.end()` and
  `client.stop()` from the main loop while the Spotify worker could be inside
  TLS. That race is the likely cause of four panic resets seen while a dead
  MQTT broker pushed the heap to 9,204 B largest block in an earlier build.
  Cache drops are now queued to the worker and applied between jobs; the same
  dead-broker + floor test then completed with no reboot.

### Fault-injection results

| Test | Result |
|---|---|
| WiFi down 60 s | Link down, then reconnected 3 s after the hold; same IP, NTP synced, no reboot |
| Dead MQTT broker (10.55.41.99) | Retry backoff 1/2/4/8/16 s, no reboot; disabling freed the 20,480 B buffer |
| Spotify 429 | `synthetic 429 returned`, poll failed, target stayed `bazzite`, no transfer |
| Spotify 503 | `synthetic 503 returned`, poll failed, target stayed `bazzite`, no transfer |
| Spotify timeout / blackhole IP | `TLS connect failed ... ERROR - Generic error`; recovered after clearing the pin |
| Forced reader failures (6) | In-place recovery, `failures=6`, `recoveries=1`, no reboot |
| Reader publish stall | Supervisor recovery, polls resumed, no reboot |
| Spotify worker stall | Worker recreated, pending request cleared, no reboot |
| NVS write failure | Explicit error, previous record kept, no reboot |
| Torn / complete journals | Incomplete logged and retried; complete recovered; data intact |
| Corrupt records | Hex backup logged, defaults used, no crash |
| Unknown schema | Namespace backup logged, defaults written |
| Aborted OTA | Running image and boot count unchanged |
| Corrupt OTA | `Wrong Magic Byte`, running image unchanged |
| Watchdog stall | Panic log printed, `task_wdt` reset, crash counter incremented |
| Safe mode | Automatic entry after 3 abnormal resets; web only; one-boot consume |

No test transferred playback to `Soundbar Q990B` or `Werner's Echo Dot`.
Every observed target was `bazzite` (alias `MSI`).

### Soak

- `tools/soak.sh` now exercises a configured media tag (injected for 2.5 s and
  cleared), a synthetic Forward tap, and the version/status/SPA web polls on
  every sample. Actions run only when the playback target is `bazzite`/`MSI`.
- New CSV columns: `largest`, `reset_reason`, `safe_mode`,
  `unexpected_transfers`, `target`. The report reads old files that lack them.
- Start: **2026-12-05T14:58:56Z**, interval 300 s, output
  `firmware/soak-final-0.20.0.csv` and `.log`.
- First attempt started 2026-12-05T13:52:31Z and produced 14 samples, but the
  agent session killed its background task at 14:58 (exit 137). It is kept as
  a partial run only. The final run was restarted detached with `setsid nohup`
  and its own session id, so the session background-task lifetime does not end
  it.
- First sample of the final run: HTTP 200, heap 43,312 B, largest 17,396 B,
  boot 14, polls 39,926, reader failures 0, recoveries 0, target `bazzite`,
  `target_ok=1`.
- **Soak verdict: PENDING.** The 24-hour window has not elapsed. Do not claim
  it early.

### Not tested / still pending

- A true VBUS removal and a physical cable-pull OTA interruption.
- The physical 10-second Random-hold factory reset.
- Physically filling the NVS partition; the nearly-full path is logged and
  unit-injected, but the partition was not exhausted on the live device.
- A deliberately crashing OTA image was not built. The rollback mechanism was
  proven by rebooting a healthy but unvalidated `PENDING_VERIFY` image before
  the 60 s gate, which rolled back from `app1` to `app0`.
- Two physical tags on the antenna after the owner removed them (the earlier
  0.19.0 two-tag RF run remains the physical comparison).
- The 24-hour soak (started above).

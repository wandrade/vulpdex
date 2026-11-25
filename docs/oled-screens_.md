# Jukeslot OLED Screens

128×64 SSD1306, monochrome. Fonts: `font_small` 10 px, `font_tiny` 8 px, `font_icons` 20 px Material Design Icons.

## Screen map

| Screen | When |
|---|---|
| 0 Provisioning | The device has never been provisioned with Wi-Fi credentials |
| 1 Connecting | The device has saved credentials and is trying to reach that network |
| 2 Status | Connected to the saved network |
| 3 Volume | Transient: a Forward or Backward hold is ramping the volume |
| 4 Boot self-test | Once per boot, for 2 s after Wi-Fi connects |

Screen 3 is not a `wifi_screen` value. It replaces the status screen only while a volume hold is active, and the provisioning and connecting screens always take priority over it. Screen 4 likewise is not a `wifi_screen` value.

## Screen 0 — Provisioning / AP mode

```
┌──────────────────────────────┐
│ Wi-Fi setup                  │
│ ──────────────────────────── │
│ SSID                         │
│ jukeslot-34        │
│ PASS                         │
│ password                     │
│ 192.168.4.1                  │
└──────────────────────────────┘
```

- SSID: the device name, `jukeslot-34`.
- Password: `ap_password` from `firmware/secrets.yaml`.
- Portal address: `192.168.4.1`.

This screen is shown when the device has no saved Wi-Fi credentials. It is not caused by someone joining the AP. The AP runs alongside the station and stays available.

## Screen 1 — Connecting

```
┌──────────────────────────────┐
│ Connecting...                │
│ ──────────────────────────── │
│ SSID                         │
│ jukeslot-macbit              │
│                              │
│ Please wait                  │
└──────────────────────────────┘
```

- SSID: the network the device was provisioned with.
- Shown only when the device has saved credentials and is trying to reach that network. A client joining the AP does not trigger this screen.

## Screen 2 — Status / normal operation

```
┌──────────────────────────────┐
│     jukeslot-34.local        │
│ ──────────────────────────── │
│ Friday Night                 │
│ ──────────────────────────── │
│   ▣     ▶      ⇄      ⟳     │
└──────────────────────────────┘
```

- Title: the device's own name plus `.local`, centered horizontally. For this device that is `jukeslot-34.local`.
- Playlist name from `sensor.jukeslot_34_matched_name`, or `No cartridge`. Truncated at 20 characters.
- If a tag is present but its slot has no name yet, the line reads `Unconfigured`.
- Four icons in one centered row at y=38, each 20 px, left to right: auto mode, transport, shuffle, repeat. The `▣` above stands for the auto-mode icon (a cartridge or a hand).

| Position | Icon | x | y | Source | Meaning |
|---|---|---|---|---|---|
| 1 | Auto mode | 6 | 38 | `switch.jukeslot_34_auto_play_stop` (device-local) | cartridge drives play/stop, or manual control |
| 2 | Transport | 38 | 38 | `sensor.jukeslot_34_playback_state` (HA import) | playing, paused, idle |
| 3 | Shuffle | 70 | 38 | `select.jukeslot_34_play_mode` (device-local) | shuffle off, shuffle, Random Enhanced |
| 4 | Repeat | 102 | 38 | `sensor.jukeslot_34_repeat_state` (HA import) | repeat all, repeat one, repeat off |

## Icon states

The four icon positions are auto mode, transport, shuffle, and repeat, left to right. The auto-mode and shuffle icons read device-local entities directly, so they update on the next frame after a change on the device web page. The transport and repeat icons depend on Home Assistant imports.

### Auto mode (cartridge vs manual)

The cartridge is drawn with display primitives in a 20×20 box at (6, 38). The hand is the MDI `hand-pointing-up` glyph, printed at the same (6, 38) origin in a 20×20 box. The two shapes share the same baseline as the other three icons.

| `auto_play_stop` | Icon | MDI name | Codepoint | Appearance |
|---|---|---|---|---|
| ON | cartridge | drawn, no glyph | — | black game cartridge with a disc punched out of it |
| OFF, unknown | hand | `mdi-hand-pointing-up` | F0A55 | hand with the index finger up, no button |

Source: the device-local `switch.jukeslot_34_auto_play_stop` (`id(auto_play_stop)`). ON means the cartridge drives play and stop, OFF means manual control. Unknown falls back to the hand and never claims cartridge mode.

Cartridge (ON), 20×20. The CD is negative space: the outer circle is punched out, a one-pixel ring and a spindle dot sit inside the white window.

```
....................
....................
....####....####....
...#####....#####...
..#####.......####..
..####..#####..###..
..###..##...##..##..
..###.##.....##.##..
..###.#...#...#.##..
..##..#..###..#..#..
..###.#...#...#.##..
..###.##.....##.##..
..###..##...##..##..
..####..#####..###..
..#####.......####..
....................
..################..
...##..##..##..##...
...##..##..##..##...
....................
```

Hand (OFF), 20×20, as rendered from the MDI 7.4.47 `hand-pointing-up` glyph at 20 px. The finger points up, there is no button, and the small detached bar is the wrist/cuff. `gesture-tap`, `gesture-tap-hold`, and `gesture-tap-box` were rejected because each draws a button above the finger.

```
....................
....................
..........##........
..........##........
..........##........
..........##........
..........##........
.......#####........
.....#######........
....########........
....########.###....
....###########.....
....##########......
....#########.......
......#####.........
....................
.....######.........
....#######.........
....#######.........
....................
```

### Transport (play / pause status)

| Playback state | Icon | MDI name | Codepoint | Appearance |
|---|---|---|---|---|
| `playing` | ▶ | `mdi-play` | F040A | filled triangle pointing right |
| `paused` | ⏸ | `mdi-pause` | F03E4 | two vertical bars |
| `idle`, `off`, unavailable | ⏹ | `mdi-stop` | F04DB | filled square |

Source: `sensor.jukeslot_34_playback_state`.

### Shuffle

| Play Mode | Icon | MDI name | Codepoint | Appearance |
|---|---|---|---|---|
| `Random` | 🔀 | `mdi-shuffle` | F049D | two crossing arrows |
| `Normal` | ⇄̸ | `mdi-shuffle-disabled` | F049E | crossing arrows with a slash |
| `Random Enhanced` | ✨ | `mdi-auto-fix` | F0068 | wand with sparkles |

Source: the device-local `select.jukeslot_34_play_mode` (`id(play_mode).current_option()`), read directly in the display lambda. This is the same entity the device web page changes, so the icon updates on the next 1 s render without a round trip to Home Assistant. Any value other than `Random` or `Random Enhanced`, including unknown, shows the shuffle-off glyph.

Spotify has three user-facing shuffle states: Off, Shuffle, and Smart Shuffle (Enhanced). Only Off and Shuffle can be controlled through the Spotify Web API. `smart_shuffle` appears in playback-state responses as a read-only field, and there is no API parameter or endpoint to enable or disable it. Home Assistant's core Spotify integration also exposes only the boolean `shuffle_set` service.

In Jukeslot, the `enhanced` icon is driven by the Play Mode select, not by a verified Smart Shuffle state. The audio for Random Enhanced is ordinary shuffle-on. To get true Smart Shuffle, enable it in the Spotify app itself. The display shows the selected mode so the box still communicates intent.

### Repeat

| Repeat state | Icon | MDI name | Codepoint | Appearance |
|---|---|---|---|---|
| `all` | ⟳ | `mdi-repeat` | F0456 | two arrows in a loop |
| `one` | 🔂 | `mdi-repeat-once` | F0458 | loop with a small 1 |
| `off` | ↻̸ | `mdi-repeat-off` | F0457 | loop with a slash |

Source: `sensor.jukeslot_34_repeat_state`, from the player's `repeat` attribute or the per-box repeat helper.

## Fallback behaviour

If Home Assistant is unreachable, the imported transport and repeat states are empty, so those two icons show stop and repeat-off. This is deliberate: the display never claims playback when it cannot verify it. The auto-mode and shuffle icons do not depend on Home Assistant: they read the device-local switch and select directly and stay accurate even when the API connection is down.

## Optimistic display

The status screen reacts before Home Assistant confirms an action. Each optimistic value has a 5 s safety expiry and is cleared the moment the matching imported state changes.

- Play/Stop short press: the transport icon flips immediately to the opposite of what the screen currently shows (playing becomes paused, otherwise playing). The imported `playback_state` clears it when it changes. If no real state arrives, the icon returns to the imported or neutral state after 5 s.
- Tag appearance: the playlist line reads `Reading...` immediately instead of the old cartridge name or `No cartridge`. The imported `matched_name` clears it when it changes. If no name arrives, the line falls back to the normal `Unconfigured` or current-name logic after 5 s.
- Volume: already local and immediate. The bar reads the stored device volume and never waits for Home Assistant.
- If Home Assistant is disconnected, every optimistic value expires after 5 s and the screen returns to the neutral fallback rather than pretending.

## Screen 3 — Volume (transient, button-driven)

Shown in place of the status screen only while a Forward or Backward hold is ramping the volume. It is hidden on release. The provisioning and connecting screens keep priority. The level is the device-owned stored volume, restored across reboots and held in the `stored_volume` global. The bar and the ramp read and write that value only, so the bar moves with the 0.01 per second step and never waits for a Home Assistant round trip. A fresh device starts at 0.5. The device pushes the stored value to the target player whenever a real target appears or changes.

```
┌──────────────────────────────┐
│     jukeslot-34.local        │
│ ──────────────────────────── │
│           Volume             │
│  ┌────────────────────────┐  │
│  │██████████              │  │
│  └────────────────────────┘  │
│            48%               │
└──────────────────────────────┘
```

- Title bar: identical to the status screen, device name plus `.local`, centred at y=0, divider at y=13.
- `Volume`: `font_small`, centred at y=18.
- Bar outline: x=8 to x=119, y=34 to y=47.
- Fill: inset 2 px, x=10 to x=117, y=36 to y=45, width proportional to the level and clamped to the 108 px inner width.
- Percentage: `font_small`, centred at y=51, rounded to the nearest whole percent.

## Screen 4 — Boot self-test

Shown once per boot, for 2 seconds, after Wi-Fi connects. It is not shown again on reconnect. The provisioning and connecting screens take priority, so it appears only once the status screen would have appeared.

```
┌──────────────────────────────┐
│     jukeslot-34.local        │
│ ──────────────────────────── │
│ Reader            OK         │
│ Buttons           OK         │
│ LED               OK         │
│ OLED              OK         │
│ Wi-Fi       OK 10.55.41.57   │
└──────────────────────────────┘
```

- Title bar: identical to the status screen.
- Rows in `font_tiny` at y=16, 24, 32, 40, 48. Label left, status right.
- Reader: `OK` when the MFRC522 VersionReg reads `0x91` or `0x92`. Otherwise `FAIL` plus the raw hex byte, for example `FAIL 00`.
- Buttons: `OK` when `USE_BINARY_SENSOR` is compiled, `N/A` when the button package is not in the build.
- LED: `OK` when `USE_LIGHT` is compiled, `N/A` otherwise.
- OLED: always `OK`.
- Wi-Fi: `OK` plus the IPv4 address when it fits, otherwise just `OK`.
- The reader failure does not block anything. The normal status screen takes over after the 2 seconds.

## Icon font

The icons come from `firmware/fonts/materialdesignicons-webfont.ttf`. Only the ten used glyphs are compiled into the firmware. The auto-mode cartridge is drawn with display primitives and uses no font glyph, while the manual hand uses `mdi-hand-pointing-up` (F0A55). License: `firmware/fonts/LICENSE.mdi`.

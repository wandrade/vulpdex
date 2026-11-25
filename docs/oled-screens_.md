# Jukeslot OLED Screens

128×64 SSD1306, monochrome, I2C address 0x3C. The display refreshes every 250 ms. Fonts:

| Font | Size | Use |
|---|---:|---|
| `font_small` | 10 px | Titles, screen headings, selected user row |
| `font_tiny` | 8 px | Labels, SSID, password, user rows, caption |
| `font_icons` | 20 px | Status icons |
| `font_logo` | 36 px | Home Assistant logo |

## Screen priority

The display lambda checks the screens in this order. The first match wins.

| Priority | Screen | Condition |
|---:|---|---|
| 1 | Provisioning | `wifi_screen == 0` |
| 2 | Connecting | `wifi_screen == 1` |
| 3 | User menu | `user_menu_open` |
| 4 | Brightness | `config_held && brightness_mode` |
| 5 | Volume | `volume_ramp_active || millis() < volume_screen_until` |
| 6 | Home Assistant link | `!ha_connected` |
| 7 | Status | All other cases |

`wifi_screen` has three values. It is `0` before the first successful Wi-Fi connection, `1` when the device has saved credentials but no IP address, and `2` when Wi-Fi is connected. The user menu, brightness, volume, and Home Assistant link screens are not `wifi_screen` values. They replace the status screen while their condition holds.

## Provisioning

Shown before the device has completed a Wi-Fi connection.

```
┌──────────────────────────────┐
│ Wi-Fi setup                  │
│ ──────────────────────────── │
│ SSID                         │
│ jukeslot                     │
│ PASS                         │
│ <ap_password>                │
│ 192.168.4.1                  │
└──────────────────────────────┘
```

| Element | Position | Font | Value |
|---|---|---|---|
| `Wi-Fi setup` | x=0, y=0 | `font_small` | Fixed title |
| Divider | y=13 | line | |
| `SSID` | x=0, y=16 | `font_tiny` | Fixed label |
| AP name | x=0, y=25 | `font_tiny` | The `device_name` substitution, `jukeslot` in the base flash |
| `PASS` | x=0, y=37 | `font_tiny` | Fixed label |
| AP password | x=0, y=46 | `font_tiny` | `ap_password` from `firmware/secrets.yaml` |
| Portal address | x=0, y=56 | `font_tiny` | `192.168.4.1` |

The AP runs during provisioning. Joining it does not change the screen. The screen changes when the device joins the configured network.

## Connecting

Shown when the device has saved credentials but does not yet have an IP address.

```
┌──────────────────────────────┐
│ Connecting...                │
│ ──────────────────────────── │
│ SSID                         │
│ <saved SSID>                 │
│                              │
│ Please wait                  │
└──────────────────────────────┘
```

| Element | Position | Font | Value |
|---|---|---|---|
| `Connecting...` | x=0, y=0 | `font_small` | Fixed title |
| Divider | y=13 | line | |
| `SSID` | x=0, y=16 | `font_tiny` | Fixed label |
| Saved SSID | x=0, y=25 | `font_tiny` | `wifi_ssid` from `firmware/secrets.yaml` |
| `Please wait` | x=0, y=42 | `font_tiny` | Fixed text |

## User menu

Shown while Play/Stop is held for at least 0.6 seconds, when at least one user entry is populated.

```
┌──────────────────────────────┐
│   ●  01  Ada                 │
│      02  Bert                │
│      03  Cora                │
│      04  Dev                 │
│      05  Eli                 │
└──────────────────────────────┘
```

- The menu lists populated entries from `user_01` through `user_12`. Empty, `unknown`, `unavailable`, and `none` entries are skipped.
- The selected entry is the third row, printed in `font_small`. The rows around it use `font_tiny`.
- Each row shows the two-digit entry number at x=10 and the display label at x=26.
- A filled dot marks the selected row at x=4, vertically centred in that row. Radius 2.
- Row y positions are 0, 11, 22, 36, and 47.
- The label is the text after the first `|` in `entity_id|display label`. An entry with an empty label shows its number only.
- With fewer than five entries, each entry is shown once, the selected entry stays in the middle, and the rows fill outward.
- The list wraps through the populated entries. Forward selects the next entry, Backward selects the previous entry.
- If no entry is populated, the menu does not open and the hold has no effect.
- Release selects the highlighted entry, publishes it through `sensor.current_user`, and closes the menu.

## Brightness

Shown while Config is held. Holding Config alone enables the screen after 0.6 seconds. Pressing Forward or Backward while Config is held enables it immediately. Forward and Backward change the level by five points every 50 ms. Holding Config alone shows the current level without changing it.

```
┌──────────────────────────────┐
│     jukeslot-887360.local    │
│ ──────────────────────────── │
│          Brightness          │
│  ┌────────────────────────┐  │
│  │██████████              │  │
│  └────────────────────────┘  │
│            48%               │
└──────────────────────────────┘
```

| Element | Position | Font | Value |
|---|---|---|---|
| Title | centred at x=64, y=0 | `font_small` | `App.get_name()` plus `.local` |
| Divider | y=13 | line | |
| `Brightness` | centred at x=64, y=18 | `font_small` | Fixed heading |
| Bar outline | x=8 to 119, y=34 to 47 | rectangle | |
| Bar fill | x=10 to 117, y=36 to 45 | rectangle | `led_brightness` percent of the 108 px inner width |
| Percentage | centred at x=64, y=51 | `font_small` | `led_brightness`, rounded to a whole percent |

The bar follows the `number.<prefix>_led_brightness` value. Releasing Config ends the mode. The screen gives way to the volume screen, the Home Assistant link screen, or the status screen on the next frame.

## Volume

Shown while a Forward or Backward hold is ramping the volume, and for two seconds after an external volume change is adopted.

```
┌──────────────────────────────┐
│     jukeslot-887360.local    │
│ ──────────────────────────── │
│            Volume            │
│  ┌────────────────────────┐  │
│  │██████████              │  │
│  └────────────────────────┘  │
│            48%               │
└──────────────────────────────┘
```

| Element | Position | Font | Value |
|---|---|---|---|
| Title | centred at x=64, y=0 | `font_small` | `App.get_name()` plus `.local` |
| Divider | y=13 | line | |
| `Volume` | centred at x=64, y=18 | `font_small` | Fixed heading |
| Bar outline | x=8 to 119, y=34 to 47 | rectangle | |
| Bar fill | x=10 to 117, y=36 to 45 | rectangle | `stored_volume` percent of the 108 px inner width |
| Percentage | centred at x=64, y=51 | `font_small` | `stored_volume`, rounded to a whole percent |

The level is the device-owned stored volume, not a value read back from Home Assistant. A Forward or Backward hold changes it by 0.02 every 200 ms. A fresh device starts at 0.5. The device pushes the stored value to the target player whenever a real target appears or changes.

## Home Assistant link

Shown when Wi-Fi is up but the device has no Home Assistant API client.

```
┌──────────────────────────────┐
│           ███        ● · ·   │
│          ██ ██      ·     ·  │
│           ███       ·     ·  │
│           ███        · · ·   │
│  Connecting to Home Assistant│
└──────────────────────────────┘
```

| Element | Position | Font | Value |
|---|---|---|---|
| Home Assistant logo | centred at x=32, y=8 | `font_logo` | MDI `home-assistant`, codepoint `F07D0` |
| Spinner | centre (96,26), radius 16 | primitives | Eight dots, one revolution per second |
| Caption | centred at x=64, y=50 | `font_tiny` | `Connecting to Home Assistant` |

The spinner phase is `millis() / 125`, so it completes one revolution per second. The leading dot has radius 3, the next two radius 2, and the trailing five radius 1.

`ha_connected` starts false and becomes true when either:

- An ESPHome API client whose `client_info` contains `Home Assistant` connects.
- The heartbeat GET to `ha_heartbeat_url` returns HTTP 200.

It becomes false when either:

- That same API client disconnects.
- The heartbeat fails twice in a row.

The heartbeat runs every 3 seconds. One failed request does not change the screen. A tool, script, or test client does not set `ha_connected` through the API trigger. Only a client whose name contains `Home Assistant`, or a successful heartbeat, sets it.

## Status

The normal screen.

```
┌──────────────────────────────┐
│     jukeslot-887360.local    │
│ ──────────────────────────── │
│ Friday Night                 │
│          Werner              │
│ ──────────────────────────── │
│   ▣     ▶      ⇄      ⟳     │
└──────────────────────────────┘
```

| Element | Position | Font | Value |
|---|---|---|---|
| Title | centred at x=64, y=0 | `font_small` | `App.get_name()` plus `.local` |
| Divider | y=13 | line | |
| Playlist name | x=0, y=15 | `font_small` | Slot name for the active tag, marqueed when wider than 128 px |
| User label | centred at x=64, y=27 | `font_tiny` | Selected user's display label, left-trimmed to fit 128 px |
| Divider | y=38 | line | |
| Icon row | y=44 | `font_icons` | Auto, transport, shuffle, repeat |

### Playlist name

The device resolves the name locally from the slot table. It does not wait for Home Assistant.

- If a tag is on the reader, the device scans the 32 `NN_rfid` fields for an exact match.
- When the matching slot has a name, that name is shown.
- When the matching slot has no name, the line reads `Unconfigured`.
- When no tag is present, the line reads `Choose your cartridge`.

A name wider than 128 px marquees right to left at about 25 px per second. The x position is `128 - (millis() / 40) % (128 + text_width)`. A name that fits is printed at x=0.

### User label

The label comes from the selected entry in `user_01` through `user_12`, not from the cartridge slot.

- The entry is `entity_id|display label`. The label is the text after the first `|`.
- When the label is empty, the entity id is used with the `media_player.` prefix removed.
- If the selected entry is empty, no user line is printed.
- The label is trimmed from the left until it fits within 128 px at `font_tiny`.

## Status icons

The four icons share a row at y=44. Each is 20 px wide.

| Position | Icon | x | Source | Meaning |
|---|---|---:|---|---|
| 1 | Auto mode | 6 | `switch.<prefix>_auto_play_stop`, device-local | Cartridge mode or manual mode |
| 2 | Transport | 38 | Optimistic Play/Stop state, then `sensor.<prefix>_playback_state` | Playing, paused, idle |
| 3 | Shuffle | 70 | `select.<prefix>_play_mode`, device-local | Shuffle off, shuffle, Random Enhanced |
| 4 | Repeat | 102 | `sensor.<prefix>_repeat_state` | Repeat all, one, off |

### Auto mode

| `auto_play_stop` | Icon | Appearance |
|---|---|---|
| ON | Cartridge | Drawn with display primitives in the 20×20 box |
| OFF, unknown | Hand | MDI `hand-pointing-up`, codepoint `F0A55` |

The cartridge is drawn as a black shell with a disc window punched out of it. The CD is negative space: a white window, a one-pixel ring, and a spindle dot. The hand is a glyph with the index finger up and no button.

### Transport

| Playback state | Icon | MDI name | Codepoint |
|---|---|---|---|
| `playing` | Play triangle | `mdi-play` | `F040A` |
| `paused` | Pause bars | `mdi-pause` | `F03E4` |
| Any other state | Stop square | `mdi-stop` | `F04DB` |

A Play/Stop short press sets an optimistic state for up to 5 seconds. The real `playback_state` clears it as soon as it changes. If no real state arrives, the icon returns to the imported state after 5 seconds.

### Shuffle

| Play Mode | Icon | MDI name | Codepoint |
|---|---|---|---|
| `Normal` | Shuffle disabled | `mdi-shuffle-disabled` | `F049E` |
| `Random` | Shuffle | `mdi-shuffle` | `F049D` |
| `Random Enhanced` | Sparkles | `mdi-auto-fix` | `F0068` |

The icon follows the device-local Play Mode select, so it updates on the next 250 ms frame without a Home Assistant round trip. Random Enhanced is a local mode. It does not change Spotify's shuffle setting, because Smart Shuffle is read-only in the Spotify Web API.

### Repeat

| Repeat state | Icon | MDI name | Codepoint |
|---|---|---|---|
| `all` | Repeat | `mdi-repeat` | `F0456` |
| `one` | Repeat once | `mdi-repeat-once` | `F0458` |
| `off` | Repeat off | `mdi-repeat-off` | `F0457` |

The repeat state comes from the player's `repeat` attribute or the per-box repeat helper in Home Assistant.

## Fallback behaviour

When Home Assistant is unreachable, the imported transport and repeat states are unavailable or empty. The transport shows stop and repeat shows off. The display never claims playback it cannot verify.

The auto-mode and shuffle icons read device-local entities directly, so they stay accurate without Home Assistant. The volume screen reads the device-owned volume and also stays accurate.

## Icon font

The icons come from `firmware/fonts/materialdesignicons-webfont.ttf`. The firmware compiles the ten status glyphs plus the `home-assistant` logo at `F07D0`. The cartridge is drawn with primitives and uses no glyph. License: `firmware/fonts/LICENSE.mdi`.

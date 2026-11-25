# Jukeslot OLED Screens

128×64 SSD1306, monochrome, I2C address 0x3C. The display refreshes every 250 ms. Fonts:

| Font | Size | Use |
|---|---:|---|
| `font_small` | 10 px | Titles, screen headings, status lines |
| `font_tiny` | 8 px | Labels, SSID, password, inner menu rows |
| `font_menu_selected` | 12 px | Selected menu row |
| `font_menu_outer` | 7 px | Outer menu rows |
| `font_icons` | 20 px | Status icons |
| `font_logo` | 36 px | Home Assistant logo |

## Screen priority

The display lambda checks the screens in this order. The first match wins.

| Priority | Screen | Condition |
|---:|---|---|
| 1 | Provisioning | `wifi_screen == 0` |
| 2 | Connecting | `wifi_screen == 1` |
| 3 | Acknowledgement menu | `ack_active`, through `user_menu_open` or `device_menu_open` |
| 4 | User menu | `user_menu_open` |
| 5 | Device menu | `device_menu_open` |
| 6 | Brightness | `millis() < brightness_until` |
| 7 | Volume | `volume_ramp_active || millis() < volume_screen_until` |
| 8 | No free slot | `millis() < reject_screen_until` |
| 9 | Boot splash | `millis() < splash_until` |
| 10 | Home Assistant link | `!ha_connected` |
| 11 | Status | All other cases |

`wifi_screen` has three values. It is `0` before the first successful Wi-Fi connection, `1` when the device has saved credentials but no IP address, and `2` when Wi-Fi is connected. The acknowledgement menu, the menus, brightness, volume, no-free-slot, splash, and Home Assistant link screens are not `wifi_screen` values. They replace the status screen while their condition holds.

The acknowledgement menu sets `user_menu_open` or `device_menu_open` while `ack_active` holds, so it draws through the same branch as the menu it mirrors. It sits above brightness, volume, no free slot, splash, the Home Assistant link screen, and status. The rejection screen and the red blink outrank it.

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

## Acknowledgement menu

Shown when a cartridge whose playlist starts with `user:` or `device:` is inserted, when the matching registry has at least one populated entry.

The menu uses the user menu layout for `user:` and the device menu layout for `device:`. It is driven by the device, not by a button hold.

- The device waits 500 ms after the tag read so Home Assistant can write the new number, then opens the matching menu.
- The menu starts at the first populated entry and advances one populated entry every 250 ms. It stops at the entry number in `text.<prefix>_user` or `text.<prefix>_device`. When that number is empty or names an unpopulated entry, the animation stops at the first populated entry.
- The selected entry holds for one second. The menu then closes and the status screen returns.
- The menu is read-only. Forward and Backward do not scroll it, and release does not commit. Any button press ends the animation and then takes its normal action.
- The LED blinks green twice, 250 ms on and 250 ms off, at the current brightness. The blink starts with the menu.
- A rejection takes precedence. It cancels a running acknowledgement menu and its green blink, and a rejection in progress suppresses a new acknowledgement.
- When the matching registry has no populated entries, no menu opens.

## User menu

Shown while Play/Stop is held for at least 0.6 seconds, when at least one user entry is populated.

```
┌──────────────────────────────┐
│      01  Ada                 │
│      02  Bert                │
│   ●  03  Cora                │
│      04  Dev                 │
│      05  Eli                 │
└──────────────────────────────┘
```

- The menu lists populated entries from `user_01` through `user_12`. Empty, `unknown`, `unavailable`, and `none` entries are skipped.
- The selected entry is the middle row. It uses `font_menu_selected` and shows a filled dot at x=4, vertically centred at y+6, radius 2.
- Each row shows the two-digit entry number at x=10 and the display label at x=26. The selected row shows `● 03 Cora`. Other rows show `03 Cora`.
- The label is the text after the first `|` in `entity_id|display label`. An entry with an empty label shows its number only.
- Row y positions are 3, 12, 23, 38, and 49. The selected row uses `font_menu_selected`. The rows immediately above and below use `font_tiny`. The outer rows use `font_menu_outer`.
- With fewer than five entries, each entry is shown once, the selected entry stays in the middle, and the rows fill outward. An empty row in the five-row window shows `-` at x=10.
- The list wraps through the populated entries. While the hold menu is open, Forward selects the next entry, Backward selects the previous entry.
- If no entry is populated, the menu does not open and the hold has no effect.
- Release of the hold selects the highlighted entry, writes its number to `text.<prefix>_user`, and closes the menu.

## Device menu

Shown while Config is held for at least 0.6 seconds, when at least one device entry is populated.

```
┌──────────────────────────────┐
│      01  Kitchen             │
│      02  Office              │
│   ●  03  Living Room         │
│      04  Bedroom             │
│      05  Patio               │
└──────────────────────────────┘
```

- The layout, row positions, fonts, dot, number column, and label column match the user menu.
- The menu lists populated entries from `device_01` through `device_12`, which hold Spotify Connect source names. Empty, `unknown`, `unavailable`, and `none` entries are skipped.
- The selected row shows `● 03 Living Room`. Other rows show `03 Living Room`.
- An empty row in the five-row window shows `-` at x=10.
- Forward and Backward move through the populated entries, wrapping, while the hold menu is open.
- If no entry is populated, the menu does not open and the hold has no effect.
- Release of the hold writes the selected number to `text.<prefix>_device` and closes the menu.

## Brightness

Shown for about one second after a Play/Stop double tap. The double tap cycles the LED brightness 0 → 50 → 100 → 0.

```
┌──────────────────────────────┐
│     jukeslot-887360.local    │
│ ──────────────────────────── │
│          Brightness          │
│  ┌────────────────────────┐  │
│  │██████████              │  │
│  └────────────────────────┘  │
│            50%               │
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

The screen reads the `number.<prefix>_led_brightness` value after the double tap changes it. It gives way when `brightness_until` expires.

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

## No free slot

Shown when a tag is read that matches no slot and all 32 RFID fields are in use.

```
┌──────────────────────────────┐
│         No free slot         │
│                              │
│        74-10-37-94           │
│                              │
└──────────────────────────────┘
```

| Element | Position | Font | Value |
|---|---|---|---|
| `No free slot` | centred at x=64, y=20 | `font_small` | Fixed text |
| Tag UID | centred at x=64, y=38 | `font_tiny` | The rejected tag |

The screen stays for three seconds. The LED also flashes red twice, and the package raises **Jukeslot: no free slots**. The screen and the red blink outrank the acknowledgement menu and its green blink.

## Boot splash

Shown for four seconds after the first Home Assistant API client connects in a boot.

```
┌──────────────────────────────┐
│                              │
│     jukeslot-887360.local    │
│                              │
│         192.168.1.42         │
│                              │
└──────────────────────────────┘
```

| Element | Position | Font | Value |
|---|---|---|---|
| Device address | centred at x=64, y=20 | `font_small` | `App.get_name()` plus `.local` |
| IPv4 address | centred at x=64, y=38 | `font_small` | The device's Wi-Fi IP address |

The splash runs once per boot. `splash_shown` locks it after the first Home Assistant connection, and `splash_until` holds the deadline. If Home Assistant never connects, the splash does not appear.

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
│        Friday Night          │
│     Song Title - Artist      │
│ Werner            Kitchen    │
│ ──────────────────────────── │
│   ▣     ▶      ⇄      ⟳     │
└──────────────────────────────┘
```

| Element | Position | Font | Value |
|---|---|---|---|
| Cartridge line | centred at x=64, y=0, or scrolling | `font_small` | Slot name, `Random: <chosen>`, or `Resume: <context>` |
| Now playing | centred at x=64, y=13, or scrolling | `font_small` | `song - artist` from `sensor.<prefix>_now_playing` |
| User label | left at x=0, y=26 | `font_small` | Selected user entry label, clipped to the left half |
| Device label | right at x=127, y=26 | `font_small` | Selected device source name, clipped to the right half |
| Divider | y=41 | line | |
| Icon row | y=44 | `font_icons` | Auto, transport, shuffle, repeat |

### Cartridge name

The device resolves the name locally from the slot table. It does not wait for Home Assistant.

- If a tag is on the reader, the device scans the 32 `NN_rfid` fields for an exact match.
- When the matching slot has a name, that name is shown.
- When the matching slot has no name, the line reads `Unconfigured`.
- When no tag is present, the line reads `Choose your cartridge`.
- A slot name wider than 128 px is shortened from the right and ends with `..`. Any cartridge line that is not a `Random:` or `Resume:` line stays centred under this rule and never scrolls.
- A `random` cartridge replaces the line with `Random: <chosen name>` from `sensor.<prefix>_random_pick`. If the sensor is empty, the slot name is used and is shortened, not scrolled.
- A `resume` cartridge replaces the line with `Resume: <context>` from `sensor.<prefix>_resume_context` when the combined text fits 128 px. When it does not fit, the prefix is dropped and the context is shown alone. The context is the first non-empty of the matched player's `media_playlist`, `media_album_name`, `media_artist`, and `media_title`. If the sensor is empty, the slot name is used and is shortened, not scrolled.
- Both reserved lines are centred when they fit. When they overflow, they marquee right to left at 25 px per second.

### Now playing

`<prefix>_now_playing` is the current song title and artist as `song - artist` while the matched player is playing. The line is blank when no cartridge is present, when nothing is playing, or when Home Assistant supplies no title or artist.

A line that fits is centred at y=13. A wider line scrolls continuously right to left at 20 px per second, entering at the right edge and leaving at the left edge, clipped to y=13 through y=26.

### User and device labels

- The user label comes from the selected entry in `user_01` through `user_12`, chosen by the two-digit number in `text.<prefix>_user`.
- The label is the text after the first `|` in `entity_id|display label`. When the label is empty, the entity id is used with the `media_player.` prefix removed.
- The device label comes from the selected entry in `device_01` through `device_12`, chosen by the two-digit number in `text.<prefix>_device`.
- The user label is printed at the left edge and clipped to x=0 through x=62.
- The device label is right-aligned at x=127 and clipped to x=66 through x=128.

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

When Home Assistant is unreachable, the imported transport, repeat, and now-playing states are unavailable or empty. The transport shows stop, repeat shows off, and the song line is blank. The display never claims playback it cannot verify.

The auto-mode and shuffle icons read device-local entities directly, so they stay accurate without Home Assistant. The user and device labels come from the device registries and also stay accurate. The volume and brightness screens read device-owned values.

## Icon font

The icons come from `firmware/fonts/materialdesignicons-webfont.ttf`. The firmware compiles the ten status glyphs plus the `home-assistant` logo at `F07D0`. The cartridge is drawn with primitives and uses no glyph. License: `firmware/fonts/LICENSE.mdi`.

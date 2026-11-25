# Jukeslot OLED Screens

128×64 SSD1306, monochrome. Fonts: `font_small` 10 px, `font_tiny` 8 px, `font_icons` 20 px Material Design Icons.

## Screen map

| Screen | When |
|---|---|
| 0 Provisioning | The device has never been provisioned with Wi-Fi credentials |
| 1 Connecting | The device has saved credentials and is trying to reach that network |
| 2 Status | Connected to the saved network |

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
│      ▶       ⟳       ⇄       │
└──────────────────────────────┘
```

- Title: the device's own name plus `.local`, centered horizontally. For this device that is `jukeslot-34.local`.
- Playlist name from `sensor.jukeslot_34_matched_name`, or `No cartridge`. Truncated at 20 characters.
- If a tag is present but its slot has no name yet, the line reads `Unconfigured`.
- Icons at x=17, 54, 91 and y=38, each 20 px.

## Icon states

The three icon positions are transport, repeat, and shuffle, left to right.

### Transport (play / pause status)

| Playback state | Icon | MDI name | Codepoint | Appearance |
|---|---|---|---|---|
| `playing` | ▶ | `mdi-play` | F040A | filled triangle pointing right |
| `paused` | ⏸ | `mdi-pause` | F03E4 | two vertical bars |
| `idle`, `off`, unavailable | ⏹ | `mdi-stop` | F04DB | filled square |

Source: `sensor.jukeslot_34_playback_state`.

### Repeat

| Repeat state | Icon | MDI name | Codepoint | Appearance |
|---|---|---|---|---|
| `all` | ⟳ | `mdi-repeat` | F0456 | two arrows in a loop |
| `one` | 🔂 | `mdi-repeat-once` | F0458 | loop with a small 1 |
| `off` | ↻̸ | `mdi-repeat-off` | F0457 | loop with a slash |

Source: `sensor.jukeslot_34_repeat_state`, from the player's `repeat` attribute or the per-box repeat helper.

### Shuffle

| Shuffle state | Icon | MDI name | Codepoint | Appearance |
|---|---|---|---|---|
| `on` | 🔀 | `mdi-shuffle` | F049D | two crossing arrows |
| `off` | ⇄̸ | `mdi-shuffle-disabled` | F049E | crossing arrows with a slash |
| `enhanced` | ✨ | `mdi-auto-fix` | F0068 | wand with sparkles |

Source: `sensor.jukeslot_34_shuffle_state`, from the player's `shuffle` attribute or the play-mode select.

Spotify has three user-facing shuffle states: Off, Shuffle, and Smart Shuffle (Enhanced). Only Off and Shuffle can be controlled through the Spotify Web API. `smart_shuffle` appears in playback-state responses as a read-only field, and there is no API parameter or endpoint to enable or disable it. Home Assistant's core Spotify integration also exposes only the boolean `shuffle_set` service.

In Jukeslot, the `enhanced` icon is driven by the Play Mode select, not by a verified Smart Shuffle state. The audio for Random Enhanced is ordinary shuffle-on. To get true Smart Shuffle, enable it in the Spotify app itself. The display shows the selected mode so the box still communicates intent.

## Fallback behaviour

If Home Assistant is unreachable, the imported states are empty, so the status screen shows stop, repeat-off, and shuffle-off. This is deliberate: the display never claims playback when it cannot verify it.

## Icon font

The icons come from `firmware/fonts/materialdesignicons-webfont.ttf`. Only the eight used glyphs are compiled into the firmware. License: `firmware/fonts/LICENSE.mdi`.

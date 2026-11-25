# Jukeslot — Build Guide

A physical jukebox. Place a 13.56 MHz RFID cartridge on the reader and a mapped Spotify playlist plays on the selected speaker. The controller, power, speaker, and Spotify account are the platform. The RC522 reader is the only required peripheral. The OLED, RGB LED, and buttons are optional.

Step-by-step setup is in `docs/usage_.md`. The screen reference is in `docs/oled-screens_.md`.

## Repository layout

| Path | Contents |
|---|---|
| `firmware/` | ESPHome firmware, split into a required core and optional packages |
| `homeassistant/templates/` | Source templates the generator fills |
| `homeassistant/packages/` | Generated package for one box, ready to copy into Home Assistant |
| `homeassistant/dashboards/` | Generated Lovelace dashboard for one box |
| `tools/new_box.py` | Renders the Home Assistant package and dashboard for one box |
| `hardware/3d-models/` | Enclosure, cartridge, and bracket 3D models |
| `hardware/wiring/` | Wiring diagrams, pinouts, and photos |
| `hardware/bom/` | Bill of materials and sourcing notes |
| `docs/` | Setup, screen reference, and future-feature notes |
| `tests/` | Test plans and verification results |

## Hardware

### Required platform

| Component | Purpose | Notes |
|---|---|---|
| ESP32-C3 SuperMini | Controller and Wi-Fi | One per box. The full build uses 13 GPIOs. |
| Mini RC522 RFID reader | Reads the cartridge tag | **The only required peripheral.** 3.3 V only, SPI, 13.56 MHz. Never 5 V. |
| 13.56 MHz tags, one per playlist | The cartridge | MIFARE Classic, MIFARE Ultralight, or NTAG. A 125 kHz EM4100 tag will not read. |
| 5 V USB power supply | Power | |
| Spotify Connect speaker | Audio output | One per box. |
| Spotify account | Playback engine | Premium is required for playback control. One account cannot stream to two devices at once. |

### Optional add-ons

| Component | Purpose | Notes |
|---|---|---|
| SSD1306 128×64 I2C OLED | Status display | I2C address 0x3C, shared bus on GPIO4 and GPIO5. |
| Discrete RGB LED, 3 channels | Status colour | GPIO0, GPIO1, and GPIO21 through current-limiting resistors. Active high. Polarity is the `led_invert` substitution in `firmware/jukeslot.yaml`. |
| Four direct buttons | Play/Stop, Forward, Backward, Config | Active low to GND with internal pull-ups. GPIO3, GPIO2, GPIO9, and GPIO8. |
| PCF8574 I2C expander | Five button inputs | Address 0x21. Do not use a PCF8574A, whose 0x38–0x3F range can collide with the OLED at 0x3C. |
| Second ESP32 running Spotify Connect bridge firmware | Exposes a normal Bluetooth speaker as a Spotify Connect source | Optional, separate firmware from this repository. It must appear as a Spotify source in Home Assistant. |
| Second Spotify account and speaker | Concurrent playback on a second box | Optional. Required only when two boxes must play different music at once. |

### Spotify output

- **Native Spotify Connect speaker:** set the box's Target Speaker to the speaker's source name.
- **Normal Bluetooth speaker:** run the separate Spotify Connect bridge firmware, pair the bridge to the speaker, and set the box's Target Speaker to the bridge's Spotify source name. The bridge is a separate device from the jukebox ESP32.

The box selects the speaker by the `source` name Spotify reports in `source_list`. Set the name exactly, including case and spacing.

## Minimal build

The core package works with the RC522 alone. With Auto Play/Stop on, placing a cartridge starts its playlist on the mapped speaker, and removing it for two seconds pauses playback. Play Mode and Auto Play/Stop are controlled from Home Assistant. Manual play and pause come from Home Assistant or from moving the cartridge.

A minimal build has no OLED, no RGB LED, and no buttons.

## Firmware assembly

`firmware/jukeslot.yaml` is the build entry point:

```yaml
packages:
  # Required: the RC522 reader and the Home Assistant-facing entities.
  core: !include jukeslot-core.yaml

  # Optional: uncomment only what you installed.
  oled: !include jukeslot-oled.yaml
  rgb: !include jukeslot-rgb.yaml
  # buttons: !include jukeslot-buttons-expander.yaml

  # Use this instead of the expander only on a board with spare pins:
  buttons_direct: !include jukeslot-buttons-direct.yaml
```

The default file includes `core`, `oled`, `rgb`, and `buttons_direct`. Comment out a package when its hardware is absent. To use the expander, comment out `buttons_direct` and include `buttons`.

| File | Contents |
|---|---|
| `firmware/jukeslot-core.yaml` | Wi-Fi, API, OTA, I2C, SPI, RC522, active tag sensor, current user sensor, Play Mode, Auto Play/Stop, Target Speaker, user registry, slot fields, web server |
| `firmware/jukeslot-oled.yaml` | SSD1306 128×64 display |
| `firmware/jukeslot-rgb.yaml` | Three-channel RGB status LED |
| `firmware/jukeslot-buttons-direct.yaml` | Four direct-GPIO buttons and their gestures |
| `firmware/jukeslot-buttons-expander.yaml` | Five PCF8574 button inputs |

Copy `firmware/secrets.example.yaml` to `firmware/secrets.yaml` and fill in the Wi-Fi, API, OTA, and fallback-AP secrets.

### Flash a new board

`name_add_mac_suffix: true` appends the last six hex digits of the chip MAC to `device_name`. The runtime device name is `jukeslot-<suffix>`, for example `jukeslot-887360`. The Home Assistant entity prefix is the same name with hyphens changed to underscores, `jukeslot_887360`.

Flash with two substitutions:

- `device_name`: the base name, `jukeslot`. The MAC suffix is added at runtime, so do not include it here or the name gets it twice.
- `device_slug`: the final entity prefix, `jukeslot_<suffix>`. The firmware imports `sensor.<device_slug>_playback_state`, `sensor.<device_slug>_repeat_state`, `sensor.<device_slug>_target_player`, and `sensor.<device_slug>_volume_level`, so this value must match the prefix Home Assistant creates.

Read the MAC over USB with `esptool read-mac`, take the last six hex digits in lower case, and run:

```bash
esphome -s device_name jukeslot -s device_slug jukeslot_887360 compile firmware/jukeslot.yaml
esphome -s device_name jukeslot -s device_slug jukeslot_887360 upload firmware/jukeslot.yaml
```

Add `--device <host or port>` to the upload command when ESPHome cannot pick the transport itself.

A plain `esphome compile firmware/jukeslot.yaml` uses the neutral defaults `device_name: jukeslot` and `device_slug: jukeslot`. The runtime name still gets the MAC suffix, but `device_slug` stays at `jukeslot` and does not match the Home Assistant prefix, so the device's imported sensors do not resolve. Set both substitutions for every real box.

Home Assistant fixes entity ids when the ESPHome integration entry is created. Set the final name before the first add, and regenerate the Home Assistant package with the same name:

```bash
python3 -I tools/new_box.py --name jukeslot-887360 --players media_player.spotify_<name>
```

## Optional hardware detection

The firmware keeps running when optional hardware is absent:

- **RGB LED absent:** the three GPIOs toggle with nothing connected. There is no error and no visible effect.
- **OLED absent:** the display component logs an I2C setup error, the device keeps running, and the display stays blank.
- **PCF8574 absent:** the expander and its button inputs are unavailable. The device keeps running.
- **Direct buttons absent:** the GPIO inputs stay pulled up and no gesture fires.

The I2C bus scans at boot (`scan: true`). The log lists `0x3C` when the OLED is present and `0x21` when the expander is present.

ESPHome cannot conditionally enable built-in components at runtime. Include only the packages for hardware that is installed.

## Pin map

| Signal | GPIO | Notes |
|---|---|---|
| I2C SDA | GPIO4 | OLED at 0x3C and optional PCF8574 at 0x21 share the bus |
| I2C SCL | GPIO5 | |
| RC522 SCK | GPIO6 | |
| RC522 MOSI | GPIO7 | |
| RC522 MISO | GPIO20 | UART0 pin, free because the logger uses USB-Serial/JTAG |
| RC522 CS | GPIO10 | Must stay on a GPIO. It is toggled for every SPI transaction. |
| RC522 RST | tied to 3.3 V | Wire to 3.3 V, not to a GPIO. |
| RGB red | GPIO0 | PWM |
| RGB green | GPIO1 | PWM |
| RGB blue | GPIO21 | PWM |
| Play/Stop button | GPIO3 | Direct, active low, internal pull-up |
| Forward button | GPIO2 | Direct, active low, internal pull-up |
| Backward button | GPIO9 | Direct, active low, internal pull-up |
| Config button | GPIO8 | Direct, active low, internal pull-up |

The I2C bus is compiled into the core even when no OLED or expander is installed, so GPIO4 and GPIO5 are always reserved.

### RC522 reset tied to 3.3 V

Tie the RC522 `RST` pin directly to 3.3 V so the reader is always enabled. This frees GPIO3 for the Play/Stop button. The chip self-resets on power-up, and the reader works normally. The only loss is the ability to reset a hung reader from software without power-cycling the board. If a reader stops responding, unplug the box.

### Reader timing

| Setting | Value | Location |
|---|---|---|
| SPI clock | 10 MHz | `rc522_spi.data_rate` in `firmware/jukeslot-core.yaml` |
| Tag poll | 50 ms | `rc522_spi.update_interval` |
| Tag removal hold | 250 ms | `on_tag_removed` delay and `last_tag_ms` check |
| Display refresh | 250 ms | `display.update_interval` in `firmware/jukeslot-oled.yaml` |
| Home Assistant playback refresh | about 2.5 s while playing | `fast playback refresh` automation |

The device publishes `none` on the active tag sensor after 250 ms without a tag. The Home Assistant automation treats `none` for two seconds as a cartridge removal.

### Button behaviour

The four direct buttons run their gesture logic on the device.

| Button | Tap | Hold |
|---|---|---|
| Play/Stop | Toggles playback through the Home Assistant automation. If a player is playing on this box's speaker, pause it. Otherwise start the cartridge's playlist, or resume the last-started mapping when there is no cartridge. | At least 0.6 s opens the user menu of registered accounts. Forward and Backward move between them. Release selects the user and closes the menu. |
| Forward | Next track on the target player. | At least 0.6 s ramps the stored box volume up by 0.02 every 200 ms, about 10 points per second. |
| Backward | Previous track on the target player. | At least 0.6 s ramps the stored box volume down by 0.02 every 200 ms. |
| Config | Single press cycles Play Mode Normal ↔ Random. Double press cycles repeat off → all → one → off. | A modifier. Holding it for at least 0.6 s shows the Brightness screen. Config plus Forward or Backward changes LED brightness by 100 points per second, a full 0-100 sweep in one second. Holding Config alone changes no value. |

- The Forward and Backward volume ramps are suppressed while the user menu is open or Config is held.
- Holding Config for at least 0.6 s shows the Brightness screen. Config plus Forward or Backward changes brightness by five points every 50 ms. Releasing Config ends the mode.
- Auto Play/Stop is changed from Home Assistant only.
- Random Enhanced is selected from Home Assistant. The Config button cycles only Normal and Random.

Play/Stop stays in Home Assistant because it needs the cartridge slot mapping and the last-started playlist. The device exposes a momentary `Play/Stop Button` entity for a short press, so a hold never reaches the automation. Forward, Backward, and Config send their service calls from the device, which requires the ESPHome integration option **Allow the device to perform Home Assistant actions**.

The box owns its volume. `stored_volume` is a device global with `restore_value: true`, so the level survives a reboot. A fresh device starts at 0.5. The volume screen and the Forward/Backward ramps read and write that global. Whenever a target player appears or changes, including at boot, the device pushes the stored value with `media_player.volume_set`. A change made from Spotify or the speaker is adopted back into the global when no ramp is active and at least 1.5 seconds have passed since the last ramp step. The volume screen shows for two seconds after an adopted change.

### Pin budget

| Build | GPIOs |
|---|---:|
| Minimal: RC522 and I2C bus | 6 |
| RC522, RGB, and I2C | 9 |
| RC522, RGB, OLED, and PCF8574 buttons | 9 (OLED and buttons share I2C) |
| RC522, RGB, OLED, and four direct buttons | 13 |

## Home Assistant

Home Assistant has no substitution system, so each box gets its own generated package and dashboard.

Generate both files from the repository root:

```bash
python3 -I tools/new_box.py --name jukeslot-887360 --players media_player.spotify_<name>
```

`--name` must match the runtime ESPHome device name exactly, hyphen for hyphen. `--players` takes one or more Spotify `media_player` entity ids, separated by commas. The generator's default players are placeholders, so pass the real ids.

The command writes:

- `homeassistant/packages/jukeslot_887360.yaml`
- `homeassistant/dashboards/jukeslot_887360_dashboard.yaml`

Install the package:

1. Copy the generated package into the Home Assistant `packages/` directory.
2. Enable packages in `configuration.yaml` if they are not enabled:

   ```yaml
   homeassistant:
     packages: !include_dir_named packages
   ```

3. Restart Home Assistant. Packages are read at startup and the reload services do not pick them up.
4. Add the ESPHome integration after the package is installed. Use the device name or IP, port 6053, and the `api_encryption_key` from `firmware/secrets.yaml`.

The package provides:

- A speaker dropdown filled from the Spotify players' `source_list`, plus the speaker already stored on the box.
- `sensor.<prefix>_slot_map`, composed from the three fields of all 32 slots.
- Current-user-driven playback. The target player is `sensor.<prefix>_current_user`, falling back to the last player in `input_text.<prefix>_last_player`.
- The follow-user automation that moves playback when the selected user changes.
- A fast refresh of the Spotify players about every 2.5 seconds while music is playing.
- `sensor.<prefix>_volume_level` and `sensor.<prefix>_target_player` for the device.
- `script.<prefix>_set_slot` and `script.<prefix>_register_user`.

### Entity contract

The generated package expects these entities from the ESPHome device. `<prefix>` is the device name with hyphens changed to underscores.

| Entity | Purpose |
|---|---|
| `sensor.<prefix>_active_rfid_tag` | UID of the tag on the reader, uppercase hex with hyphens, or `none` |
| `text.<prefix>_target_speaker` | Exact Spotify Connect source name |
| `select.<prefix>_play_mode` | `Normal`, `Random`, or `Random Enhanced` |
| `switch.<prefix>_auto_play_stop` | Cartridge-driven playback |
| `number.<prefix>_led_brightness` | 0–100. Exists only with the RGB package. |
| `sensor.<prefix>_current_user` | Entity id of the selected player |
| `text.<prefix>_select_user` | Selects a registered user by entity id |
| `text.<prefix>_user_01` … `_user_12` | User registry, `entity_id\|display label` |
| `text.<prefix>_01_rfid`, `_01_name`, `_01_playlist` … `_32_*` | Slot fields |
| `binary_sensor.<prefix>_play_stop_button` | Momentary Play/Stop pulse for a short press |

The direct-button build also exposes `binary_sensor.<prefix>_forward_button`, `_backward_button`, and `_config_button`. The expander build exposes `_play_stop_button`, `_next_button`, `_previous_button`, `_shuffle_button`, and `_repeat_button`.

### Slot data

Each slot has three text fields, numbered `01` through `32`:

| Field | Max length | Contents |
|---|---:|---|
| `NN_rfid` | 64 | Tag UID, uppercase hex with hyphens, for example `74-10-37-94` |
| `NN_name` | 64 | Name shown on the OLED |
| `NN_playlist` | 255 | Spotify reference, stored canonically as `<type>:<id>` |

The device stores the fields and they are the only copy. There is no fourth user field. Playback uses the selected current user. The `set_slot` script uppercases the RFID field.

The playlist field accepts:

- A full Spotify link, with or without `?si=` parameters.
- A `spotify:` URI.
- `<type>:<id>`, for example `album:4aawyAB9vmqN3uQ7FjRGTy`.
- A bare ID, which becomes `playlist:<id>`.

The accepted types are `playlist`, `album`, `artist`, `track`, `show`, and `episode`. The device rewrites an accepted value to `<type>:<id>`. An unknown type is rejected, and the field keeps its previous value.

The firmware guards slot writes:

- A write during the first five seconds after boot is dropped and the last-good value is restored.
- An empty write over a non-empty field is dropped and the last-good value is restored.
- Internal repair writes bypass the guard.

The guard logs one warning per field per boot.

### Users

The registry has twelve entries, `user_01` through `user_12`, each stored as `entity_id|display label`. They are empty by default.

The Home Assistant **Register me** action runs `script.<prefix>_register_user`. It resolves a player in this order:

1. The optional `player` field passed to the script.
2. The `user_players` map in the script, keyed by the logged-in Home Assistant user id.
3. No player, which raises a persistent notification.

It finds the first empty registry entry, writes `entity_id|label`, selects that user by writing the same player to `text.<prefix>_select_user`, and raises a notification. If the player is already registered, it stops. If all twelve entries are full, it raises a notification.

The selected user is chosen from the Play-hold menu and persisted across reboots. The menu lists registered entries only, and it does not open when the registry is empty. Home Assistant can also select a registered user by writing that player's entity id to `text.<prefix>_select_user`. An empty value clears the selection. `sensor.<prefix>_current_user` publishes the selected entity id. When the selected user changes while a cartridge is on the reader and music is playing, the follow-user automation pauses the old player, selects the source on the new player, and starts the same playlist.

### Dashboard

The generated dashboard has two views:

- **Main:** Now playing, Config, the Register me button when no user is selected, and a block with the Cartridges table and the Names and Playlist editors.
- **Advanced:** RFID, Name, Users, Current user, Playlist, and Target speaker.

The Names and Playlist editors are `auto-entities` rows over the slots that hold an RFID. Tapping a row edits that slot's text entity in the dialog. The Cartridges table is read-only and shows the slot number, name, and playlist ID.

The dashboard requires the `auto-entities` custom Lovelace card. Version 1.16.1 is installed locally as a Lovelace module.

## Device web page

The firmware serves a local configuration page at `http://jukeslot-<suffix>.local/` or the device IP. It exposes the device's entities:

- Play Mode
- Auto Play/Stop
- Target Speaker
- Active RFID Tag
- Current User
- Select User
- LED Brightness, when the RGB package is included
- User 01 through User 12
- Slot 01 RFID, Name, and Playlist through Slot 32
- Play/Stop, Forward, Backward, and Config button states, when the direct-button package is included

The slot values are stored on the device, so editing them from the web page or from Home Assistant updates the same fields. The page is optional, and Home Assistant remains the main configuration surface.

During provisioning the box raises the AP named by the `device_name` substitution, which is `jukeslot` in the base flash. The device is reachable at `jukeslot-<suffix>.local` on the network.

## Device behaviour

- Play Mode has three options. The Config button cycles Normal and Random. Random Enhanced is selected from Home Assistant.
- Random Enhanced is a device-local mode. It shows the auto-fix icon and the blue LED family. It does not change Spotify's shuffle setting, because Smart Shuffle is read-only in the Spotify Web API.
- LED colour is automatic. White when playback is not `playing`, cyan for Normal, purple for Random, and blue for Random Enhanced. Brightness comes from `number.<prefix>_led_brightness`, and zero means off. The light entity is internal and is only the actuator.
- The LED breathes on a 2 second sine between 70% and 100% and drifts through three tones of its family on a 6 second cycle. White breathes without drifting.
- A Play/Stop short press sets an optimistic LED colour and transport state. The real playback state clears them.
- The box owns its volume. The stored value is restored across reboots, pushed to a new target player, and adopted back from external changes when no ramp is active and at least 1.5 seconds have passed since the last ramp step.
- Playback and mapping errors go to persistent notifications, never the LED.
- Playback started outside the automation does not update the last-started mapping.
- When a new cartridge maps to a different player while Auto Play/Stop is on, any player already playing to that speaker is paused first.
- With no cartridge, a paused player resumes with `media_play`, and an idle player starts from the retained last playlist.
- One box per player and per speaker for this build.
- Cartridge removal uses a two second debounce in Home Assistant. The device clears the active tag after 250 ms.
- An unrecognized tag is written into the next empty slot's RFID field with the name and playlist empty. A persistent notification names the slot.
- A cartridge with a name but no playlist does not start. The automation raises a mapping error.

## Known caveats

- The RC522 is 3.3 V only. Powering it from 5 V damages it.
- The OLED and PCF8574 share the I2C bus. Keep the expander address away from 0x3C.
- The C3 SuperMini has no spare non-strapping pins once the full build is wired. GPIO2, GPIO3, GPIO8, and GPIO9 are strapping pins. Check the boot strapping before moving a signal onto them. GPIO9 is the BOOT pin, and holding Backward during power-up drops the board into download mode. GPIO8 drives the onboard RGB LED on some SuperMini revisions.
- Home Assistant fixes entity ids when the ESPHome integration entry is created. Renaming the device later does not rename the entities.
- Spotify may not support `repeat_set` on every player. The box controls repeat through that service.
- One Spotify account cannot stream to two Spotify Connect devices at once.
- The firmware targets ESPHome 2026.x.

# Jukeslot — Setup and Usage

Jukeslot is a physical jukebox for Spotify. A 13.56 MHz RFID cartridge sits on a PN532 reader. The reader returns up to two tags, so a user tag and a media cartridge can sit on the antenna together. The reader identifies the cartridge, the firmware maps it to a Spotify reference, and Home Assistant starts that playlist on the selected Spotify Connect speaker. The cartridge is the physical handle, the reader is the input, and the speaker is the output.

The device owns the cartridge table, the user and device registries, the selections, the play mode, the LED, and its volume. Home Assistant owns the Spotify calls, the mapping automation, the registry refresh, and the dashboard. The in-depth reference is [docs/guide_.md](docs/guide_.md).

## What you need

The required platform is an ESP32-C3 SuperMini, a PN532 13.56 MHz reader, one MIFARE Classic S50 tag per cartridge, a 5 V USB supply, a Spotify Connect speaker, and a Spotify account with Premium. One account cannot stream to two Connect devices at once, so two boxes playing different music need two accounts and two speakers.

| Part | Role | Notes |
|---|---|---|
| ESP32-C3 SuperMini | Controller and Wi-Fi | The firmware targets the `esp32-c3-devkitm-1` board with ESP-IDF. |
| PN532 NFC RFID V3 module | Reads the cartridges | SPI. SCK GPIO6, MOSI GPIO7, MISO GPIO20, SS/CS GPIO10. VCC 5 V, GND common. DIP switch 1 off, switch 2 on. |
| 13.56 MHz tags | One per cartridge | MIFARE Classic S50. The reader returns up to two tags at once, so one user cartridge and one media cartridge can be paired. A 125 kHz tag will not read. |
| 5 V USB supply | Power | |
| Spotify Connect speaker | Audio output | The box selects it by its Spotify source name. |
| Spotify Premium account | Playback | Required for play, pause, skip, volume, and source selection. |
| Home Assistant | Control plane | With the ESPHome and Spotify integrations. |

Optional hardware:

| Part | Role | Notes |
|---|---|---|
| SSD1306 128×64 OLED | Status display | I2C address 0x3C on GPIO4 and GPIO5. |
| 15-pixel 5 V WS2812B strip | Status colour | RGB 5050, 144 pixels per metre, cut to 15 individually addressable pixels. Single data line on GPIO21. Use a dedicated 5 V 1 A supply with a common ground, a 74AHCT125 level shifter, a 330 Ω series resistor on data, and a capacitor across the strip. |
| Five direct buttons | Play/Stop, Backward, Forward, Random, Repeat | Play/Stop GPIO0, Backward GPIO1, Forward GPIO2, Random GPIO3, Repeat GPIO8. Active low to GND with internal pull-ups. |

Reader wiring summary:

| PN532 pin | Connects to |
|---|---|
| SCK | GPIO6 |
| MOSI | GPIO7 |
| MISO | GPIO20 |
| SS/CS | GPIO10 |
| VCC | 5 V |
| GND | GND, common with the ESP and the OLED |

Before first power-up:

1. Mount the PN532 and the OLED.
2. Wire SCK to GPIO6, MOSI to GPIO7, MISO to GPIO20, SS/CS to GPIO10, VCC to 5 V, and GND to common ground.
3. Set the DIP switch to SPI: switch 1 off, switch 2 on. If the silkscreen numbering differs, check the module's printed table.
4. Power the board.

The module reads the selector only at power-up, so a DIP change needs a power cycle. GPIO9 is the BOOT pin and is unused by this build. The OLED alone stays on I2C GPIO4 and GPIO5 at address 0x3C, so the reader can no longer affect the display. Full wiring is in [`hardware/wiring/README_.md`](hardware/wiring/README_.md).

The bill of materials, wiring notes, and enclosure models live in [`hardware/bom/README_.md`](hardware/bom/README_.md), [`hardware/wiring/README_.md`](hardware/wiring/README_.md), and [`hardware/3d-models/README_.md`](hardware/3d-models/README_.md). The tag mapping worksheet is [`docs/tag-mapping-template_.csv`](docs/tag-mapping-template_.csv).

The OLED and the direct buttons both use the LED Brightness number from the RGB package. Include `rgb` whenever `oled` or `buttons_direct` is included. Core alone is a valid minimal build.

## Flash a box

### Prerequisites

1. Copy `firmware/secrets.example.yaml` to `firmware/secrets.yaml` and fill in `wifi_ssid`, `wifi_password`, `api_encryption_key`, `ota_password`, and `ap_password`. The real file stays local and is ignored by Git.
2. Install ESPHome 2026.11.1 or a compatible release. The flash script relies on the global `-s` substitution option, which must come before the `compile` or `upload` subcommand.
3. Install `esptool` to read a MAC over USB. Install `avahi-browse` if you want automatic OTA discovery over mDNS.
4. Run every command from the repository root.

### How the MAC suffix names the box

`name_add_mac_suffix: true` in `firmware/jukeslot-core.yaml` appends the last six hex digits of the chip MAC to the base name at runtime. A board whose MAC ends in `887360` becomes `jukeslot-887360`. The Home Assistant entity prefix is the same name with hyphens replaced by underscores, `jukeslot_887360`.

Two substitutions control this:

| Substitution | Value | Meaning |
|---|---|---|
| `device_name` | `jukeslot` | The base name. Never include the suffix here, or ESPHome appends it twice. |
| `device_slug` | `jukeslot_887360` | The final entity prefix. The firmware imports its Home Assistant sensors with this prefix. |

> **The name is fixed before Home Assistant first sees the box.** Home Assistant creates entity ids when the ESPHome integration entry is created. Renaming the device later does not rename the entities. Set the final name on the first flash. If the name is wrong, reflash with the correct substitutions, regenerate the package, remove the ESPHome integration entry, and add the box again.

### Flash with the script

`tools/flash_box.sh` derives the suffix, prints the box identity, and runs the compile and upload with the correct substitutions.

```bash
tools/flash_box.sh
tools/flash_box.sh --serial --port /dev/ttyACM0
tools/flash_box.sh --host jukeslot-887360.local
tools/flash_box.sh --mac aa:bb:cc:dd:ee:ff --dry-run
```

With no transport option, the script prefers OTA when exactly one Jukeslot is reachable over mDNS. Otherwise it uses the only serial port. It refuses to guess when more than one box is reachable.

| Option | Effect |
|---|---|
| `--port PORT` | Use this serial port. Implies `--serial`. |
| `--host HOST` | Reach the box at this hostname or IP. Implies `--ota`. |
| `--serial` | Force serial. |
| `--ota` | Force OTA. Uses `--host`, or the only reachable Jukeslot. |
| `--mac MAC` | Use this MAC instead of reading it. |
| `--suffix HEX` | Use this suffix instead of reading a MAC. |
| `--players LIST` | Spotify `media_player` ids used only in the printed Home Assistant command. |
| `--esphome PATH` | Path to the ESPHome executable. |
| `--esptool PATH` | Path to the esptool executable. |
| `--no-upload` | Compile but do not flash. |
| `--dry-run` | Print the commands without building or flashing. |

The flash script's default `--players` value is a development account. Pass your own ids. The script prints the matching `tools/new_box.py` command with the derived name.

The equivalent manual commands are:

```bash
esphome -s device_name jukeslot -s device_slug jukeslot_887360 compile firmware/jukeslot.yaml
esphome -s device_name jukeslot -s device_slug jukeslot_887360 upload firmware/jukeslot.yaml --device /dev/ttyACM0
```

A plain `esphome compile firmware/jukeslot.yaml` leaves `device_slug` at `jukeslot`, which does not match the Home Assistant prefix. Always set both substitutions for a real box.

### Add the box to Home Assistant

1. Open **Settings → Devices & Services → Add Integration** and choose **ESPHome**.
2. Enter the host (`jukeslot-<suffix>.local` or the IP), port `6053`, and the `api_encryption_key` from `firmware/secrets.yaml`.
3. Open the integration entry, choose **Configure**, and enable **Allow the device to perform Home Assistant actions**. Forward, Backward, Repeat, and the volume ramp send service calls from the device. Without this option those calls are rejected.

The box serves its own entity page at `http://jukeslot-<suffix>.local/` or the device IP. The page is optional. Home Assistant remains the main configuration surface.

## Generate the Home Assistant package and dashboard

Home Assistant has no substitution system, so each box gets its own package and dashboard. Generate them from the repository root after the player entities exist.

```bash
python3 -I tools/new_box.py --name jukeslot-887360 --players media_player.spotify_first,media_player.spotify_second
```

| Argument | Meaning |
|---|---|
| `--name` | The runtime ESPHome name, for example `jukeslot-887360`. Lowercase letters, digits, and single hyphens only. |
| `--players` | Comma-separated Spotify `media_player` entity ids. At least one is required. The defaults are placeholders. |
| `--display-name` | Optional human label. Defaults to `Jukeslot <suffix>`. |

The generator writes:

- `homeassistant/packages/jukeslot_887360.yaml`
- `homeassistant/dashboards/jukeslot_887360_dashboard.yaml`

The prefix is the name with hyphens changed to underscores.

Install the package:

1. Copy `homeassistant/packages/jukeslot_887360.yaml` into the `packages/` directory of the Home Assistant configuration.
2. Enable packages in `configuration.yaml` if they are not already enabled:

   ```yaml
   homeassistant:
     packages: !include_dir_named packages
   ```

3. Restart Home Assistant. Packages are read at startup. The reload services do not create package entities.
4. Confirm the package sensors appear in **Developer Tools → States**, for example `sensor.jukeslot_887360_slot_map`, `sensor.jukeslot_887360_matched_player`, and `sensor.jukeslot_887360_registered_users`.

Install the dashboard:

1. Open **Settings → Dashboards**, choose **Add dashboard**, then **New dashboard from scratch**.
2. Enter a title and a URL, for example `jukeslot-887360`.
3. Open the dashboard, choose **Edit dashboard**, open the three-dot menu, and choose **Raw configuration editor**.
4. Replace the contents with the generated dashboard YAML and save.

The Cartridge config rows and the Advanced editors use the `custom:auto-entities` Lovelace card. Install it as a Lovelace resource before using those cards. The Cartridges table is a markdown card.

## First run

### Register a user

The box needs a Spotify player for each person. The package resolves the caller's player from a `user_players` map in the generated package. The map is copied from `homeassistant/templates/jukeslot_package.yaml.tmpl`.

```yaml
user_players:
  "<home-assistant-user-id>":
    player: media_player.spotify_<name>
    name: "First Last"
    short: "First"
```

- `player` is the person's Spotify entity. A person with an empty player cannot register.
- `name` supplies the label. The label is the first word unless `short` is set.
- `short` is optional and overrides the first word.

To find a Home Assistant user id, render this in **Developer Tools → Template**:

```jinja
{% for p in states.person %}
{{ p.name }}: {{ p.attributes.user_id }}
{% endfor %}
```

The **Register me** button is visible only while no user is registered. It calls `script.<prefix>_register_user` with the logged-in user. The script fills the lowest free entry from `user_01` through `user_12` and raises **Jukeslot: user registered**. It does not change the current selection. Select the person from the **User** dropdown or hold Play/Stop to open the user menu.

If the player is already registered, the script refreshes its label in place and raises the notification. If all twelve entries are full, it raises **Jukeslot: user list full**. A caller with no map entry and no explicit player raises **Jukeslot: user not registered**.

After the first user is registered, add further people by running `script.<prefix>_register_user` from **Developer Tools → Actions** while logged in as that person.

### Set up cartridges

Each of the 32 slots holds three text fields:

| Field | Entity | Max length | Contents |
|---|---|---:|---|
| RFID | `text.<prefix>_NN_rfid` | 64 | Tag UID, uppercase hex with hyphens |
| Name | `text.<prefix>_NN_name` | 64 | Label shown on the screen |
| Playlist | `text.<prefix>_NN_playlist` | 255 | Spotify reference or a reserved command |

There is no user field. Playback uses the selected user.

To add a cartridge:

1. Place an unknown tag flat on the reader and hold it still.
2. Home Assistant writes the uppercase UID into the lowest free RFID field, raises **Jukeslot: new cartridge**, and stops. The first placement never starts playback.
3. Fill the slot's name and playlist. Use the dashboard **Cartridge config** card, edit the text entities directly, or run `script.<prefix>_set_slot`:

   ```yaml
   slot: "3"
   value: "74-10-37-94|Friday Night|playlist:37i9dQZF1DXcBWIGoYBM5M"
   ```

   The value is `rfid|name|playlist`. The script trims the fields and stores the RFID in uppercase.
4. Lift the cartridge off the reader for at least 750 ms and place it again. With a user and a device selected, the playlist starts.

If all 32 RFID fields are full, the device shows **No free slot** for three seconds, pulses the LED red, and the package raises **Jukeslot: no free slots**.

The playlist field accepts:

- A full Spotify link, with or without query parameters. The device strips the query and stores the canonical form.
- A `spotify:` URI.
- `<type>:<id>`, for example `album:4aawyAB9vmqN3uQ7FjRGTy`.
- A bare id, which becomes `playlist:<id>`.

The accepted types are `playlist`, `album`, `artist`, `track`, `show`, and `episode`. The device stores the value as `<type>:<id>` with no `spotify:` prefix. An unknown type is rejected and the field keeps its previous value.

The four reserved commands are described below. Write them in lowercase.

### Pick a device

Devices are the Spotify Connect sources the box can start playback on. The package fills `device_01` through `device_24` from the union of the configured players' `source_list` attributes. New source names take the lowest free number. Existing numbers are never rewritten by a poll, and removed entries leave gaps.

Choose a device from the **Device** dropdown in the dashboard Config card, or hold Random for at least 0.6 seconds to open the device menu. The dropdown shows `NN - Name`, with ` (offline)` appended when the stored name is absent from every current source list.

There is no automatic device selection. Pick one explicitly. With a user selected, a box with no selected device refuses playback and shows **No device selected** on the OLED.

The stored name must match the Spotify Connect source name exactly, including case and spacing. If the list is empty, start playback on the speaker from the Spotify app, then reopen the dashboard. A device that stays absent for 14 days is pruned from the registry. If it returns, it takes the lowest free number.

## Everyday use

### Place a cartridge

- Placing a configured cartridge with a valid user, device, and playlist starts playback.
- Lifting it off for at least 750 ms pauses any player that is playing to the selected device.
- A cartridge with no name shows **Unconfigured**. A cartridge with a name but no playlist does not start and raises **Jukeslot: playback refused**.
- A cartridge whose playlist is a reserved command runs that command instead of treating the value as a Spotify reference.

### Two tags at once

The PN532 returns up to two tags in one poll. The firmware publishes both UIDs, both kinds, and the tag count. Home Assistant applies the selection rule.

A pair is one user tag plus one other cartridge. A user tag is a cartridge whose playlist starts with `user:` or `device:`. The other cartridge is normally a media cartridge.

- Both tags present. If the user tag differs from the current selection, the box switches to the user or device it names and resumes or continues whatever that user was playing. The other tag behaves normally.
- One tag present. The behaviour is exactly the single-tag behaviour described above.
- Two music tags or two user tags. Home Assistant ignores one tag and keeps the existing user and playlist. If both tags differ from the current selection, it takes one and replaces the current value.
- Presence hysteresis. A tag counts as present for 750 ms after its last successful read, so an intermittent second tag does not flap the selection.

When a pair is present, the user tag owns line one of the OLED. The media cartridge does not replace the `User:` or `Device:` form.

### Playlist field formats

| Input | Stored form | Starts playback |
|---|---|---|
| `https://open.spotify.com/playlist/37i9...?si=abc` | `playlist:37i9...` | Yes |
| `spotify:album:4aawy...` | `album:4aawy...` | Yes |
| `track:4aawy...` | `track:4aawy...` | Yes |
| `37i9dQZF1DXcBWIGoYBM5M` | `playlist:37i9dQZF1DXcBWIGoYBM5M` | Yes |
| `resume` | `resume` | Runs the command |
| `random` | `random` | Runs the command |
| `user:Werner` | `user:Werner` | Runs the command |
| `device:Kitchen` | `device:Kitchen` | Runs the command |

### The four reserved commands

| Command | Effect |
|---|---|
| `resume` | Resumes the selected user's player from where it stopped. Does nothing if it is already playing. |
| `random` | Picks one music cartridge uniformly at random and starts its playlist. |
| `user:<name or number>` | Switches the selected user. Does not start a playlist. |
| `device:<name or number>` | Switches the selected device. Does not start a playlist. |

`resume` needs a current user. Without one it raises **Jukeslot: no current user**. `random` needs at least one music cartridge, meaning a slot with an RFID and a real Spotify reference. Without one it raises **Jukeslot: no music cartridge**. A `user:` or `device:` miss raises **Jukeslot: unknown user** or **Jukeslot: unknown device** and changes nothing. The selected user and device use the same numbers as the registries: `01` through `12` for users and `01` through `24` for devices. A name argument is matched case-insensitively against the display label or the source name.

Inserting a `user:` or `device:` cartridge pulses the LED green once and then holds solid green while the cartridge stays on the reader. The OLED shows `User: <label>` or `Device: <name>` on line one. There is no on-screen menu animation for the command.

### Buttons

| Button | Tap | Hold |
|---|---|---|
| Play/Stop | Play or pause immediately. | Opens the user menu after 0.6 s. |
| Backward | Previous track on the target player. | Ramps volume down 10 percent per second. |
| Forward | Next track on the target player. | Ramps volume up 10 percent per second. |
| Random | Cycles Play Mode Normal ↔ Random. | Opens the device menu after 0.6 s. |
| Repeat | Cycles repeat off → all → one → off. | Enters LED configure after 0.6 s. While held, Forward brightens and Backward dims the LED 10 percent per second. |

Play/Stop has no tap counter and no double-tap brightness. Brightness is changed with Repeat held and Forward or Backward.

While the user menu or device menu is open, Forward and Backward scroll the menu. Track skip and the volume ramp are suppressed. While Repeat is held for LED configure, Forward and Backward adjust brightness instead of skipping or ramping volume. Releasing the held button commits the highlighted menu entry only when the selection moved. If the relevant registry is empty, the menu does not open. A button press also clears a warning screen.

Play/Stop stays in Home Assistant because it needs the cartridge mapping and the last-started playlist. The device exposes a momentary **Play/Stop Button** entity for a short tap. Forward, Backward, and Repeat send their service calls from the device and need **Allow the device to perform Home Assistant actions**.

### LED

The status light is a 5 V WS2812B RGB 5050 strip cut to fifteen individually addressable pixels. Every LED has its own controller IC, so all fifteen animate independently. The count is the `led_count` substitution in `firmware/jukeslot.yaml`, set to 15. A shorter strip needs only that number changed. The extra pixel bytes are simply not consumed by a shorter strip. A longer strip leaves pixels beyond `led_count` dark.

Each LED runs the same palette and the same breathing and drift, but with its own random rate, phase, and drift offset generated at boot. The rate stays within plus or minus 8 percent of the base period, and the phase and drift offset cover a full period. The bounds keep the strip reading as one installation while the pixels look independent. The palette is unchanged: cyan for Normal, purple for Random, blue for Random Enhanced, and white when not playing. White breathes with the same per-pixel randomness but does not drift.

The strip runs from a dedicated 5 V supply rated at 1 A or more, with a common ground to the board. Fifteen pixels at full white draw about 900 mA worst case. Do not power the strip from the ESP. Fit a 330 Ω series resistor on the data line and a capacitor across the strip close to the first pixel. A 3.3 V data signal into a 5 V WS2812B strip is marginal, so use a 74AHCT125 or equivalent powered from the same 5 V supply as the strip.

The only LED control is the brightness number, 0 through 100. Zero means off. Colour is automatic:

| State | Colour |
|---|---|
| Not playing | White |
| Playing, Play Mode Normal | Cyan |
| Playing, Play Mode Random | Purple |
| Playing, Play Mode Random Enhanced | Blue |

Each pixel breathes on a 2 second sine between 70% and 100% of the brightness number and drifts through three tones of its family on a 6 second cycle, at its own random rate, phase, and drift offset. White breathes without drifting. A rejected tag pulses red once and then holds solid red. A `user:` or `device:` cartridge pulses green once and then holds solid green. Both pulses are uniform across all fifteen pixels, 250 ms on and 250 ms off, run at full level, and ignore brightness 0. Red outranks green.

The current byte order is GRB. If white still reads wrong after the level fix, the strip's order is not GRB. Do not try orders at random. Report the current order and the colour that appears for pure red, green, and blue, and the correct order will be chosen once.

### Screen at a glance

The OLED is a 128×64 SSD1306 at I2C address 0x3C and refreshes every 250 ms.

| Screen | When it shows |
|---|---|
| Wi-Fi setup | Before the first successful Wi-Fi connection. Shows the AP name, AP password, and `192.168.4.1`. |
| Connecting | Saved credentials but no IP address. Shows the saved SSID. |
| User menu | Play/Stop held, with at least one registered user. |
| Device menu | Random held, with at least one registered device. |
| No free slot | An unknown tag arrived and all 32 RFID fields are full. |
| Warning | The package reported no selected device or an unavailable device. |
| Brightness | While Repeat is held for LED configure. |
| Volume | During a volume ramp or briefly after an external volume change. |
| Boot splash | Four seconds after the first Home Assistant connection in a boot. |
| Home Assistant link | Wi-Fi is up but no Home Assistant client is connected. |
| Status | The normal screen. |

The status screen shows the cartridge line, the now-playing `song - artist` line, the selected user on the left, the selected device on the right, and four icons: cartridge, transport, shuffle, and repeat. Command cartridges show `User:`, `Device:`, `Random:`, or `Resume:` on line one. When a user tag and a media cartridge are both present, the user tag owns line one. Only those command lines scroll when they are too wide. An ordinary cartridge name is shortened with `..` instead.

See [docs/guide_.md](docs/guide_.md) for the exact layout, priority order, marquee speeds, clipping rules, and icon behaviour.

## Troubleshooting

| Symptom | Check |
|---|---|
| No entities after adding the integration | Check the host, port, encryption key, and ESPHome log. If the name is wrong, remove the entry, reflash with the correct `device_name` and `device_slug`, regenerate the package, and add the box again. |
| Forward, Backward, or Repeat does nothing | Enable **Allow the device to perform Home Assistant actions** in the ESPHome integration options. |
| Brightness does not change | Hold Repeat, then tap or hold Forward to brighten or Backward to dim. |
| A cartridge is detected but nothing plays | Check the selected user, the selected device, the slot playlist, and Spotify Premium. Read the persistent notification for the exact refusal. |
| Register me is missing | At least one user is already registered. Run `script.<prefix>_register_user` from Developer Tools while logged in as the person to add. |
| User dropdown shows `--` | No user is registered. Use Register me or the registration script. |
| Device dropdown shows `--` | No device is registered or selected. Start playback on the speaker from the Spotify app, then reopen the dashboard and pick the device. |
| Device shows `(offline)` | Its stored name is absent from every player's `source_list`. Start playback on it from Spotify so it reappears. |
| OLED shows `Unconfigured` | The tag is on the reader but its slot has no name. Fill the name field. |
| OLED shows `Insert cartridge` | The reader does not see a tag. Check placement and the PN532 wiring. |
| A second tag is ignored | Check the pair rule. Two music tags or two user tags resolve to one tag, and the existing user and playlist stay. Place one user tag and one media cartridge for a pair. |
| A slot write is ignored | The write arrived during the first five seconds after boot, tried to empty a non-empty field, or used an unknown playlist type. Check the ESPHome log. |
| A slot number changed after an edit | The ordering pass re-packs slots by class about 500 ms after the last edit. The cartridge moved as a unit. |
| No free slot | All 32 RFID fields are full. Remove a cartridge or clear a slot before adding another. |
| The build fails with `oled` or `buttons_direct` included | Include the `rgb` package. Both optional packages use the LED Brightness number. |
| The strip flickers, latches a wrong colour, or resets when all pixels turn on | Check the common ground, the capacitor, the 330 Ω data resistor, and the 5 V 1 A supply. A 5 V WS2812B strip expects a clean 5 V data signal, so 3.3 V from GPIO21 is marginal without a 74AHCT125 level shifter. |
| The AP is not visible | The ESP32-C3 is 2.4 GHz only. The AP name is the base `device_name`, `jukeslot`. |
| The OLED shows the Home Assistant link screen despite a live API connection | Point `ha_heartbeat_url` at the Home Assistant root URL. Two heartbeat failures mark the link down. |

## Further reading

- [docs/guide_.md](docs/guide_.md) — architecture, entity inventory, registry and selection rules, commands, menus, screens, LED, buttons, configuration, Home Assistant, deployment, and limitations.
- [`hardware/bom/README_.md`](hardware/bom/README_.md) — bill of materials and sourcing notes.
- [`hardware/wiring/README_.md`](hardware/wiring/README_.md) — pinouts and wiring.
- [`hardware/3d-models/README_.md`](hardware/3d-models/README_.md) — enclosure and cartridge models.
- [`docs/tag-mapping-template_.csv`](docs/tag-mapping-template_.csv) — cartridge worksheet.
- [`firmware/secrets.example.yaml`](firmware/secrets.example.yaml) — required secrets.
- [`tools/new_box.py`](tools/new_box.py) — package and dashboard generator.
- [`tools/flash_box.sh`](tools/flash_box.sh) — flash helper.

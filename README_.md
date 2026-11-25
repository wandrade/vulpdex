# Jukeslot — Build Guide

A physical jukebox: place a 13.56 MHz RFID cartridge on a reader, and a mapped Spotify playlist plays on a mapped speaker. Buttons and a status LED are optional. The full design, decisions, and open questions live in `ARCHITECTURE_.md`.

## Repository layout

| Path | Contents |
|---|---|
| `README_.md` | This build guide |
| `ARCHITECTURE_.md` | Design, decisions, and open questions |
| `firmware/` | ESPHome firmware, split into a required core and optional packages |
| `homeassistant/packages/` | Generated package for one box, ready to copy into HA |
| `homeassistant/dashboards/` | Generated Lovelace dashboard for one box |
| `homeassistant/templates/` | Source templates the generator fills |
| `tools/` | `flash_box.sh` names, builds, and flashes a board from its MAC; `new_box.py` renders the Home Assistant package and dashboard per box |
| `hardware/3d-models/` | Enclosure, cartridge, and bracket 3D models |
| `hardware/wiring/` | Wiring diagrams, pinouts, and photos |
| `hardware/bom/` | Bill of materials and sourcing notes |
| `docs/` | Build notes, decision records, and reference material |
| `tests/` | Test plans and verification results |
| `comms` | Agent coordination channel, not part of the product |

## Hardware

The only required peripheral is the RC522 reader. The controller, power, speaker, and Spotify account are the platform it runs on. Every other item is optional and can be omitted.

### Required platform

| Component | Purpose | Notes |
|---|---|---|
| ESP32-C3 SuperMini | Controller and Wi-Fi | One per box. Pin map uses 9 GPIOs, with RC522 RST tied to 3.3 V. |
| Mini RC522 RFID reader | Reads the cartridge tag | **The only required peripheral.** 3.3 V only, SPI, 13.56 MHz. Never 5 V. |
| 13.56 MHz tags, one per playlist | The cartridge | MIFARE Classic, MIFARE Ultralight, or NTAG. A 125 kHz EM4100 tag will not read. |
| 5 V USB power supply | Power | |
| Spotify Connect speaker | Audio output | One per box. |
| Spotify account | Playback engine | One per concurrently active box. One account cannot stream to two devices at once. |

### Optional add-ons

| Component | Purpose | Notes |
|---|---|---|
| SSD1306 128×64 I2C OLED | Status display | 2 pins, I2C address 0x3C. GME12864-11 is one such module. |
| Discrete RGB LED, 3 channels | Status colour | 3 PWM pins plus 3 current-limiting resistors. The fitted LED is wired active-high. Polarity is one substitution, `led_invert`, in `firmware/jukeslot.yaml`. |
| Play/Stop button | Manual play, pause, resume | 1 direct GPIO or 1 PCF8574 pin. |
| Next button | Skip forward | |
| Previous button | Skip back | |
| Shuffle button | Toggle shuffle | |
| Repeat button | Cycle repeat off, all, one | Requires Spotify `repeat_set` support. |
| PCF8574 I2C expander | Adds the five buttons when pins are short | Address 0x20–0x27. Do not use a PCF8574A, whose 0x38–0x3F range can collide with the OLED at 0x3C. |
| Second ESP32 running Spotify Connect bridge firmware | Exposes a normal Bluetooth speaker as a Spotify Connect source | Optional. Separate firmware from this repo. Use it when the speaker is not natively Spotify Connect. It appears to Home Assistant as a Spotify source. |
| Second Spotify account + speaker | Concurrent playback on a second jukebox | Optional. Required only if two jukebox boxes must play different music at the same time. |

### Spotify output options

- **Native Spotify Connect speaker:** set the box's Target Speaker to the speaker's source name.
- **Normal Bluetooth speaker:** run the separate ESP32 Spotify Connect bridge firmware, pair the bridge to the speaker, and set the box's Target Speaker to the bridge's Spotify source name. The bridge is a separate device from the jukebox ESP32, and it must appear as a Spotify source in Home Assistant for `select_source` to reach it.

## What the minimal build can do

- Place a cartridge and, with Auto Play/Stop ON, start its playlist on its mapped speaker.
- Remove the cartridge and pause after two seconds.
- Toggle Auto Play/Stop and Play Mode from Home Assistant.
- There are no physical buttons, no RGB LED, and no OLED. Manual play/pause is done from Home Assistant or by moving the cartridge.

Only the RC522 on top of the controller, power, speaker, and account is required. Everything else can be left out.

## Firmware assembly

`firmware/jukeslot.yaml` is the build entry point. It includes the required core and the optional blocks you uncomment:

```yaml
packages:
  core: !include jukeslot-core.yaml
  # Optional: uncomment only what you installed.
  # oled: !include jukeslot-oled.yaml
  # rgb: !include jukeslot-rgb.yaml
  # buttons: !include jukeslot-buttons-expander.yaml
```

| File | Contents |
|---|---|
| `firmware/jukeslot-core.yaml` | Wi-Fi, API, OTA, I2C, SPI, RC522, tag sensor, Play Mode select, Auto Play/Stop switch, Target Speaker text |
| `firmware/jukeslot-oled.yaml` | SSD1306 128×64 display |
| `firmware/jukeslot-rgb.yaml` | Three-channel RGB status LED |
| `firmware/jukeslot-buttons-expander.yaml` | Five buttons on a PCF8574 |
| `firmware/jukeslot-buttons-direct.yaml` | Five buttons on direct GPIOs, for a board with spare pins. Change the `board` substitution and pins. The C3 cannot use this package. |

Copy `firmware/secrets.example.yaml` to `firmware/secrets.yaml` and fill in the Wi-Fi, API, OTA, and fallback-AP secrets.

### Flash a new board

Every board needs its own ESPHome name. That name becomes the Home Assistant
entity prefix, and Home Assistant fixes entity ids when the integration entry is
created, so the name must be correct before the box is added. Do not edit
`device_name` by hand per board.

From the repository root:

```bash
tools/flash_box.sh                      # prefer OTA, else the one serial port
tools/flash_box.sh --serial             # force USB serial
tools/flash_box.sh --port /dev/ttyACM0
tools/flash_box.sh --host jukeslot-<suffix>.local
```

The script:

1. Reads the MAC without erasing flash. Over serial it runs
   `esptool read-mac`. Over OTA it reads the `mac` field of the device's
   `_esphomelib._tcp` mDNS record.
2. Keeps the final two hex characters, the last MAC octet. The first three MAC
   bytes are the Espressif OUI and are identical across boards. The final octet
   is the part that differs per chip. Two hex characters give 256 names: three
   boxes collide with probability about 1.2% (1 in 85), and four boxes about
   2.3% (1 in 43), which is fine for a handful of boxes. If a collision ever
   happens, reflash the second board with `--suffix`.
3. Compiles with `device_name: jukeslot-<suffix>` and
   `device_slug: jukeslot_<suffix>`, using ESPHome's global
   `-s/--substitution` option, then uploads over OTA or serial.
4. Prints the matching Home Assistant package command:

   ```bash
   python3 -I tools/new_box.py --name jukeslot-<suffix> --players media_player.dungeon_spotify_werner
   ```

For a worked example, a board whose MAC ends in `60` becomes `jukeslot-60`,
with entity prefix `jukeslot_60` and the command
`python3 -I tools/new_box.py --name jukeslot-60 --players media_player.dungeon_spotify_werner`.

Run that command and install the package before adding the ESPHome integration
to Home Assistant.

A plain `esphome compile firmware/jukeslot.yaml` uses the neutral defaults
`jukeslot` / `jukeslot`. That compiles, but it is not unique, so use the script
for every real box.

## Optional hardware detection

The firmware degrades safely when optional hardware is absent:

- **RGB LED absent:** the three GPIOs toggle with nothing connected. No error and no effect.
- **OLED absent:** the display component logs an I2C setup error, the device keeps running, and the display stays blank.
- **PCF8574 absent:** the expander and its buttons are unavailable and cannot trigger actions. The device keeps running.

The I2C bus scans at boot (`scan: true`), so the log lists `0x3C` when the OLED is present and `0x21` when the expander is present.

ESPHome cannot conditionally enable built-in components at runtime. To avoid the setup errors entirely, include only the packages for hardware you installed in `firmware/jukeslot.yaml`. A true single-firmware auto-detect would need a custom component and is not worth it for the prototype.

## Proposed pin map

Verify this against the exact SuperMini revision before wiring.

| Signal | GPIO | Notes |
|---|---|---|
| I2C SDA | GPIO4 | OLED 0x3C and PCF8574 0x21 share the bus |
| I2C SCL | GPIO5 | |
| RC522 SCK | GPIO6 | |
| RC522 MOSI | GPIO7 | |
| RC522 MISO | GPIO20 | UART0 pin, free because the logger uses USB-Serial/JTAG |
| RC522 CS | GPIO10 | Must stay on a GPIO. It is toggled for every SPI transaction and cannot be tied high. |
| RC522 RST | tied to 3.3 V | **Wire this to 3.3 V, not to a GPIO.** See the note below. |
| RGB red | GPIO0 | PWM |
| RGB green | GPIO1 | PWM |
| RGB blue | GPIO21 | PWM |
| Play/Stop button | GPIO3 | Direct, active low, internal pull-up |
| Forward button | GPIO2 | Direct. Tap skips, hold ramps volume up. |
| Backward button | GPIO9 | Direct. Tap goes back, hold ramps volume down. |
| Config button | GPIO8 | Direct. Single cycles shuffle, double cycles repeat, hold toggles Auto Play/Stop. |

### RC522 reset tied to 3.3 V

Tie the RC522 `RST` pin directly to 3.3 V so the reader is always enabled. This frees GPIO3 and is the recommended wiring, because the spare pins on a C3 SuperMini are scarce and every one matters.

The chip self-resets on power-up, so the reader works normally. The only loss is the ability to reset a hung reader from software without power-cycling the board. If a reader ever stops responding, unplug the box to power-cycle it. A software reboot of the ESP32 does not power-cycle the RC522 while RST is tied to 3.3 V.

### Reader timing

- SPI clock: 1 MHz. The MFRC522 chip supports up to 10 MHz, but this module and wiring fail the reader's soft reset at 2 MHz and above. The firmware leaves the SPI device at the 1 MHz default. Do not raise it until the wiring is improved and a reset at the higher rate is verified.
- Poll interval: 200 ms, the RC522 `update_interval`.
- Removal hold: 750 ms. This is the pre-tuning value, restored until the reader hardware is sorted. It rides out several missed 200 ms polls.
- Display refresh: 250 ms, unchanged. It is close enough to the poll that the status screen does not visibly lag the reader.

This also requires removing the pin from the firmware. In `firmware/jukeslot.yaml`, delete the `rc522_rst` substitution, and in `firmware/jukeslot-core.yaml` delete the `reset_pin:` line from the `rc522_spi:` block.

**Free GPIOs with RST tied to 3.3 V: four — GPIO2, GPIO3, GPIO8, and GPIO9.** The direct button package uses all four.

- GPIO3 is the safest of the four.
- GPIO2 must read high at boot. The internal pull-up covers it, and the button must switch to GND only.
- GPIO9 is the BOOT pin. A button held down while the board powers up drops it into download mode.
- GPIO8 drives the onboard RGB on some SuperMini revisions. If your board has one, that LED is repurposed as a button input and will not light.

For more buttons than these four, use the PCF8574 expander instead.

### Button behaviour

- **Play/Stop:** short press pauses if something is playing, otherwise resumes or starts the cartridge's playlist. The existing rule. Hold for at least 0.6 s cycles the status LED through off, Normal cyan, Random purple, Random Enhanced blue, white, then back to off. The hold is a manual override, so the next automatic LED update wins again.
- **Forward:** tap skips to the next track. Hold ramps the stored box volume up by 10% every second.
- **Backward:** tap goes to the previous track. Hold ramps the stored box volume down by 10% every second.
- **Config:** single press cycles Play Mode Normal → Random → Random Enhanced. Double press cycles repeat off → all → one. Press and hold toggles Auto Play/Stop.

Gesture timing and the decision run on the device, not in a Home Assistant automation.

- Shuffle and Auto Play/Stop change entities that live on the device, so they take effect immediately and Home Assistant only observes the result.
- Repeat is computed on the device and sent to Home Assistant as a single `media_player.repeat_set` call against the player named by `sensor.<prefix>_target_player`. Home Assistant executes, it does not interpret the press.
- Volume is owned by the box. `stored_volume` is a device global with `restore_value: true`, so the level survives a reboot. The volume screen and the Forward/Backward ramps read and write that global only. Whenever a real target player appears or changes, including at boot, the device pushes the stored value with `media_player.volume_set`. A cartridge therefore starts at the level this box last had, not Spotify's current level. A fresh device starts at 0.5.
- Play/Stop's short press stays in the Home Assistant automation, because it needs the cartridge slot mapping. The exposed `Play/Stop Button` entity is a momentary pulse produced only for a short press, so a long press never reaches the automation. The long press is handled on the device and only overrides the LED.

Pin budget:

| Build | Pins |
|---|---:|
| Minimal: RC522 + I2C bus | 6 |
| RC522 + RGB + I2C | 9 |
| RC522 + RGB + OLED + PCF8574 buttons | 9 (OLED and buttons share the I2C bus) |
| RC522 + RGB + OLED + four direct buttons | 13 (RST tied to 3.3 V, no expander) |

The I2C bus is compiled in the core even when no OLED or expander is installed, so GPIO4 and GPIO5 are always reserved.

## Home Assistant

Home Assistant has no substitution system, so each box gets its own generated package.

1. Generate the files for the box, using the exact command `tools/flash_box.sh` printed:
   ```
   python3 -I tools/new_box.py --name jukeslot-<suffix> --players media_player.dungeon_spotify_werner
   ```
   This writes `homeassistant/packages/jukeslot_<suffix>.yaml` and `homeassistant/dashboards/jukeslot_<suffix>_dashboard.yaml`. The name must match the ESPHome `device_name` exactly, hyphen for hyphen. Do this before adding the ESPHome integration, because Home Assistant fixes entity ids from the name when the entry is created.
2. Copy the package into your HA packages directory.
3. Enable packages in `configuration.yaml`:
   ```yaml
   homeassistant:
     packages: !include_dir_named packages
   ```
4. Restart Home Assistant. Packages are read at startup, and the reload services do not pick them up.
5. For an additional box, repeat step 1 and 2 with its own `--name`, using the suffix the flash script printed. Nothing else needs editing. Use `--display-name` to change the label and `--players` to set the Spotify `media_player` entity ids. If you run `new_box.py` directly its defaults are `media_player.spotify_user_a` and `media_player.spotify_user_b`, so set the real ones. The flash script passes `--players` explicitly.

The generated package holds the mapping, the helpers, the LED script, and one automation dedicated to that box. In the examples below, `<suffix>` is the two hex digits the flash script printed.

6. The mapping lives in 32 editable slot entities on each device:
   - `text.jukeslot_<suffix>_slot_01` through `_slot_32`
   - Edit them on the device page at `http://jukeslot-<suffix>.local/` or in Home Assistant.
   - Each slot format: `rfid|name|user|playlist`
   - `name` is the human-readable name shown on the OLED, `user` is the Spotify `media_player`, and `playlist` is the Spotify URI.
   - An unrecognized tag is written into the next empty slot with the name, user, and playlist empty. Fill the slot to enable playback.
   - Edit a slot from HA with Developer Tools → Actions → `script.jukeslot_<suffix>_set_slot`, or view the slots on the dashboard in `homeassistant/dashboards/jukeslot_<suffix>_dashboard.yaml`.
   - The optional OLED shows `Unconfigured` when a tag is present but its slot has no name.
7. Set each box's Target Speaker text entity to the exact Spotify Connect source name.
8. Set each box's Play Mode and Auto Play/Stop.
9. Check the automation log.

## Device web page

The firmware serves a local configuration page at `http://jukeslot-<suffix>.local/` or the device's IP. It exposes:

- Play Mode
- Auto Play/Stop
- Target Speaker
- Active RFID Tag
- Last User Readback
- LED Brightness
- Slot 01 through Slot 32

The same entities appear in Home Assistant. The slot values are stored on the device, so editing them from either place updates the same slot. The page is optional; Home Assistant remains the primary configuration surface. The ESP is reachable directly at `jukeslot-<suffix>.local` and as the AP `jukeslot-<suffix>` during provisioning. A plain build with the neutral defaults uses `jukeslot.local` and the AP `jukeslot`.

## Defaults implemented in this baseline

These were open questions in the architecture. The code uses these choices and marks them in comments:

- Random Enhanced is treated as shuffle-on, the same as Random, until its extra behaviour is defined.
- LED colours are derived on the device: white whenever `playback_state` is not playing, otherwise the Play Mode colour (Normal cyan, Random purple, Random Enhanced blue). The light breathes on a 2 s brightness wave between 70% and 100% and cyan, purple and blue drift through three tones on a 6 s cycle; white breathes without drifting. The only LED control is `number.jukeslot_<suffix>_led_brightness` (0-100). The `light.jukeslot_<suffix>_rfid_status_led` entity is internal and acts only as the actuator. Zero brightness means off.
- The Play/Stop long press cycles the LED locally through off, cyan, purple, blue, white, then off. The chosen colour feeds the animation until the next derived colour wins.
- A Play/Stop short press sets the optimistic colour immediately, then the real playback state overwrites it.
- The box owns its volume. A `restore_value` global starts at 0.5 on a fresh device, survives reboots, and is pushed to the target player whenever the target appears or changes.
- Errors go to a persistent notification, never the LED.
- Playback started outside the automation does not update the last-started mapping.
- When a new cartridge maps to a different player while Auto Play/Stop is ON, any player already playing to that speaker is paused first.
- With no cartridge, a paused player resumes with `media_play`, and an idle player starts from the retained `last_playlist`.
- One box per player and per speaker for v1.
- Cartridge removal uses a two-second debounce.

## Known caveats

- The RC522 is 3.3 V only. Powering it from 5 V will damage it.
- The OLED and PCF8574 share the I2C bus. Confirm the expander address is not 0x3C.
- The C3 SuperMini has no spare non-strapping pins once the full build is wired. Tying RC522 RST to 3.3 V frees GPIO3, but the only remaining pins, GPIO2, GPIO3, GPIO8, and GPIO9, are all strapping pins. Do not move signals onto them without checking the boot strapping.
- The Spotify integration may not expose the paused queue's playlist or support `repeat_set`. The automation degrades to starting the selected playlist and logging the repeat failure.
- Use ESPHome 2026.x or newer. The OLED lambda uses `Select::state`, which is stable across recent releases.

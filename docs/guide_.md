# Vulpdex — Reference Guide

> **Legacy implementation.** This guide documents the original ESPHome plus
> Home Assistant implementation, which is retained as a reference and fallback
> under `firmware/` and `homeassistant/`. Those directories and their generated
> identifiers keep the original `jukeslot` name on purpose so the old fallback
> keeps working. The active, self-contained device firmware is Vulpdex and
> lives in `device/`; see `device/README_.md`.

This guide documents the legacy firmware, Home Assistant package, dashboard, and tools in this repository. The code is the authority. Each box runs one ESPHome device and one generated Home Assistant package.

## 1. Architecture

### The device is the source of truth

The device holds the data the jukebox cannot lose: the 32 cartridge slots, the 12 user entries, the 24 device entries, the selected user and device numbers, the play mode, the LED brightness, and the box-owned volume. These are ESPHome text, select, and number entities with `restore_value: true`, so they survive a reboot.

Home Assistant holds derived state and orchestration: the tag-to-playlist automation, the registry refresh and prune rules, the last-started mapping, the dropdown helpers, the notification gate, and the dashboard. It reads the device entities and writes selections back through defined paths.

The OLED resolves the cartridge name from the device's own slot table. It does not wait for a Home Assistant round trip.

### What lives on the device

| Data | Entity or global | Persistence |
|---|---|---|
| 32 slot RFID fields | `text.<prefix>_NN_rfid` | Restored |
| 32 slot names | `text.<prefix>_NN_name` | Restored |
| 32 slot playlists | `text.<prefix>_NN_playlist` | Restored |
| 12 user entries | `text.<prefix>_user_01` through `_user_12` | Restored |
| 24 device entries | `text.<prefix>_device_01` through `_device_24` | Restored |
| Selected user | `text.<prefix>_user` | Restored |
| Selected device | `text.<prefix>_device` | Restored |
| Play mode | `select.<prefix>_play_mode` | Restored |
| LED brightness | `number.<prefix>_led_brightness` | Restored, RGB package only |
| Stored volume | `stored_volume` global | Restored, default 0.5 |
| Provisioning flag | `wifi_provisioned` global | Restored |
| Reader interface | PN532 on SPI | Not restored |

The per-slot last-known-good cache is RAM only. The three text fields are the sole persisted slot data.

The device also owns the PN532 reader, the two-tag polling loop, the class-ordering pass, the menus, the LED animation, the volume ramp, and the OLED frame. The PN532 is on SPI. The OLED alone is on I2C at address 0x3C.

### What Home Assistant does

- Reads the device slot fields and builds `sensor.<prefix>_slot_map`.
- Resolves the selected user's player and the selected device's source name.
- Starts, pauses, resumes, and transfers Spotify playback through the configured `media_player` entities.
- Maintains the user dropdown, the device dropdown, the cartridge picker, and the remove pickers.
- Rebuilds the device registry from the players' `source_list`, marks offline entries, and prunes entries after 14 days.
- Applies Play Mode changes to Spotify shuffle, except Random Enhanced.
- Raises persistent notifications for refusals, removals, registration, and pruning.
- Serves the generated Lovelace dashboard.

### Why the package is generated per box

Home Assistant has no substitution system. The package hardcodes the entity prefix, the device name, the display label, the automation id, and the Spotify player list. The dashboard hardcodes the same prefix and label. `tools/new_box.py` fills one package template and one dashboard template for a single box.

Two boxes with different names, players, or labels therefore need two generated packages. The firmware is shared and takes its identity from the `device_name` and `device_slug` substitutions at flash time.

## 2. Entity inventory

### Device entities

`<prefix>` is the runtime ESPHome name with hyphens replaced by underscores, for example `jukeslot_887360`.

| Entity | Type | Notes |
|---|---|---|
| `sensor.<prefix>_active_rfid_tag` | Text sensor | First tag UID, uppercase hex with hyphens, or `none`. |
| `sensor.<prefix>_active_rfid_tag_2` | Text sensor | Second tag UID, uppercase hex with hyphens, or `none`. |
| `sensor.<prefix>_active_rfid_tag_kind` | Text sensor | `user`, `device`, `media`, `other`, or `none`. |
| `sensor.<prefix>_active_rfid_tag_2_kind` | Text sensor | The same kinds for the second tag. |
| `sensor.<prefix>_tags_read` | Sensor | Tag count currently present after the 750 ms hold, 0 through 2. |
| `sensor.<prefix>_poll_time` | Sensor | Duration of the latest reader poll. |
| `text.<prefix>_user` | Text, 2 characters | Selected user number, `01` through `12`, empty when none. |
| `text.<prefix>_device` | Text, 2 characters | Selected device number, `01` through `24`, empty when none. |
| `text.<prefix>_user_01` … `_user_12` | Text, 128 characters | Player entity id, a vertical bar, and the display label. |
| `text.<prefix>_device_01` … `_device_24` | Text, 128 characters | Spotify Connect source name. |
| `text.<prefix>_01_rfid` … `_32_rfid` | Text, 64 characters | Tag UID. |
| `text.<prefix>_01_name` … `_32_name` | Text, 64 characters | Cartridge label. |
| `text.<prefix>_01_playlist` … `_32_playlist` | Text, 255 characters | Spotify reference or reserved command. |
| `select.<prefix>_play_mode` | Select | `Normal`, `Random`, `Random Enhanced`. |
| `number.<prefix>_led_brightness` | Number, 0–100 | RGB package only. Default 100. |
| `binary_sensor.<prefix>_play_stop_button` | Template binary sensor | Momentary 200 ms pulse for a Play/Stop tap. Buttons package only. |
| `binary_sensor.<prefix>_backward_button` | GPIO binary sensor | Buttons package only. |
| `binary_sensor.<prefix>_forward_button` | GPIO binary sensor | Buttons package only. |
| `binary_sensor.<prefix>_random_button` | GPIO binary sensor | Buttons package only. |
| `binary_sensor.<prefix>_repeat_button` | GPIO binary sensor | Buttons package only. |

The six reader sensors are supplied by the PN532 component. The kind sensors classify each UID from the cartridge table: `user` for a `user:` playlist, `device` for a `device:` playlist, `media` for a real Spotify reference, `other` for any other cartridge or command, and `none` when no tag is present.

Internal entities that Home Assistant does not see as device entities:

| Entity | Purpose |
|---|---|
| `sensor.<prefix>_playback_state` | Imported from the package. Drives the transport icon, LED, and shuffle logic. |
| `sensor.<prefix>_now_playing` | Imported. Song title and artist for line two. |
| `sensor.<prefix>_repeat_state` | Imported. Repeat icon. |
| `sensor.<prefix>_target_player` | Imported. Player for Forward, Backward, Repeat, and the volume ramp. |
| `sensor.<prefix>_volume_level` | Imported. External volume adoption. |
| `sensor.<prefix>_random_pick` | Imported. Chosen cartridge name for the `Random:` line. |
| `sensor.<prefix>_resume_context` | Imported. Context for the `Resume:` line. |
| `sensor.<prefix>_devices_offline` | Imported. Two-digit comma-separated offline device numbers, for example `02,07`. |
| `RFID Status LED` light | Internal actuator for the 15-pixel 5 V WS2812B status strip. |
| `Play Stop Input` binary sensor | Internal raw GPIO input. |

The firmware also exposes a local web page at `http://<device>.local/` or the device IP. It exposes the device's entities and accepts the same writes as Home Assistant.

### Home Assistant package entities

Template sensors:

| Entity | State |
|---|---|
| `sensor.<prefix>_slot_map` | The active tag, with a `slots` attribute holding the three slot fields for all 32 slots. |
| `sensor.<prefix>_matched_player` | Player selected by `text.<prefix>_user`. |
| `sensor.<prefix>_user_label` | Display label of the selected user entry. |
| `sensor.<prefix>_registered_users` | Count of populated user entries. |
| `sensor.<prefix>_devices_offline` | Comma-separated two-digit numbers for stored devices absent from every source list. |
| `sensor.<prefix>_playback_state` | Matched player state, falling back to the last player, or `idle`. |
| `sensor.<prefix>_repeat_state` | Player `repeat` attribute, falling back to the repeat helper. |
| `sensor.<prefix>_shuffle_state` | `enhanced`, `on`, or `off`, from Play Mode and the player. |
| `sensor.<prefix>_now_playing` | `title - artist` while the matched player is playing, using whichever of the title and artist are present. |
| `sensor.<prefix>_random_pick` | Mirror of the random pick helper. |
| `sensor.<prefix>_resume_context` | First non-empty of `media_playlist`, `media_album_name`, `media_artist`, `media_title`. |
| `sensor.<prefix>_target_player` | Matched player, falling back to the last player. |
| `sensor.<prefix>_volume_level` | `volume_level` of the target player, or 0. |

Input text helpers:

| Entity | Contents |
|---|---|
| `input_text.<prefix>_selected_player` | Player of the current mapping. |
| `input_text.<prefix>_selected_playlist` | Playlist of the current mapping. |
| `input_text.<prefix>_last_player` | Player of the last confirmed start. |
| `input_text.<prefix>_last_playlist` | Playlist of the last confirmed start. |
| `input_text.<prefix>_last_tag` | Last started tag, used for duplicate suppression. |
| `input_text.<prefix>_random_pick` | Name chosen by a `random` command. |
| `input_text.<prefix>_repeat_mode` | Repeat fallback, default `off`. |
| `input_text.<prefix>_device_seen` | Compact `NN:day` map for offline devices. |
| `input_text.<prefix>_warning_state` | `code:epoch` gate for the warning screen. |

Input select helpers:

| Entity | Options |
|---|---|
| `input_select.<prefix>_users` | `NN - label`, or `--`. |
| `input_select.<prefix>_speakers` | `NN - name`, `NN - name (offline)`, or `--`. |
| `input_select.<prefix>_remove_slot` | `NN - name` for slots with an RFID, or `--`. |
| `input_select.<prefix>_remove_user` | `NN - label` for populated users, or `--`. |
| `input_select.<prefix>_slot_pick` | Same options as `_remove_slot`, used by the Cartridge config card. |

Scripts:

| Script | Purpose |
|---|---|
| `script.<prefix>_set_slot` | Write the RFID, name, and playlist to one slot. |
| `script.<prefix>_register_user` | Register or refresh the caller's user entry. |
| `script.<prefix>_remove_slot` | Validate and remove one cartridge slot. |
| `script.<prefix>_remove_user` | Validate and remove one user entry. |
| `script.<prefix>_remove_device` | Validate and remove one device entry. |
| `script.<prefix>_remove_selected_slot` | Remove the slot in `_remove_slot`. |
| `script.<prefix>_remove_slot_pick` | Remove the slot in `_slot_pick`. Used by the dashboard. |
| `script.<prefix>_remove_selected_user` | Remove the user in `_remove_user`. |
| `script.<prefix>_remove_selected_device` | Remove the device in `_speakers`. Used by the dashboard. |
| `script.<prefix>_warn` | Gate and send a warning code to the device. |

Automations:

| Automation | Purpose |
|---|---|
| `<display>` main automation, id `<prefix>` | Tag placement, tag removal, Play/Stop, and Play Mode changes. |
| `<display>: follow current user` | Transfer active playback to the newly selected user's player. |
| `<display>: follow device` | Transfer the active Spotify session to the newly selected source. |
| `<display>: select first user` | Self-heal an empty or invalid user selection. |
| `<display>: refresh devices` | Append new source names, retain offline entries, rebuild the device picker. |
| `<display>: prune devices` | Remove devices absent for 14 days. |
| `<display>: apply device` | Write the Device picker choice into `text.<prefix>_device`. |
| `<display>: refresh users` | Rebuild the user picker from the registry. |
| `<display>: apply user` | Write the User picker choice into `text.<prefix>_user`. |
| `<display>: refresh remove slots` | Rebuild the slot remove picker and the Cartridge config slot picker. |
| `<display>: refresh remove users` | Rebuild the user remove picker. |
| `<display>: fast playback refresh` | Poll the Spotify players about every 2.5 seconds while music plays. |

### Firmware actions

These are callable as `esphome.<prefix>_<action>`.

| Action | Variables | Effect |
|---|---|---|
| `remove_slot` | `slot: int` | Clear all three fields of one slot and re-pack. |
| `remove_user` | `user: int` | Clear one user entry. If it was selected, repair the selection. |
| `remove_device` | `device: int` | Clear one device entry. If it was selected, clear the selection. |
| `move_slot` | `from: int`, `to: int` | Swap or move one slot without a re-pack. |
| `show_warning` | `code: int` | Show warning 0 or 1 for four seconds. Other codes are ignored. |

## 3. Registry rules

### User registry

The user registry holds 12 entries, `user_01` through `user_12`, each stored as `entity_id|label`. Entries are empty by default.

A `user:` cartridge selects one of these entries. A `device:` cartridge selects a device entry. In a two-tag pair the user tag is the cartridge whose playlist starts with `user:` or `device:`, and the pair rule in section 4 applies.

- Registration fills the lowest free entry.
- An existing player keeps its number. Registration refreshes its label in place.
- Removal clears the entry and leaves a gap. Entries are never compacted.
- A player's number does not change while its entry exists.
- When all 12 entries are full, registration writes nothing and raises **Jukeslot: user list full**.
- A caller with no resolved player raises **Jukeslot: user not registered**.

The registered label is chosen in this order: the caller's `short` value, the caller's `name` first word, the player's mapped `short` or name first word, the player's friendly name, the player entity id tail with `media_player.` removed.

### Device registry

The device registry holds 24 entries, `device_01` through `device_24`, each holding a Spotify Connect source name. Entries are empty by default.

The refresh automation builds the available source set from the union of `source_list` on every configured player that is not `unavailable` or `unknown`. It trims, de-duplicates, and sorts the names for assignment.

- A source name not already stored takes the lowest free number, one name per free number.
- A stored name is never rewritten or cleared by the refresh.
- A stored number is never moved while its entry exists.
- New names that do not fit in the free numbers are dropped and named in **Jukeslot: device registry full**.
- A number freed by removal or pruning stays a gap and can be reused by a later name.

A slot is usable only when its text entity exists. The refresh checks the entity's `friendly_name`, so the package cannot write `device_13` through `device_24` into a device that lacks those entities.

### Offline retention and the 14-day prune

A stored device is offline when its name is absent from the union of every available player's `source_list`. The package keeps a compact `NN:day` map in `input_text.<prefix>_device_seen` for offline devices only. Online devices are omitted because they are seen now. The day value is a UTC epoch day.

The `remove_device` script calls `esphome.<prefix>_remove_device`, waits up to 10 seconds for the entry to clear, and clears the selection when the removed entry was selected. A device number freed this way stays a gap until another name takes it.

The prune automation runs daily at 03:00 and at Home Assistant start. It removes an entry when all of these are true:

- At least one configured player is available.
- The stored name is absent from every source list.
- The entry has a last-seen day.
- At least 14 days have passed since that day.

If the pruned entry was the selected device, the selection is cleared and **Jukeslot: device selection cleared** is raised. If the device returns later, it takes the lowest free number, which is not necessarily its old number.

When no configured player is available, the prune does not run and the last-seen map does not advance. The available source set is empty in that state, so the device dropdown labels every stored device offline and `sensor.<prefix>_devices_offline` lists every stored number until a player returns.

### Offline labels and the Zz mark

The device dropdown appends ` (offline)` to an entry whose stored name is absent from every source list. The stored text remains the bare name. Offline entries stay visible and selectable.

On the OLED, the offline mark is a two-glyph `Zz` drawn immediately before the device name. It is not the word `offline`. The mark uses a 1 px gap between `Z` and `z` and a 3 px gap before the name. The selected menu row and the status line use the 10 px `Z` plus 9 px `z`. Other menu rows use the 9 px `Z` plus 8 px `z`.

The mark appears in three places:

- The device menu row for an offline device.
- The status screen's right-hand device label.
- The `Device: <name>` form on line one when the command cartridge's selected device is offline.

### Why a scan never renumbers

A tag scan reads the UID and writes only cartridge slot fields. It never writes a user entry or a device entry. The registry refresh only fills free numbers and never rewrites an existing number. The cartridge ordering pass moves slot contents between slot numbers, but it does not touch `user_NN` or `device_NN`.

So a scan can move a cartridge to a different slot number through the ordering pass, but it cannot renumber a user or a device. The user and device numbers are stable identities.

## 4. Selection rules

### The three writers

Three ordinary paths write `text.<prefix>_device`:

1. The Random-hold device menu commit on release.
2. The Device dropdown, through the `apply device` automation.
3. A `device:` cartridge, through the main automation.

Three ordinary paths write `text.<prefix>_user`:

1. The Play-hold user menu commit on release.
2. The User dropdown, through the `apply user` automation.
3. A `user:` cartridge, through the main automation.

The `apply device` and `apply user` automations write only when the dropdown change carries a Home Assistant user context. This prevents the automation's own option sync from writing the number in a loop. A direct edit of the text entity in Home Assistant, the device web page, or Developer Tools bypasses these paths and is not context-guarded.

Removal and self-heal are repair paths, not ordinary writers. They are described below.

### User self-heal

The `select first user` automation triggers at Home Assistant start, on `text.<prefix>_user`, and on any `user_NN` change. It applies these rules:

- If the current selection is empty or points at an empty entry, and at least one entry is populated, it writes the lowest populated number.
- If no entry is populated, it clears the selection.
- A valid selection is never overridden.

The firmware `remove_user` action applies a narrower rule when the removed entry was selected. It writes `01` if `user_01` is populated. Otherwise it writes the first populated entry. If none remains, it writes an empty string.

This is the user self-heal to `01`: removing the selected user normally lands on `01` when `01` exists. The package automation then keeps the selection valid.

### Empty device state

`text.<prefix>_device` can be empty. The device registry can be fully populated while no device is selected.

- The Device dropdown shows `--`.
- Line three of the status screen has no device label.
- `sensor.<prefix>_target_player` falls back to the last player, so Forward, Backward, and Repeat can still act on that player.
- A playback start is refused. If the user is available, the package sends warning code 0 and raises **Jukeslot: playback refused**.
- The device menu still opens when the registry has at least one entry. It starts with no dot. Forward selects the lowest populated entry, Backward the highest. A release commits only after a move.

There is no automatic device selection. The selection stays empty until one of the three writers sets it, or until the selected entry is pruned and the package clears it.

### The warning screen and the ghost attempt

The package sends one of two warning codes to the device:

| Code | OLED text | Cause |
|---|---|---|
| `0` | `No device selected` | Playback was refused because the user is available but no device is selected. |
| `1` | `Device unavailable` | The stored device did not accept the source, or the transfer could not reach it. |

The warning screen lasts four seconds. Any button press clears it early. The `warn` script stores `code:epoch` in `input_text.<prefix>_warning_state` and suppresses a repeat of the same code within 30 seconds. A different code is sent immediately.

The ghost attempt is the playback start path for an offline or missing device. Home Assistant still calls `media_player.select_source` once with the stored source name, even when the name is absent from the current `source_list`. It waits up to 10 seconds for the player's `source` attribute to match. If the source does not take, it sends warning 1, raises **Jukeslot: device unavailable**, and stops. It never falls back to a different device.

If the ESPHome device itself is offline, the warning call fails silently. The persistent notification still appears.

### Two-tag pairs

The PN532 returns up to two tags in one poll. The firmware publishes both UIDs, both kinds, and `sensor.<prefix>_tags_read`. Home Assistant applies the selection rule.

A pair is one user tag plus one other cartridge. A user tag is a cartridge whose playlist starts with `user:` or `device:`. The other cartridge is normally a media cartridge.

- Both tags present. If the user tag differs from the current selection, the box switches to the user or device it names and resumes or continues whatever that user was playing. The other tag behaves normally.
- One tag present. The single-tag rules above apply unchanged.
- Two music tags or two user tags. Home Assistant ignores one tag and keeps the existing user and playlist. If both tags differ from the current selection, it takes one and replaces the current value.
- Presence hysteresis. A tag counts as present for 750 ms after its last successful read, so an intermittent second tag does not flap the selection.

The user tag owns the OLED line one while a pair is present. The media cartridge does not replace the `User:` or `Device:` form.

## 5. Cartridge classes and the ordering pass

### Classes

| Class | Recognised by |
|---|---|
| Music | RFID present and a non-command playlist |
| Empty cartridge | RFID present and an empty playlist |
| Unused | No RFID and no command playlist |
| `resume` | Playlist is exactly `resume` |
| `random` | Playlist is exactly `random` |
| `device:` | Playlist starts with `device:` |
| `user:` | Playlist starts with `user:` |

A slot whose playlist is a command is classified by that command, with or without an RFID. Write the commands in lowercase. The ordering pass uses exact string comparisons for `resume` and `random` and exact prefixes for `user:` and `device:`.

### Order

Top to bottom:

1. Music slots, from `01` upward.
2. Empty cartridges, immediately after the music.
3. The unused gap.
4. The bottom block, packed downward from `32` in the order `resume`, `random`, `device:`, `user:`.

Absent classes are skipped. Within a class, the first current slot takes the highest available number in the bottom block, the next takes the one below it, and so on.

### The ordering pass

Any non-internal slot field write schedules a re-pack 500 ms after the write. Each additional write pushes the deadline out, so a multi-field edit settles before the pass runs. The pass also runs once at boot after the slot caches are populated.

The pass does not run while a tag read is in flight. A tag read holds it off for 1.5 seconds. It does not run during its own writes or during another pass.

The pass moves slot contents as complete units, using the minimum number of moves. It is idempotent. A second pass changes nothing. Renaming a cartridge moves nothing because the order ignores the name.

`remove_slot` triggers a re-pack. A manual `move_slot` does not. A manual move sticks until the next add, field edit, or removal re-packs the list. The boot pass also re-packs, so a manual move that violates class order is corrected on the next reboot.

The re-pack can change the slot number named in a **Jukeslot: new cartridge** notification, because the add writes the tag first and the pass runs afterward.

### Worked example

Only `user:` slots exist, at 05, 10, and 20. The user class starts at 32.

| Slot before | Class | Slot after |
|---:|---|---:|
| 05 | `user:` | 32 |
| 10 | `user:` | 31 |
| 20 | `user:` | 30 |

Add `device:` slots at 04 and 12. The device class takes 32 and 31, so the user class starts at 30.

| Slot before | Class | Slot after |
|---:|---|---:|
| 04 | `device:` | 32 |
| 12 | `device:` | 31 |
| 05 | `user:` | 30 |
| 10 | `user:` | 29 |
| 20 | `user:` | 28 |

### Manual moves

`esphome.<prefix>_move_slot` takes `from` and `to`, both 1 through 32. If the destination has any non-empty field, the two slots swap. If the destination is empty, the source moves and the old slot is cleared. A move to the same number is ignored.

## 6. Reserved commands

### Formats and resolution

The playlist field accepts four reserved commands in lowercase:

| Command | Resolution |
|---|---|
| `resume` | Uses the selected user's player. |
| `random` | Picks one music cartridge at random and uses its playlist. |
| `user:<name or number>` | Sets `text.<prefix>_user`. |
| `device:<name or number>` | Sets `text.<prefix>_device`. |

`resume`:

- Resolves the selected user through `text.<prefix>_user` and the matching `user_NN` entry.
- If no user is selected, raises **Jukeslot: no current user** and does nothing.
- If the player is unavailable, raises **Jukeslot: user unavailable** and does nothing.
- If the player is not playing, calls `media_player.media_play`.
- If the player is already playing, does nothing.
- Does not change the user or the device.

`random`:

- Considers only music cartridges: an RFID, a non-empty playlist, not `resume`, not `random`, not `user:`, not `device:`, and a real accepted Spotify type.
- Counts the candidates, chooses an index uniformly from zero to count minus one, and takes the Nth candidate in slot order.
- With no candidate, raises **Jukeslot: no music cartridge** and starts nothing.
- With a candidate, uses that cartridge's name and playlist in the normal start path on the current user and selected device.

`user:<argument>`:

- A number from `1` through `12` must point at a populated `user_NN`. An unpopulated number is a miss.
- A name is compared case-insensitively against the entry label and the player entity id tail after `media_player.`.
- The first match from `01` through `12` wins.
- A miss raises **Jukeslot: unknown user** and changes nothing.
- A hit writes the two-digit number to `text.<prefix>_user`.
- The command itself starts no playlist and makes no Spotify call.

`device:<argument>`:

- A number from `1` through `24` must point at a populated `device_NN`.
- A name is compared case-insensitively against the stored source name.
- The first match from `01` through `24` wins.
- A miss raises **Jukeslot: unknown device** and changes nothing.
- A hit writes the two-digit number to `text.<prefix>_device`.
- The command itself starts no playlist and makes no Spotify call.

A `user:` change can still move an already-playing session indirectly. The `follow current user` automation reacts to `text.<prefix>_user`, and it transfers playback when a music cartridge with a real playlist is on the reader and a player is playing. A `device:` change can transfer the active session through the `follow device` automation. Neither transfer is part of the command itself.

### Line one for each command

| Command | Line one | Fallback |
|---|---|---|
| `resume` | `Resume: <context>`, or `<context>` when the combined text is wider than 128 px | Slot name, or `Unconfigured` when the slot has no name |
| `random` | `Random: <chosen name>` | Slot name, or `Unconfigured` when the slot has no name |
| `user:` | `User: <selected label>` | Slot name, or `Unconfigured` when the slot has no name |
| `device:` | `Device: <selected name>`, with the Zz mark when the selected device is offline | Slot name, or `Unconfigured` when the slot has no name |

All four command forms scroll right to left at 25 px per second when they are wider than 128 px. An ordinary cartridge name never scrolls. It is shortened with a trailing `..`.

The `resume` context is the first non-empty value among the matched player's `media_playlist`, `media_album_name`, `media_artist`, and `media_title`.

### Acknowledgement

A matched `user:` or `device:` cartridge pulses the LED green once and then holds solid green while the tag stays on the reader. The pulse is 250 ms on and 250 ms off, at full level. A different tag replaces the acknowledgement. Removing the tag clears it after 750 ms. Red rejection outranks green acknowledgement.

The OLED has no acknowledgement menu or scrolling animation. Line one changes to the `User:` or `Device:` form through the normal status screen.

## 7. Random selection

The `random` command selects uniformly over the current music set, independent of where the cartridges sit.

- A music cartridge needs an RFID, a non-empty playlist, and a stored value that resolves to `playlist`, `album`, `artist`, `track`, `show`, or `episode`. A `spotify:` prefix is accepted.
- Empty playlists, unknown types, `resume`, `random`, `user:`, and `device:` values never qualify.
- The package counts the qualifying slots, draws one index in `[0, count)`, then walks the 32 slots in order and takes the Nth qualifying slot.
- Because the index is drawn from the count, not from a slot number, the odds are uniform regardless of class placement or gaps.
- A `random` command cartridge is recorded as the last tag, while the chosen cartridge's playlist is recorded as the selected playlist.

The chosen name is stored in `input_text.<prefix>_random_pick` and mirrored to `sensor.<prefix>_random_pick` for the OLED `Random:` line.

## 8. Menus

### Opening

| Menu | Gesture | Registry |
|---|---|---|
| User menu | Hold Play/Stop for at least 0.6 s | `user_01` through `user_12` |
| Device menu | Hold Random for at least 0.6 s | `device_01` through `device_24` |

A menu opens only when its registry has at least one populated entry. A hold with an empty registry has no effect. The device menu includes offline entries.

### Entries and numbering

The menus list populated entries only. Each row shows its real two-digit number, so gaps in the registry stay visible as gaps. Empty, `unknown`, `unavailable`, and `none` entries are skipped.

The visible window has five rows. The selected row is the middle row and uses the 12 px font. The rows immediately above and below use the 8 px font. The outer rows use the 7 px font. An empty row in the window shows a single dash aligned with the number column.

With fewer than five populated entries, the entries are shown in ascending order and the selected entry sits in the middle where the list leaves room. With five or more, the window is a contiguous five-entry window around the selection and clamps at the ends of the list. Selection movement wraps through the populated entries.

The user menu starts at the current user number when that entry is populated, otherwise at the first populated entry. The device menu starts at the current device number when that entry is populated, otherwise at the first populated entry. When no device is selected, the device menu opens with no dot. Forward then selects the lowest populated entry, and Backward selects the highest.

### Commit on release and the dirty guard

A menu writes a selection only when the highlighted entry moved away from the entry the menu opened on. The device sets a dirty flag on the first move. Release with no move writes nothing.

- User menu release writes the two-digit number to `text.<prefix>_user`.
- Device menu release writes the two-digit number to `text.<prefix>_device`.
- The device commit also requires a valid index and a non-empty entry.
- A release after no move logs `no commit` and leaves the selection alone.

### Suppression while a menu is open

While a user menu or device menu is open:

- Forward and Backward scroll the menu. They do not skip tracks.
- The volume ramp and the LED brightness ramp are suppressed.
- Releasing Play/Stop commits the user menu and is not treated as a play/pause tap.
- A button press clears any warning screen.
- Releasing Random commits the device menu.

The device menu exists only while Random is held. The user menu exists only while Play/Stop is held.

## 9. Screens

The display is a 128×64 SSD1306 at I2C address 0x3C. It refreshes every 250 ms on a 400 kHz bus.

### Priority

The display checks these conditions in order. The first match wins.

| Priority | Screen | Condition |
|---:|---|---|
| 1 | Provisioning | `wifi_screen == 0` |
| 2 | Connecting | `wifi_screen == 1` |
| 3 | User menu | `user_menu_open` |
| 4 | Device menu | `device_menu_open` |
| 5 | No free slot | `millis() < reject_screen_until` |
| 6 | Warning | `millis() < warning_until` |
| 7 | Brightness | `millis() < brightness_until` |
| 8 | Volume | `volume_ramp_active` or `millis() < volume_screen_until` |
| 9 | Boot splash | `millis() < splash_until` |
| 10 | Home Assistant link | `!ha_connected` |
| 11 | Status | All other cases |

`wifi_screen` is `0` before the first successful Wi-Fi connection, `1` with saved credentials and no IP address, and `2` with an IP address. The other screens replace the status screen while their condition holds. Rejection and warning outrank the brightness and volume readouts.

There is no acknowledgement menu. A `user:` or `device:` cartridge is acknowledged by the green LED and by the status line's new command form.

### Fonts and timing

| Font | Size | Use |
|---|---:|---|
| `font_small` | 10 px | Titles, status lines, brightness and volume labels |
| `font_tiny` | 8 px | Labels, SSID, password, inner menu rows |
| `font_menu_selected` | 12 px | Selected menu row |
| `font_menu_outer` | 7 px | Outer menu rows |
| `font_z9` | 9 px | The `Z` in the offline mark |
| `font_icons` | 20 px | Status icons |
| `font_logo` | 36 px | Home Assistant logo |

### Provisioning

Shown before the first successful Wi-Fi connection. It shows `Wi-Fi setup`, the base `device_name` as the AP SSID, the `ap_password` secret, and `192.168.4.1`. The AP name is the base name, `jukeslot` in the standard flash, not the suffixed device name.

After the first successful connection, `wifi_provisioned` is restored on the next boot. A later Wi-Fi failure shows the Connecting screen, not the Provisioning screen, even though the fallback AP is active.

### Connecting

Shown with saved credentials but no IP address. It shows `Connecting...`, the saved SSID from `wifi_ssid`, and `Please wait`.

### User and device menus

The layout is described in section 8. The selected row draws a filled dot at x=4, the number at x=10, and the label at x=26. The device menu reserves space for the Zz mark before an offline row's name and shifts only that row's name.

### Brightness

Shown while Repeat is held for LED configure. It also appears while Forward or Backward adjusts brightness during that hold. The title is `App.get_name()` plus `.local`. A bar spans x=8 to x=119, with a fill inset two pixels. The percentage is the LED Brightness number rounded to a whole percent. The screen reads the device's own brightness number.

### Volume

Shown while a Forward or Backward hold is ramping, and for two seconds after an external volume change is adopted. The layout matches the brightness screen. The value is `stored_volume`, the box-owned level, not a live read from Home Assistant.

### No free slot

Shown when a tag matches no slot and all 32 RFID fields are in use. It shows `No free slot` and the rejected UID for three seconds. The LED pulses red once and then holds solid red. The screen outranks the warning, brightness, volume, splash, link, and status screens.

### Warning

A fixed full-screen rectangle with `No device selected` or `Device unavailable`. It lasts four seconds. Any button press clears it early. It outranks brightness and volume but sits below the rejection screen.

### Boot splash

Shown for four seconds after the first Home Assistant API client connects in a boot. It shows the device `.local` address on the first line, the device IP address below it, and the release version as `v1.0.0` in `font_tiny` at y=52. If Home Assistant never connects, the splash never appears.

### Home Assistant link

Shown when Wi-Fi is up but `ha_connected` is false. It draws the Home Assistant logo, an eight-dot spinner with one revolution per second, and `Connecting to Home Assistant`.

`ha_connected` becomes true when either an API client whose `client_info` contains `Home Assistant` connects, or a heartbeat GET to `ha_heartbeat_url` returns HTTP 200. It becomes false when that API client disconnects, or when two consecutive heartbeat requests fail. A tool or test client does not set it through the API trigger.

### Status

The normal screen.

- Line one: the cartridge name or one of the command forms. Centred at y=0.
- Line two: the now-playing `title - artist` while the matched player is playing. Centred at y=13 when it fits.
- Line three: the selected user label on the left and the selected device name on the right at y=26.
- Divider at y=41.
- Four icons at y=44.

Line one:

With a pair on the reader, line one follows the user tag, so the `User:` or `Device:` form below applies. The media cartridge does not replace it.

- With a tag and a slot name, the name is centred. A name wider than 128 px is shortened from the right and ends with `..`. It never scrolls.
- With a tag whose slot has no name, the line reads `Unconfigured`.
- With no tag, the line reads `Insert cartridge`.
- With a `user:` cartridge, the line reads `User: <label>` unless the label is empty. It scrolls when too wide.
- With a `device:` cartridge, the line reads `Device: <name>` unless the name is empty. It scrolls when too wide. An offline device inserts the Zz mark before the name.
- With a `random` cartridge, the line reads `Random: <chosen name>` while the random pick sensor is non-empty. It scrolls when too wide.
- With a `resume` cartridge, the line reads `Resume: <context>` when the combined text fits. When it does not, the `Resume:` prefix is dropped and the context alone is shown. It scrolls when too wide.
- When a command's sensor is empty, the line falls back to the slot's own name and follows the ordinary truncation rule instead of scrolling.

Command lines marquee right to left at 25 px per second, using the full travel of 128 px plus the text width. The text enters at the right edge and restarts after leaving the left edge.

Line two:

- The line is blank when no cartridge is present, the matched player is not playing, or Home Assistant supplies no title and artist.
- A line that fits is centred at y=13.
- A wider line scrolls continuously right to left at 20 px per second, entering at the right edge and leaving at the left, clipped vertically to y=13 through y=26.

Line three:

- The user label comes from the selected `user_NN` entry, split on the first `|`. An empty label falls back to the player entity id tail without `media_player.`.
- The user label starts at x=0 and is clipped at x=62. Overflow is cut on the right.
- The device label comes from the selected `device_NN` entry.
- The device label is right-aligned at x=127 when it fits within 61 px.
- A wider device label starts at x=66 and is clipped at x=128. Overflow is cut on the right.
- An offline device reserves the Zz mark before its name. If the block fits, it is right-aligned as a unit. Otherwise the mark starts at x=66 and the name follows.

### Icons

The four icons share the row at y=44.

| Position | x | Icon | Source |
|---|---:|---|---|
| 1 | 6 | Cartridge | Active tag and slot class |
| 2 | 38 | Transport | Optimistic Play/Stop state, then the imported playback state |
| 3 | 70 | Shuffle | Device-local Play Mode |
| 4 | 102 | Repeat | Imported repeat state |

The cartridge icon is the only animated icon. It slides in from just above the icon box over 300 ms on insertion and leaves through the top on removal. An empty tray is always drawn beneath it. The punched-out CD window carries a class mark:

| Class | Mark |
|---|---|
| Music | CD ring and spindle |
| `user:` | Person head and shoulders |
| `device:` | Speaker box and cone |
| `random` | Die with three pips |
| `resume` | Play triangle |
| Empty cartridge | Crossed CD |

Transport:

| State | Icon |
|---|---|
| `playing` | Play triangle |
| `paused` | Pause bars |
| Anything else | Stop square |

A Play/Stop short press sets an optimistic transport state for up to five seconds. The real imported state clears it as soon as it changes. If no real state arrives, the icon returns to the imported state after five seconds.

Shuffle follows the device-local Play Mode. `Normal` shows shuffle disabled, `Random` shows shuffle, and `Random Enhanced` shows the auto-fix icon. Random Enhanced does not change Spotify's shuffle setting.

Repeat follows the imported repeat state. `all` shows repeat, `one` shows repeat once, and `off` shows repeat off.

### Fallback when Home Assistant is unreachable

The imported transport, repeat, and now-playing states become unavailable or empty. The transport shows stop, repeat shows off, and line two is blank. The display never claims playback it cannot verify.

The user and device labels, the Play Mode icon, the volume screen, and the brightness screen read device-local data and stay accurate. The cartridge name is resolved locally from the slot fields.

## 10. LED

### Strip and wiring

The status light is a 5 V WS2812B RGB 5050 strip cut to fifteen individually addressable pixels. Every LED has its own controller IC, so all fifteen animate independently. This is a 5 V strip, not a 12 V WS2811 strip, and it has no three-LED groups.

The `rgb` package drives it with `esp32_rmt_led_strip`, chipset `WS2812`, `rgb_order: GRB`, and `num_leds: ${led_count}`. The data line is the `rgb_data` substitution, which defaults to GPIO21. The pixel count is the `led_count` substitution, which defaults to 15. A shorter strip needs only that number changed. The extra pixel bytes are simply not consumed by a shorter strip. A longer strip leaves pixels beyond `led_count` dark.

Each LED runs the same palette and the same breathing and drift, but with its own random rate, phase, and drift offset generated at boot. The rate stays within plus or minus 8 percent of the base period, and the phase and drift offset cover a full period. The bounds keep the strip reading as one installation while the pixels look independent. The firmware writes the fifteen-pixel buffer directly every 50 ms with no transition.

Fifteen pixels at full white draw about 900 mA worst case. Power the strip from a dedicated 5 V supply rated at 1 A or more and tie its ground to the board ground. Do not power the strip from the ESP. Fit a 330 Ω series resistor on the data line and a capacitor across the strip close to the first pixel.

A 3.3 V data signal into a 5 V WS2812B strip is marginal and is a likely cause of corrupted colours. Use a 74AHCT125 or equivalent powered from the same 5 V supply as the strip, with the strip supply and the ESP sharing ground.

The current byte order is GRB. If white still reads wrong after the level fix, the strip's order is not GRB. Do not try orders at random. Report the current order and the colour that appears for pure red, green, and blue, and the correct order will be chosen once.

### Modes and colours

The RGB package owns the strip. The light entity is internal. The only exposed control is `number.<prefix>_led_brightness`.

| State | Colour family |
|---|---|
| Not playing | White |
| Playing, Play Mode Normal | Cyan |
| Playing, Play Mode Random | Purple |
| Playing, Play Mode Random Enhanced | Blue |

Each pixel breathes on a 2 second sine between 70% and 100% of the brightness number and, for cyan, purple, and blue, drifts through three tones of its family on a 6 second cycle. The rate, phase, and drift offset are randomised per pixel at boot, so the pixels look independent while the strip still reads as one installation. White breathes without drifting.

### Brightness

The brightness number runs from 0 to 100, defaults to 100, and is restored across reboots. Zero is an explicit off state, not a dim frame. While the number is zero, the animation drives the whole strip off once and keeps it off.

### Rejection and acknowledgement

| Event | Colour | Pattern |
|---|---|---|
| Unmatched tag and no free RFID slot | Red | 250 ms on, 250 ms off, then solid while the tag stays |
| Matched `user:` or `device:` cartridge | Green | 250 ms on, 250 ms off, then solid while the tag stays |

Both patterns are uniform across all fifteen pixels, run at full level, and ignore brightness 0. Red is checked before green, so a rejection suppresses an acknowledgement. A different tag replaces the current pattern. Removing the tag clears it after 750 ms. A repeated read of the same tag does not restart the pulse.

### Optimistic colour

A Play/Stop short press sets an optimistic colour family before the real playback state arrives. The next derived recompute from the imported playback state clears it. A Play hold does not touch the LED.

## 11. Buttons

The direct-button package uses five GPIO inputs. Every input is `INPUT_PULLUP` with `inverted: true`, so a press pulls the pin low. Wire every button to GND only.

### Map

| Button | GPIO | Tap | Hold |
|---|---:|---|---|
| Play/Stop | 0 | Play or pause immediately | User menu |
| Backward | 1 | Previous track | Volume down |
| Forward | 2 | Next track | Volume up |
| Random | 3 | Play Mode Normal ↔ Random | Device menu |
| Repeat | 8 | Repeat off → all → one → off | LED configure |

The five button pins are GPIO0, GPIO1, GPIO2, GPIO3, and GPIO8.

### Play/Stop

The Play/Stop input is debounced by 30 ms. A tap publishes the momentary `binary_sensor.<prefix>_play_stop_button` immediately for 200 ms. There is no tap counter and no double-tap gesture. The main automation then pauses a player that is already playing to the selected source, or starts the cartridge or last-played mapping.

A hold of at least 0.6 s opens the user menu. Release commits the menu selection when it moved.

The tap also sets the optimistic transport state and LED colour family. The imported playback state clears them.

### Forward and Backward

Both inputs are debounced by 30 ms. On press, they clear a warning screen and scroll an open menu. While a user menu or device menu is open, the tap and hold actions are suppressed.

- A tap with no menu open sends `media_player.media_next_track` or `media_player.media_previous_track` to `sensor.<prefix>_target_player`.
- A hold of at least 0.6 s starts a volume ramp. Forward ramps up, Backward ramps down. The ramp changes `stored_volume` by 0.10 per second, in 0.02 steps every 200 ms, and calls `media_player.volume_set` on the target player each step.
- Release stops the ramp.
- The ramp needs a real target player. With no target, it does nothing.
- While Repeat is held for LED configure, Forward raises and Backward lowers the LED brightness by 10 percentage points per second. No track skip and no volume ramp occurs.

### Random

The Random input is debounced by 30 ms. On press, it clears a warning screen. On release, it commits the device menu when one is open.

- A tap toggles the local Play Mode between `Normal` and `Random`. Random Enhanced is selected from Home Assistant.
- A hold of at least 0.6 s opens the device menu when at least one device entry is populated.

### Repeat

The Repeat input is debounced by 30 ms. On press, it clears a warning screen.

- A tap reads the imported repeat state and sends `media_player.repeat_set` to the target player with `off → all → one → off`. It needs a real target player.
- A hold of at least 0.6 s enters LED configure and shows the Brightness screen. While the hold continues, Forward raises and Backward lowers the LED brightness by 10 percentage points per second. Release leaves the new brightness in place and returns the status screen.
- LED configure needs no target player.

### Menu interaction and suppression

While a user menu or device menu is open, Forward and Backward scroll, and the volume and LED brightness ramps are suppressed. Play release commits the user menu. Random release commits the device menu.

While Repeat is held for LED configure, Forward and Backward adjust brightness instead of skipping or ramping volume.

Play/Stop stays in Home Assistant for the play and pause decision because that decision needs the cartridge mapping and the last-started playlist. The device exposes only the short tap. Forward, Backward, and Repeat send their service calls from the device and require **Allow the device to perform Home Assistant actions**.

### Boot strapping

GPIO2 and GPIO8 are ESP32-C3 strapping pins. GPIO2 is Forward and GPIO8 is Repeat. The internal pull-ups hold them high at boot, which is the required state. Do not hold Forward or Repeat during power-up.

- GPIO9 is the BOOT pin and is unused by this build.
- GPIO8 may drive the onboard RGB LED on some SuperMini revisions. The Repeat button repurposes that pin.
- Wire buttons to GND only, never to 3.3 V.

## 12. Configuration reference

### Firmware substitutions

These live in `firmware/jukeslot.yaml`.

| Substitution | Default | Purpose |
|---|---|---|
| `device_name` | `jukeslot` | ESPHome base name. `flash_box.sh` supplies it. The MAC suffix is appended at runtime. |
| `device_slug` | `jukeslot` | Home Assistant entity prefix. `flash_box.sh` supplies the final suffixed value. |
| `ap_password_text` | `!secret ap_password` | AP password shown on the Provisioning screen. |
| `wifi_ssid_text` | `!secret wifi_ssid` | Saved SSID shown on the Connecting screen. |
| `ha_heartbeat_url` | `http://10.55.41.6:8123/` | Home Assistant root URL for the link heartbeat. |
| `board` | `esp32-c3-devkitm-1` | ESPHome board identifier. |
| `i2c_sda` | `GPIO4` | I2C data for the OLED. |
| `i2c_scl` | `GPIO5` | I2C clock for the OLED. |
| `spi_sck` | `GPIO6` | PN532 SPI clock. |
| `spi_mosi` | `GPIO7` | PN532 SPI MOSI. |
| `spi_miso` | `GPIO20` | PN532 SPI MISO. |
| `pn532_cs` | `GPIO10` | PN532 chip select. |
| `rgb_data` | `GPIO21` | Data line for the 15-pixel 5 V WS2812B strip. |
| `led_count` | `15` | Number of addressable pixels driven by the rgb package. Set lower for a shorter strip. |

### Pins and buses

| Signal | GPIO | Notes |
|---|---:|---|
| I2C SDA | 4 | OLED at 0x3C, 400 kHz. |
| I2C SCL | 5 | OLED clock. |
| PN532 SCK | 6 | SPI clock. |
| PN532 MOSI | 7 | SPI data to the reader. |
| PN532 MISO | 20 | SPI data from the reader. |
| PN532 SS/CS | 10 | Chip select. |
| Strip data | 21 | RMT output to the 15-pixel 5 V WS2812B strip. |
| BOOT | 9 | Unused by this build. |
| Play/Stop | 0 | Direct button, active low. |
| Backward | 1 | Direct button, active low. |
| Forward | 2 | Direct button, active low. |
| Random | 3 | Direct button, active low. |
| Repeat | 8 | Direct button, active low. |

The I2C bus is compiled into the core, scans at boot, and runs at 400 kHz. The OLED at 0x3C is the only device on it. The PN532 uses SPI on GPIO6, GPIO7, GPIO20, and GPIO10. GPIO4 and GPIO5 are reserved even in a minimal build. The five direct buttons use GPIO0, GPIO1, GPIO2, GPIO3, and GPIO8.

GPIO21 is safe for the strip data line. It is not a strapping pin, not a USB pin, and not an ADC channel. It is the C3 default U0TXD, but the logger runs on USB Serial/JTAG. GPIO9 is the BOOT pin and is unused by this build.

The PN532 polls over SPI. A tag counts as present for 750 ms after its last successful read, and removal is confirmed only after that window.

### Reader

The reader is a PN532 NFC RFID V3 module on SPI. The SPI pins are SCK GPIO6, MOSI GPIO7, MISO GPIO20, and SS/CS GPIO10. VCC is 5 V and GND is common with the ESP and the OLED. The PN532 is the only reader path in this build. Its DIP switch is switch 1 off and switch 2 on for SPI. The module reads the selector only at power-up, so a DIP change needs a power cycle. The OLED alone stays on I2C GPIO4 and GPIO5, so the reader can no longer affect the display. The PN532 returns up to two targets in one command, which is what makes two-tag pairs possible.

The reader publishes `sensor.<prefix>_active_rfid_tag`, `sensor.<prefix>_active_rfid_tag_2`, `sensor.<prefix>_active_rfid_tag_kind`, `sensor.<prefix>_active_rfid_tag_2_kind`, `sensor.<prefix>_tags_read`, and `sensor.<prefix>_poll_time`. Kinds are `user`, `device`, `media`, `other`, and `none`. A tag counts as present for 750 ms after its last successful read. Home Assistant applies the two-tag selection rule in section 4.

### Heartbeat

The device GETs `ha_heartbeat_url` every 3 seconds with a 2 second timeout. A 200 response sets `ha_connected` true and clears the failure count. Two consecutive failures set it false. An ESPHome API client whose `client_info` contains `Home Assistant` also sets and clears the flag directly.

Point the URL at the Home Assistant root. A wrong or unreachable URL can mark the link down even while the API client is connected, which shows the Home Assistant link screen on the OLED.

### Brightness and play modes

`number.<prefix>_led_brightness` runs from 0 to 100, defaults to 100, and is restored. Zero is off.

`select.<prefix>_play_mode` has three options:

| Mode | Spotify shuffle | LED family | Shuffle icon |
|---|---|---|---|
| `Normal` | Off | Cyan | Shuffle disabled |
| `Random` | On | Purple | Shuffle |
| `Random Enhanced` | Unchanged | Blue | Auto-fix |

Random Enhanced is local to the box. Smart Shuffle is read-only in the Spotify Web API, so the box does not change Spotify's shuffle setting in that mode.

The Random button toggles only Normal and Random.

### Optional package dependencies

`firmware/jukeslot.yaml` includes `core` and can include `oled`, `rgb`, and `buttons_direct`.

| Build | Packages | Notes |
|---|---|---|
| Minimal | `core` | PN532 and Home Assistant entities only. |
| LED only | `core`, `rgb` | Valid. |
| Screen | `core`, `rgb`, `oled` | The screen reads the LED Brightness number from `rgb`. |
| Buttons | `core`, `rgb`, `buttons_direct` | The Repeat-hold brightness gesture reads the LED Brightness number from `rgb`. |
| Full | `core`, `rgb`, `oled`, `buttons_direct` | Standard build. |

The OLED and the direct buttons do not depend on each other. Both depend on `rgb`. Including either without `rgb` leaves `led_brightness` undefined at compile time.

### Package tokens and the generator

`tools/new_box.py` fills these tokens in both templates:

| Token | Value |
|---|---|
| `@@DEVICE@@` | `--name`, for example `jukeslot-887360` |
| `@@PREFIX@@` | `--name` with hyphens replaced by underscores |
| `@@DISPLAY@@` | `--display-name`, or `Jukeslot <suffix>` |
| `@@AUTOMATION_ID@@` | The prefix |
| `@@PLAYERS@@` | Comma-separated player ids |
| `@@PLAYERS_JINJA@@` | Single-quoted Python-style list of player ids for Jinja |

The generator rejects an unresolved token. It validates the rendered YAML when PyYAML is installed and skips the check when it is not.

`--name` must match `^[a-z0-9]+(?:-[a-z0-9]+)*$`. It must match the ESPHome runtime name exactly. `--players` is split on commas, trimmed, and must contain at least one id.

The default `--display-name` is `Jukeslot` when the name has no hyphen, otherwise `Jukeslot <last segment>`. The generated files are `homeassistant/packages/<prefix>.yaml` and `homeassistant/dashboards/<prefix>_dashboard.yaml`.

### Retention

Devices are retained for 14 days. The prune automation runs daily at 03:00 and at Home Assistant start, and only while at least one configured player is available. The last-seen map is stored in `input_text.<prefix>_device_seen` as `NN:day` for offline devices only.

### What not to edit by hand

- `homeassistant/packages/<prefix>.yaml` and `homeassistant/dashboards/<prefix>_dashboard.yaml` are generated. Regenerate them with `tools/new_box.py`.
- `device_name` and `device_slug` are build-time substitutions. Do not hardcode a box name in `firmware/jukeslot.yaml`.
- `firmware/secrets.yaml` holds real credentials. It stays local and is ignored by Git. Use `firmware/secrets.example.yaml` as the template.
- The `user_players` map lives in `homeassistant/templates/jukeslot_package.yaml.tmpl`. Edit the template and regenerate, or accept that a hand edit to the generated package is overwritten on the next generation.

## 13. Home Assistant

### The main automation

The tag triggers watch `sensor.<prefix>_active_rfid_tag` and `sensor.<prefix>_active_rfid_tag_2` and read their kind sensors. Home Assistant applies the two-tag selection rule in section 4.

The main automation has four triggers:

| Trigger | Effect |
|---|---|
| Tag placed | Add an unknown tag to the lowest free RFID field, or start a known cartridge. |
| Tag removed | Clear the last tag and random pick, and pause a player playing to the selected device. |
| Play/Stop button | Pause a player already playing to the selected source, or start the cartridge or last-played mapping. |
| Play Mode changed | Apply shuffle to the playing player, or to the last player when it is paused. |

Tag placement:

1. Reads both tags, their kinds, and the selected user and device.
2. If the caller is a person and a user is selected, registers that player in the user registry.
3. Stops if the tag is the last started tag. This suppresses a duplicate read.
4. Re-reads the RFID fields. If the tag is unknown, writes it to the lowest free slot, raises **Jukeslot: new cartridge**, and stops. An unknown tag never starts playback on its first placement.
5. Resolves the matched slot, name, playlist, and reserved command.
6. Handles `resume`, `random` with no candidate, `user:`, and `device:` before the playback path.
7. For a normal or random start, validates the user, player availability, device, source membership, playlist type, and mode.
8. Selects the source, waits up to 10 seconds. On failure, sends warning 1, raises **Jukeslot: device unavailable**, and stops.
9. Pauses any other configured player already playing to that source.
10. Sets shuffle unless the mode is Random Enhanced.
11. Plays the media. Waits up to 30 seconds for `playing`.
12. On success, records the last player and last playlist. On failure, raises **Jukeslot start failed** and records nothing.

Refusals raise **Jukeslot: playback refused** with a specific message. A missing device with an available user also sends warning 0.

Tag removal pauses any configured player that is playing to the selected device. It uses the currently selected device, not the cartridge's device at start time.

Play/Stop:

- If a player is playing to the selected source, pause it.
- If a tag is present, start its cartridge through the tag path.
- If no tag is present and no player is playing to the source, use the last player and last playlist. Resume with `media_play` when that player is paused, otherwise select the source and play.
- If the tag sensor is `unknown` or `unavailable`, raise **Jukeslot tag sensor unavailable** and ignore the press.

### The supporting automations

**Follow current user.** Triggers on `text.<prefix>_user`. Waits one second so a near-simultaneous device change lands first. It acts only when a music cartridge with a real Spotify playlist is on the reader and a configured player is playing. It selects the source on the new user's player, waits for the source, pauses the player that was playing, applies shuffle, and plays the same playlist. It raises **Jukeslot: device transfer refused** when the user, player, or device is not usable.

**Follow device.** Triggers on `text.<prefix>_device`. It acts only when the selected user's player is already playing and the new stored name differs from the previous name. It transfers the active Spotify session to the new source with `media_player.select_source`. It does not pause and does not start a new playlist.

**Select first user.** Described in section 4.

**Refresh devices.** Triggers on player `source_list` changes, Home Assistant start, `text.<prefix>_device`, any `device_NN` change, and every 30 seconds. It appends new names to free numbers, updates the last-seen map, raises **Jukeslot: device registry full** when names do not fit, and rebuilds the device dropdown. It never moves or clears an existing entry.

**Prune devices.** Described in section 3.

**Apply device and apply user.** Write a picker choice into the device text entity. Both require a user context and a changed value.

**Refresh users.** Triggers on start, on `text.<prefix>_user`, on any `user_NN`, and every 30 seconds. Rebuilds the user dropdown as `NN - label`.

**Refresh remove slots and refresh remove users.** Rebuild the remove pickers from populated RFID slots and populated user entries. Each falls back to the first populated option or `--`.

**Fast playback refresh.** Ticks every second while at least one configured player is playing, passes on seconds 0 and 2 of each 5-second window, and calls `homeassistant.update_entity` on the configured players. The average cadence is 2.5 seconds.

### Dashboard cards

The generated dashboard has two views.

Main:

| Card | Contents |
|---|---|
| Now playing | Playback, repeat, and shuffle sensors. |
| Cartridges | Markdown table of Slot, Name, and Playlist. Music rows come first, then a separator, then command and empty rows. Rows without an RFID are hidden. |
| Cartridge config | Slot picker, the picked slot's name and playlist entities, and **Remove selected cartridge**. |
| Config | LED brightness, Play Mode, Device picker, **Remove selected device**, User picker, and **Remove selected user**. |
| Register me | Conditional card, shown only while `sensor.<prefix>_registered_users` is `0`. |

Advanced:

| Card | Contents |
|---|---|
| Note | The slot format of RFID, name, and playlist, plus the two selection entities. |
| RFID 01–32 | All slot RFID entities. |
| Name 01–32 | All slot name entities. |
| Users 01–12 | All user entries. |
| Current user | `text.<prefix>_user` and `sensor.<prefix>_user_label`. |
| Playlist 01–32 | All slot playlist entities. |
| Device registry | `text.<prefix>_device` and `text.<prefix>_device_01` through `_device_24`. |

The Advanced Device registry card lists all 24 device entries, matching the registry.

The Cartridges table labels incomplete rows with **Needs a name and playlist**, **Needs a name**, or **Needs a playlist**. The playlist column shows the stored value, for example `playlist:37i9dQZF1DXcBWIGoYBM5M`, and the device name is escaped for HTML.

### Pickers

The dropdowns are generated helpers, not static lists.

- `input_select.<prefix>_users` lists `NN - label` for populated users, or `--`.
- `input_select.<prefix>_speakers` lists `NN - name`, with ` (offline)` appended for an absent source, or `--`.
- `input_select.<prefix>_slot_pick` and `_remove_slot` list `NN - name` for slots with an RFID, or `--`.
- `input_select.<prefix>_remove_user` lists `NN - label` for populated users, or `--`.

Choosing an option writes only the leading two digits. The `apply user` and `apply device` automations require a user context, so their own option refreshes do not write the selection back.

### Registration map

`script.<prefix>_register_user` contains the `user_players` map. The map is keyed by the 32-character Home Assistant user id. Each entry has:

- `player`, the person's Spotify `media_player` entity.
- `name`, the Home Assistant display name.
- `short`, an optional override for the first-word label.

The caller's map entry wins. If the caller has no entry, the script can use the optional `player` field when the script is called directly. The dashboard button passes no player.

### Notifications

| Notification | Meaning |
|---|---|
| `Jukeslot: new cartridge` | An unknown tag was written to a free slot. Fill its name and playlist. |
| `Jukeslot: no free slots` | All 32 RFID fields are in use. |
| `Jukeslot: playback refused` | The selected user, device, playlist, or mode is not usable for a start. |
| `Jukeslot start failed` | The player did not reach `playing` after the start path. |
| `Jukeslot tag sensor unavailable` | Play/Stop was ignored because the tag sensor was unavailable. |
| `Jukeslot: no current user` | `resume` ran with no selected user. |
| `Jukeslot: user unavailable` | The selected user's player is unavailable. |
| `Jukeslot: no music cartridge` | `random` found no music candidate. |
| `Jukeslot: unknown user` | A `user:` argument matched no registered user. |
| `Jukeslot: unknown device` | A `device:` argument matched no registered device. |
| `Jukeslot: user registered` | A user entry was written or refreshed. |
| `Jukeslot: user not registered` | No player was resolved for the caller. |
| `Jukeslot: user list full` | All 12 user entries are in use. |
| `Jukeslot: invalid user` | The remove script received a number outside 01 through 12. |
| `Jukeslot: user already empty` | The selected user entry is already empty. |
| `Jukeslot: user removed` | The device cleared the user entry. |
| `Jukeslot: invalid slot` | The remove script received a number outside 01 through 32. |
| `Jukeslot: slot already empty` | The selected slot has no cartridge. |
| `Jukeslot: slot removed` | The device cleared the slot. |
| `Jukeslot: invalid device` | The remove script received a number outside 01 through 24. |
| `Jukeslot: device already empty` | The selected device entry is already empty. |
| `Jukeslot: device removed` | The device cleared the entry. The number stays a gap. |
| `Jukeslot: device removal unavailable` | The firmware did not clear the entry. |
| `Jukeslot: device unavailable` | A playback or transfer path could not reach the selected source. |
| `Jukeslot: device transfer refused` | The follow-user path could not move playback. |
| `Jukeslot: device registry full` | More new source names exist than free device numbers. |
| `Jukeslot: device pruned` | A device was absent for 14 days and was removed. |
| `Jukeslot: device selection cleared` | The selected device was pruned, so the selection was cleared. |

## 14. Deployment and upgrades

### First pairing

Home Assistant fixes entity ids when the ESPHome integration entry is created. Set the final `device_name` and `device_slug` before the first add. Renaming the device later does not rename its entities.

If the name is wrong:

1. Remove the ESPHome integration entry.
2. Reflash with the correct `device_name` and `device_slug`.
3. Regenerate the package and dashboard with the matching `--name`.
4. Add the box again and reinstall the package.

### Package changes

Copy the regenerated package into the Home Assistant packages directory and restart Home Assistant. Package sensors, helpers, scripts, and automations are created at startup. The reload services do not create them.

The dashboard needs no restart. Paste the regenerated YAML into the raw configuration editor and save.

Changing the player list requires a new `--players` value, a regenerated package, and a restart. Changing the display label changes the dashboard title and the automation aliases.

### Firmware updates

`tools/flash_box.sh` prefers OTA when exactly one Jukeslot is reachable, otherwise it uses the only serial port. It re-derives the suffix from the MAC each time. Pass `--host`, `--port`, `--mac`, or `--suffix` when discovery is ambiguous.

The script prints the correct `new_box.py` command for the box. Keep the package and firmware names aligned.

### Regeneration

`tools/new_box.py` overwrites both output files. It creates the output directories if needed. It prints the device name, prefix, display label, and players after writing.

The generated package writes `device_13` through `device_24` only when those text entities exist. A package can therefore be installed before or after firmware that adds the 24-entry registry, without writing into missing entities.

### Retention and cleanup

The prune automation runs at Home Assistant start and daily at 03:00. A device absent from every available source list for 14 days loses its number. The selection is cleared when the pruned device is the selected one. A returning device takes the lowest free number.

## 15. Known limitations

**Spotify polling cadence.** Playback state is polled. The fast refresh runs about every 2.5 seconds only while at least one configured player is playing. With nothing playing, the Spotify integration's own 30 second cadence applies. Control is not push-based.

**No local Spotify Connect control.** The firmware does not speak the Spotify Connect protocol. Every play, pause, skip, source, shuffle, repeat, and volume call goes through Home Assistant. Without Home Assistant, the box can still show local state and change its own selections, but it cannot start or move playback. The ESPHome integration option **Allow the device to perform Home Assistant actions** is required for the device-originated calls.

**Offline means absent from the source list.** A device is offline when its stored name is absent from the union of the available players' `source_list`. This is not a network probe. Spotify may omit a device from `source_list` when it has not been active recently, so a reachable speaker can appear offline until it is used from the Spotify app. When no configured player is available, the source set is empty, so every stored device is labelled offline and the prune is suspended rather than removing entries.

**OLED choices that are deliberately absent.** The OLED has no acknowledgement menu or scrolling animation for `user:` and `device:` cartridges. The green LED pulse and the status line are the only confirmation. Ordinary cartridge names are truncated with `..` and never scroll. Only the four reserved forms marquee. There is no `(offline)` word on the OLED, only the Zz mark. Apart from the 300 ms cartridge slide, the warning screen, and the rejection screen, there are no transitions or overlays. The display is a status surface, not a control surface.

**OLED I2C bus.** The core compiles one I2C bus at 400 kHz on GPIO4 and GPIO5. The SSD1306 at address 0x3C is the only device on it. The PN532 is on SPI. The bus scans at boot. Any additional I2C device must tolerate 400 kHz and use a different address. GPIO4 and GPIO5 are reserved even when no OLED is installed.

**Registry limits.** The box holds 32 cartridges, 12 users, and 24 devices. New source names that exceed the free device numbers are dropped and named in a notification. The Advanced dashboard card for the device registry lists all 24 entries.

**One Spotify account per Connect stream.** A single Spotify account cannot stream to two Spotify Connect devices at once. Two boxes playing different music need two accounts and two speakers. A start also pauses any other configured player already playing to the same source.

**The reader is polled.** The PN532 is on SPI. A hung reader needs a power cycle. VCC is 5 V. The DIP switch must stay at switch 1 off and switch 2 on for SPI.

**Random Enhanced is local.** It changes the LED family and the shuffle icon but leaves Spotify's shuffle setting alone. Smart Shuffle is read-only in the Spotify Web API.

**Volume is box-owned.** The speaker volume shown and changed by the box is `stored_volume`, not a continuous mirror of Spotify. External changes are adopted only when they differ by more than 0.02, no ramp is active, and at least 1.5 seconds have passed since the last ramp step. The Volume screen shows for two seconds after an adopted change.

**Device selection does not self-heal.** The user selection repairs itself to the lowest populated entry. The device selection stays empty until a menu, picker, or `device:` command writes it. With an available user and no selected device, playback is refused and the box shows warning 0.

**The warning screen needs the ESPHome link.** Warning codes are sent through the ESPHome action. If the device is offline from Home Assistant, the screen does not appear. The persistent notification still appears.

**Commands must be lowercase.** The ordering pass and the firmware normalizer recognise the exact lowercase forms. A capitalised command is treated as a Spotify reference or rejected by the field guard.

**The provisioning AP name is shared.** The AP SSID is the base `device_name`, `jukeslot`, not the suffixed name. Several boxes provisioned at the same time present the same AP name.

**Tag removal waits for the presence window.** The device publishes `none` after 750 ms without a tag. A lift shorter than that does not clear the tag. A lift long enough to clear it pauses playback, and a re-place starts the cartridge again through the normal path.

**Two tags at most.** The PN532 resolves up to two tags at rest. A third tag is not reported. Two tags of the same kind resolve to one tag by the rule in section 4.

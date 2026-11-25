# Jukeslot — Setup and Usage

This guide takes a box from first flash to playing a cartridge. It assumes the hardware is assembled. Commands run from the repository root, `/var/home/wmthomassen/repos/Jukeslot`.

Before starting, confirm:

- `firmware/secrets.yaml` exists and holds `wifi_ssid`, `wifi_password`, `api_encryption_key`, `ota_password`, and `ap_password`. Start from `firmware/secrets.example.yaml` if it does not.
- `firmware/jukeslot.yaml` includes only the optional packages for hardware that is installed. The default file includes `oled`, `rgb`, and `buttons_direct`.

The Home Assistant package is installed in Users and accounts (section 4), after the first Spotify player entity exists, because the package needs the real player entity id.

---

## 0. Flash the board and fix its name

Do this before adding the box to Home Assistant. The ESPHome name becomes the Home Assistant entity prefix, and Home Assistant fixes entity ids when the integration entry is created. Renaming the device later does not rename the entities.

`name_add_mac_suffix: true` appends the last six hex digits of the chip MAC to the base name. A board whose MAC ends in `887360` gets the runtime name `jukeslot-887360` and the entity prefix `jukeslot_887360`.

1. Connect the board over USB and read its MAC:

   ```bash
   esptool read-mac -p <serial-port>
   ```

   Take the last six hex digits in lower case as `<suffix>`.

2. Compile and upload with two substitutions:

   ```bash
   esphome -s device_name jukeslot -s device_slug jukeslot_887360 compile firmware/jukeslot.yaml
   esphome -s device_name jukeslot -s device_slug jukeslot_887360 upload firmware/jukeslot.yaml
   ```

   `device_name` is the base name, without the MAC suffix. The suffix is added at runtime. `device_slug` is the final entity prefix, with underscores. The firmware imports `sensor.<device_slug>_playback_state`, `sensor.<device_slug>_now_playing`, `sensor.<device_slug>_repeat_state`, `sensor.<device_slug>_target_player`, and `sensor.<device_slug>_volume_level`, so `device_slug` must match the prefix Home Assistant creates.

   Add `--device <host or port>` to the upload command when ESPHome cannot pick the transport.

3. Generate the Home Assistant package and dashboard for the same name:

   ```bash
   python3 -I tools/new_box.py --name jukeslot-887360 --players media_player.spotify_<name>
   ```

   Pass the real Spotify `media_player` entity ids. Separate multiple ids with commas. The generator's defaults are placeholders.

   This writes `homeassistant/packages/jukeslot_887360.yaml` and `homeassistant/dashboards/jukeslot_887360_dashboard.yaml`. Install the package from Users and accounts (section 4).

4. In the examples below, `<suffix>` is the six hex digits and `<prefix>` is `jukeslot_<suffix>`. The device name is `jukeslot-<suffix>`.

---

## 1. Power on and connect to Wi-Fi

1. Connect the 5 V USB supply. The box boots.
2. Watch the OLED. With no successful Wi-Fi connection yet, it shows the provisioning screen:

   ```
   Wi-Fi setup
   SSID
   jukeslot
   PASS
   <your AP password>
   192.168.4.1
   ```

   The AP name is the `device_name` substitution, which is `jukeslot` in the base flash. The password is `ap_password` from `firmware/secrets.yaml`.

   If there is no OLED, the AP still starts.

3. On a phone, join the `jukeslot` Wi-Fi network and enter the password from the OLED or `secrets.yaml`.

   If the phone warns that the network has no internet, choose the option to stay connected.

4. Open a browser and go to [http://192.168.4.1](http://192.168.4.1). The ESPHome captive portal opens.

5. The portal scans nearby networks. Select the home Wi-Fi network, enter its password, and save.

   The ESP32-C3 is 2.4 GHz only. A 5 GHz-only network will not appear.

6. The box saves the credentials and reconnects. The OLED shows `Connecting...` with the saved SSID, then the Home Assistant link screen or the status screen.

7. Reconnect the phone to the home network. From a computer on the same network, open `http://jukeslot-<suffix>.local/`. The device web page loads.

8. If the box cannot join the network, it falls back to the `jukeslot` AP and the provisioning screen returns. Rejoin the AP and repeat from step 4. The usual causes are a wrong Wi-Fi password, a 5 GHz-only network, or weak signal.

If working credentials are compiled into `secrets.yaml`, the box may connect without the portal. Skip to section 2 when it reaches the status screen.

---

## 2. Add the box to Home Assistant

1. Confirm the board was flashed with its final name. The runtime name is `jukeslot-<suffix>` and the entity prefix is `jukeslot_<suffix>`. If the name is wrong, reflash with the correct substitutions and regenerate the package.

2. In Home Assistant, go to **Settings → Devices & Services → Add Integration** and choose **ESPHome**.

3. Enter the connection details:

   - Host: `jukeslot-<suffix>.local` or the device IP
   - Port: `6053`
   - Encryption key: `api_encryption_key` from `firmware/secrets.yaml`

4. Open the new integration entry and click **Configure**.

5. Enable **Allow the device to perform Home Assistant actions**.

   Forward, Backward, and Config send service calls from the device. Without this option those calls are rejected and the buttons appear dead. Play/Stop still works because Home Assistant handles that action itself.

6. Open the device page and confirm the expected entities exist:

   | Entity | Purpose |
   |---|---|
   | `sensor.<prefix>_active_rfid_tag` | Tag UID on the reader |
   | `select.<prefix>_play_mode` | Normal, Random, Random Enhanced |
   | `switch.<prefix>_auto_play_stop` | Cartridge-driven playback |
   | `text.<prefix>_user` | Selected user number, `01`–`12` |
   | `text.<prefix>_device` | Selected device number, `01`–`12` |
   | `text.<prefix>_user_01` … `_user_12` | User registry |
   | `text.<prefix>_device_01` … `_device_12` | Device registry |
   | `text.<prefix>_01_rfid`, `_01_name`, `_01_playlist` … `_32_*` | Slot fields |
   | `binary_sensor.<prefix>_play_stop_button` | Momentary Play/Stop pulse |

   The RGB package adds `number.<prefix>_led_brightness`. The direct-button package adds `binary_sensor.<prefix>_forward_button`, `_backward_button`, and `_config_button`.

   If entities are missing, check that the device is online, the host is correct, and the encryption key matches. Read the ESPHome log.

   If the prefix does not match the flash name, remove the ESPHome integration entry, reflash with the correct substitutions, and add it again. A rename alone does not change existing entity ids.

---

## 3. Connect Spotify

The box needs one Spotify account with Premium for playback. The complete account and user chain, including the developer app, the OAuth redirect, authorization, package installation, and registration, is in Users and accounts (section 4). Work through it in order, then continue with Devices (section 5).

---

## 4. Users and accounts

This section covers the Spotify accounts and the people who use them. It starts with one account and extends to several.

### Create the Spotify developer app

1. Open the [Spotify Developer Dashboard](https://developer.spotify.com/dashboard) and log in with the first Spotify account. Premium is required for playback control.

2. Click **Create app**. Enter any name and description.

3. In **Redirect URIs**, add exactly:

   ```
   https://my.home-assistant.io/redirect/oauth
   ```

4. Under the APIs, select **Web API**. Save the app.

5. Open the app settings. Copy the **Client ID**, then click **View client secret** and copy the **Client Secret**.

The same app authorizes every account you add. Each account authorizes it separately in Home Assistant.

### Authorize each Spotify account

1. In Home Assistant, go to **Settings → Devices & Services → Add Integration** and choose **Spotify**.

2. Paste the Client ID and Client Secret. Submit.

3. A browser window opens for Spotify authorization. Log in with the account that will play music and authorize the app.

4. A player entity appears as `media_player.spotify_<name>`. Confirm the exact id in **Developer Tools → States**.

   If authorization fails, the redirect URI must match character for character, with no trailing slash. Save the app again after adding the URI.

5. For each additional account, add another Spotify integration entry with the same app credentials and authorize that account. Each account produces its own `media_player.spotify_<name>`.

   While the app is in development mode, add each additional Spotify account to the app's user allowlist in the developer dashboard before authorizing it.

6. Premium is required on every account that will play music. A free account can authorize, but play, pause, skip, volume, and source selection fail.

7. One account cannot stream to two Spotify Connect devices at once. Two boxes playing different music need two accounts and two speakers.

### Install the Home Assistant package

1. Generate the package with the command from section 0, using the Spotify player ids from the authorization steps:

   ```bash
   python3 -I tools/new_box.py --name jukeslot-<suffix> --players media_player.spotify_<name>,media_player.spotify_<other>
   ```

   `--name` must match the runtime ESPHome device name exactly, hyphen for hyphen. `--players` takes the comma-separated ids of every Spotify account the box may use.

   This writes:

   - `homeassistant/packages/jukeslot_<suffix>.yaml`
   - `homeassistant/dashboards/jukeslot_<suffix>_dashboard.yaml`

2. Copy the package file into the `packages/` directory of the Home Assistant configuration.

3. Enable packages in `configuration.yaml` if they are not enabled:

   ```yaml
   homeassistant:
     packages: !include_dir_named packages
   ```

4. Restart Home Assistant. Packages are read at startup and the reload services do not pick them up.

5. Confirm the package loaded. **Developer Tools → States** should show these package sensors:

   - `sensor.<prefix>_slot_map`
   - `sensor.<prefix>_matched_player`
   - `sensor.<prefix>_user_label`
   - `sensor.<prefix>_registered_users`
   - `sensor.<prefix>_now_playing`
   - `sensor.<prefix>_random_pick`
   - `sensor.<prefix>_resume_context`
   - `sensor.<prefix>_target_player`
   - `sensor.<prefix>_volume_level`

   **Developer Tools → Actions** should offer `script.<prefix>_set_slot`, `script.<prefix>_register_user`, `script.<prefix>_remove_slot`, and `script.<prefix>_remove_user`.

   If they are missing, the file is in the wrong directory, packages are not enabled, or Home Assistant was not restarted.

### The user_players map

The `register_user` script in the generated package contains a `user_players` map. Each entry maps a Home Assistant user id to that person's Spotify player and display name:

```yaml
user_players:
  "<home-assistant-user-id>":
    player: media_player.spotify_<name>
    name: "First Last"
    # short: "First"
```

- `player` is the Spotify `media_player` entity id for that person. Leave it empty only when the person has no account yet. A person with an empty player cannot register.
- `name` is the Home Assistant account name. The registered label is the first word of `name`.
- `short` is optional. It overrides the first word when two people share a first name.

The **Register me** button passes no player id, so a person whose Home Assistant user id is not in this map cannot register with that button. The script raises **Jukeslot: user not registered**.

To find a person's Home Assistant user id, open **Developer Tools → Template** and render:

```jinja
{% for p in states.person %}
{{ p.name }}: {{ p.attributes.user_id }}
{% endfor %}
```

User ids are 32-character hexadecimal strings. They are not Spotify usernames and not person names. If a person prints an empty value, link the person to a Home Assistant user in **Settings → People** first.

Edit the map in the generated package, then restart Home Assistant. Packages are read at startup.

If you call `script.<prefix>_register_user` directly, you can pass the optional `player` field to bypass the map. The dashboard button does not pass it.

### Register me

The dashboard's **Register me** button runs `script.<prefix>_register_user` with the logged-in Home Assistant user. It:

1. Resolves the player from the `user_players` map.
2. Finds the first empty entry in `user_01` through `user_12`.
3. Writes `entity_id|label` into that entry. The label is the first name from the map.
4. Writes the entry number to `text.<prefix>_user`, which selects that person as the current user.
5. Raises **Jukeslot: user registered**.

The button is visible only while `sensor.<prefix>_registered_users` is `0`. It disappears once at least one user is registered.

If the player is already registered, the script refreshes the label in place, selects that entry, and raises the notification. If all twelve entries are full, it raises **Jukeslot: user list full**.

After the button disappears, run **Developer Tools → Actions → `script.<prefix>_register_user`** while logged in as the person to add them. Use the User dropdown in Config to switch between registered people.

### Users on the device

The device stores twelve user entries, `user_01` through `user_12`, each `entity_id|first name`. They are empty by default.

| Entity | Purpose |
|---|---|
| `text.<prefix>_user` | Selected user number, canonical two digits `01`–`12` |
| `text.<prefix>_user_01` … `_user_12` | User registry |
| `input_select.<prefix>_users` | Dropdown mirror, options `NN label` |
| `sensor.<prefix>_user_label` | Label of the selected user |

- `text.<prefix>_user` is the persisted selection. An invalid write is repaired to the last valid number.
- `input_select.<prefix>_users` shows the registered users as `NN label`. Choosing an option writes its number to `text.<prefix>_user`.
- When no valid user is selected and at least one user is registered, the package selects the first registered user automatically. When no user is registered, the selection is cleared.
- The Play-hold menu lists the populated entries only. It opens after Play/Stop is held for 0.6 seconds. The selected row shows `● 03 Werner`, the rows around it show `03 Bert`, and an empty row in the five-row window shows `-`. Forward and Backward move between entries. Release writes the selected number to `text.<prefix>_user`.
- If no user is registered, the menu does not open.

### Removing a user

1. Open the dashboard's Config card.
2. Choose the user in the **User** dropdown.
3. Press **Remove selected user**.

The button calls `script.<prefix>_remove_user`, which validates the number and calls the device action `esphome.<prefix>_remove_user`. The firmware clears that `user_NN` entry and, when it was the selected user, clears `text.<prefix>_user`. The first-user automation then selects the first remaining user.

The script reports **Jukeslot: invalid user**, **Jukeslot: user already empty**, **Jukeslot: device unavailable**, or **Jukeslot: user removed**.

### Switching users

Hold Play/Stop for at least 0.6 seconds. Forward and Backward move through the registered users. Release selects the highlighted user and closes the menu.

`text.<prefix>_user` changes, and the package follows it. If a cartridge is on the reader and music is playing, the follow-user automation pauses the player that was playing, selects the source on the new account's player, and starts the same playlist. If nothing is playing, the selection changes without starting playback.

The User dropdown in Config changes the same selection.

---

## 5. Devices

Devices are the Spotify Connect speakers the box can start playback on.

### The device registry

The package fills twelve entries, `device_01` through `device_12`, from the union of the `source_list` attribute of every Spotify player passed to `--players`. It trims, de-duplicates, sorts, and keeps the first twelve names.

| Entity | Purpose |
|---|---|
| `text.<prefix>_device` | Selected device number, canonical two digits `01`–`12` |
| `text.<prefix>_device_01` … `_device_12` | Source names |
| `input_select.<prefix>_speakers` | Dropdown mirror, options `NN name` |

- `text.<prefix>_device` is the persisted selection. An invalid write is repaired to the last valid number.
- `input_select.<prefix>_speakers` shows the registered devices as `NN name`. Choosing an option writes its number to `text.<prefix>_device`.
- When the registry is populated and no device is selected, the first entry is selected automatically.
- When the list changes, the box keeps the same device by name when it is still present. Otherwise it keeps the first entry.
- When the list is empty, the selection clears.

### Choosing a device

Use either control:

- The **Device** dropdown in the dashboard's Config card.
- Hold Config for at least 0.6 seconds. The device menu opens. It lists populated entries only, with the selected row as `● 03 Living Room`, other rows as `03 Kitchen`, and `-` for an empty row in the five-row window. Forward and Backward move between entries. Release writes the selected number to `text.<prefix>_device`.

If no device is registered, the menu does not open.

Selecting a device sets the speaker for the next cartridge start or the next Play/Stop start. Running playback follows a new user, not a new device.

### Source names

- The device name must match the Spotify Connect source name exactly, including case and spacing. It is not the Bluetooth name and not the room name.
- `source_list` is populated only while the account has an active or recently active device. If the list is empty, play something on the speaker and reopen the dashboard.
- The device registry has no remove action. It follows `source_list` on the next refresh.

---

## 6. Configure cartridges

### Slot fields

Each of the 32 slots holds three text fields:

| Field | Entity | Max length | Contents |
|---|---|---:|---|
| RFID | `text.<prefix>_NN_rfid` | 64 | Tag UID, uppercase hex with hyphens |
| Name | `text.<prefix>_NN_name` | 64 | Label shown on the OLED |
| Playlist | `text.<prefix>_NN_playlist` | 255 | Spotify reference or one of four commands |

There is no user field. Playback uses the selected user from section 4. The `set_slot` script and the auto-add path store the RFID value in uppercase.

The playlist field accepts a full Spotify link, a `spotify:` URI, a `<type>:<id>` value, a bare ID, or one of four commands:

- A full Spotify link, with or without `?si=` parameters.
- A `spotify:` URI.
- `<type>:<id>`, for example `album:4aawyAB9vmqN3uQ7FjRGTy`.
- A bare ID, which becomes `playlist:<id>`.
- `resume`, `random`, `user:<name or number>`, or `device:<name or number>`.

The device rewrites an accepted Spotify value to `<type>:<id>`, with no `spotify:` prefix. Accepted types are `playlist`, `album`, `artist`, `track`, `show`, and `episode`. An unknown type is rejected, and the field keeps its previous value. The four commands are lowercase and stored as typed.

The firmware guards slot writes. A write during the first five seconds after boot is dropped. An empty write over a non-empty field is dropped. The last-good value is restored, and the device logs one warning per field per boot.

### Playlist commands

| Command | Effect |
|---|---|
| `resume` | Plays whatever the active account already has queued, from where it stopped. Does nothing if it is already playing. |
| `random` | Picks a random music cartridge and uses its playlist. |
| `user:<name or number>` | Switches the active account. |
| `device:<name or number>` | Switches the selected device. |

**`resume`** uses the current user's player. If no current user is selected, it raises **Jukeslot: no current user** and does nothing. It does not change the account or the device. The status line shows the current context as `Resume: <context>` when it fits, otherwise the context alone.

**`random`** considers only music cartridges: a slot with an RFID and a real Spotify `<type>:<id>` value of an accepted type. Slots with `resume` or `random` values, or values that start with `user:` or `device:`, never qualify. Neither does a slot with an empty playlist or a value that does not resolve to an accepted type. The device counts the qualifying slots across all 32, chooses a number in that range, and uses the Nth qualifying slot in slot order. The odds do not depend on where the cartridges sit. With no candidate, it raises **Jukeslot: no music cartridge** and starts no playback. With a candidate, it uses that cartridge's playlist in the normal tag-start path on the current account and selected device. Auto Play/Stop decides whether playback starts, as it does for a normal cartridge. The status line reads `Random: <chosen name>` while the random cartridge is active.

**`user:Werner`** or **`user:01`** switches the active account. A number from 1 to 12 matches `user_NN`. A name matches the entry label or the entity id tail, case-insensitively. A miss raises **Jukeslot: unknown user** and changes nothing. The command does not start a playlist and does not move playback that is already running.

**`device:Soundbar Q990B`** or **`device:02`** switches the selected device. A number from 1 to 12 matches `device_NN`. A name matches the source name case-insensitively. A miss raises **Jukeslot: unknown device** and changes nothing. The command does not start a playlist and does not move playback that is already running.

Inserting a `user:` or `device:` cartridge acknowledges the switch on the box. The device waits 500 ms for Home Assistant to write the new number, then opens the matching menu by itself. It scrolls through the populated entries at 250 ms per entry to the selected one, holds it for one second, and returns to the status screen. When the number is empty or names an unpopulated entry, the menu stops at the first populated entry. The menu is read-only: Forward and Backward do not scroll it, release does not commit, and any button press ends the animation and takes its normal action. The LED blinks green twice, 250 ms on and 250 ms off, at the current brightness, starting with the menu. A rejection takes precedence and cancels or suppresses the green blink. No menu opens when the matching registry has no populated entries.

The command name and prefix are lowercase. The name argument is matched case-insensitively. These four commands are also slot classes and sort into the bottom block of the slot order described in section 7.

### Add a cartridge

1. Set the Device in Config and turn Auto Play/Stop on if the cartridge should start playback by itself.

2. Place an unmapped tag flat on the reader and hold it still.

3. Home Assistant raises the persistent notification **Jukeslot: new cartridge**. It names the slot and says the tag was added with the name and playlist empty. If all 32 slots hold a tag, the device shows **No free slot** on the OLED for three seconds, flashes the LED red twice, and the package raises **Jukeslot: no free slots**.

4. Fill the slot's name and playlist. There are three ways:

   - Open the dashboard's **Cartridge config** card. Choose the slot in the **Slot** picker, then edit the **name** and **playlist** rows that appear.
   - Open `text.<prefix>_NN_name` and `text.<prefix>_NN_playlist` directly in Home Assistant.
   - Run **Developer Tools → Actions → `script.<prefix>_set_slot`** with:

     ```yaml
     slot: "3"
     value: "74-10-37-94|Friday Night|playlist:37i9dQZF1DXcBWIGoYBM5M"
     ```

     The value is `rfid|name|playlist`. The script writes all three fields.

5. To convert a Spotify share link, copy it from **Share → Copy link**:

   ```
   https://open.spotify.com/playlist/37i9dQZF1DXcBWIGoYBM5M?si=abc123
   ```

   Paste the whole link into the playlist field. The device strips `?si=...` and stores `playlist:37i9dQZF1DXcBWIGoYBM5M`.

6. A cartridge with no name shows `Unconfigured` on the OLED. A cartridge with a name but no playlist does not start, and the automation raises a mapping error.

7. To test, lift the cartridge off the reader for at least two seconds, then place it again. With Auto Play/Stop on and a valid Device selected, the playlist starts and the OLED shows the slot name.

8. With Auto Play/Stop on, remove the cartridge and leave it off for two seconds. Playback pauses and the LED turns white.

### The Cartridges table

The dashboard's **Cartridges** card is a read-only table with Slot, Name, and Playlist columns.

- A slot appears only when its RFID field is non-empty.
- The playlist column shows the stored `<type>:<id>` value, for example `playlist:37i9dQZF1DXcBWIGoYBM5M`. A command appears as entered, for example `resume` or `user:Werner`.
- A row with no name and no playlist reads **Needs a name and playlist**. A row with a name but no playlist reads **Needs a playlist**. A row with a playlist but no name reads **Needs a name**.
- Empty slots, `unknown`, `unavailable`, and `none` values are hidden.

### Remove a cartridge

1. Open the dashboard's **Cartridge config** card.
2. Choose the slot in the **Slot** picker.
3. Press **Remove selected cartridge**.

The button calls `script.<prefix>_remove_slot`, which validates the slot and calls the device action `esphome.<prefix>_remove_slot`. The firmware clears the slot's RFID, name, and playlist fields.

The script reports **Jukeslot: invalid slot**, **Jukeslot: slot already empty**, **Jukeslot: device unavailable**, or **Jukeslot: slot removed**.

---

## 7. Slot ordering

The box keeps the 32 slots in a fixed class order. The order is automatic. A slot number is not something the user manages.

### Classes

| Class | Recognised by |
|---|---|
| Music | RFID and a non-command playlist |
| Empty cartridge | RFID and no playlist |
| Unused | No RFID and no command playlist |
| `resume` | Playlist is `resume` |
| `random` | Playlist is `random` |
| `device:` | Playlist starts with `device:` |
| `user:` | Playlist starts with `user:` |

Music and empty cartridges use the RFID field. The commands are `resume`, `random`, `device:<name or number>`, and `user:<name or number>`. A slot whose playlist is a command is classified by that command, with or without an RFID.

The four commands are live. They are also ordering classes and sort into the bottom block described below. Their playback behaviour is in Playlist commands (section 6).

### Order

Top to bottom:

1. Music slots from 01 upward.
2. Empty cartridges immediately after the music.
3. The unused gap.
4. The bottom block, packed down from 32 in the order `resume`, `random`, `device:`, `user:`.

Classes with no members are skipped. Within a class, the first current slot takes the highest available number in the block, the next takes the one below it, and so on.

### Worked examples

Only `user:` slots, at 05, 10, and 20:

| Slot before | Class | Slot after |
|---:|---|---:|
| 05 | `user:` | 32 |
| 10 | `user:` | 31 |
| 20 | `user:` | 30 |

No `resume`, `random`, or `device:` slots exist, so the user class starts at 32. Slots 01–29 are unused.

Add `device:` slots at 04 and 12:

| Slot before | Class | Slot after |
|---:|---|---:|
| 04 | `device:` | 32 |
| 12 | `device:` | 31 |
| 05 | `user:` | 30 |
| 10 | `user:` | 29 |
| 20 | `user:` | 28 |

The device class takes 32 and 31, so the user class starts at 30.

### The re-pack rule

Any add, field edit, or removal re-packs the list. The pass uses the minimum number of moves. Re-naming moves nothing because the order ignores the name. A second pass changes nothing. The same pass runs at boot.

`remove_slot` triggers a re-pack. The dashboard's **Remove selected cartridge** button uses it.

### Manual moves

The device action `esphome.jukeslot_<suffix>_move_slot` takes `from` and `to`, both 1–32. Call it from **Developer Tools → Actions**. If the destination holds any data, the two slots swap. If the destination is empty, the source moves and the old slot is cleared.

A manual move does not trigger a re-pack. It sticks until the next add, field edit, or removal re-packs the list.

---

## 8. Everyday use

### Buttons

| Button | Tap | Double tap | Hold |
|---|---|---|---|
| Play/Stop | Play or pause. The box waits about 400 ms after release to confirm the tap was not part of a multi-tap gesture, then sends the action. | Cycles LED brightness 0 → 50 → 100 → 0 and shows the Brightness screen for about one second. | At least 0.6 s opens the user menu. |
| Forward | Next track on the target player. | | At least 0.6 s ramps volume up by 0.02 every 200 ms, about 10 points per second. |
| Backward | Previous track on the target player. | | At least 0.6 s ramps volume down by 0.02 every 200 ms. |
| Config | Cycles Play Mode Normal ↔ Random. | Cycles repeat off → all → one → off. | At least 0.6 s opens the device menu. |

- While a user menu or device menu opened by a hold is on screen, Forward and Backward scroll the menu and do not change track or volume. The acknowledgement menu is read-only and does not scroll.
- The user menu commits `text.user` on release. The device menu commits `text.device` on release. The acknowledgement menu commits nothing.
- Any button press during the acknowledgement animation ends it and then takes its normal action.
- The menus list populated entries only. If the relevant registry is empty, the menu does not open.
- Play/Stop stays in Home Assistant for the play/pause action because it needs the cartridge mapping and the last-started playlist. The device exposes a momentary `Play/Stop Button` entity for a confirmed short tap.
- Forward, Backward, and Config send their service calls from the device, which requires the ESPHome integration option **Allow the device to perform Home Assistant actions**.

The box owns its volume. `stored_volume` is a device global with `restore_value: true`, so the level survives a reboot. A fresh device starts at 0.5. The volume screen and the Forward/Backward ramps read and write that global. Whenever a target player appears or changes, including at boot, the device pushes the stored value with `media_player.volume_set`. A change made from Spotify or the speaker is adopted back into the global when no ramp is active and at least 1.5 seconds have passed since the last ramp step. The volume screen shows for two seconds after an adopted change.

### LED

The only LED control is the brightness number, 0–100. Zero means off. A Play/Stop double tap cycles the number 0 → 50 → 100 → 0. Colour is automatic:

| State | Colour |
|---|---|
| Not playing | White |
| Playing, Play Mode Normal | Cyan |
| Playing, Play Mode Random | Purple |
| Playing, Play Mode Random Enhanced | Blue |

The LED breathes on a 2 second sine between 70% and 100% and drifts through three tones of its family on a 6 second cycle. White breathes without drifting. A rejected cartridge with no free slot flashes red twice. A `user:` or `device:` cartridge flashes green twice, 250 ms on and 250 ms off, at the current brightness. A rejection takes precedence over the green acknowledgement blink.

### OLED screens

- **Wi-Fi setup:** AP name, AP password, and the captive portal address.
- **Connecting:** the saved SSID and `Please wait`.
- **User menu:** five-row window over populated users, selected row in the middle, `-` for an empty row.
- **Device menu:** five-row window over populated devices, selected row in the middle, `-` for an empty row.
- **Acknowledgement menu:** the matching user or device menu after a `user:` or `device:` cartridge is inserted, stepping through populated entries to the selected one and holding it for one second.
- **Brightness:** bar and percentage for about one second after a Play double tap.
- **Volume:** bar and percentage while a volume ramp is active or an external change was just adopted.
- **No free slot:** the rejected tag for three seconds when all 32 slots hold a tag.
- **Boot splash:** the device `.local` address and IP for four seconds after Home Assistant first connects.
- **Home Assistant link:** logo, spinner, and `Connecting to Home Assistant` when the API client is not connected.
- **Status:** the cartridge name or the `Random:` or `Resume:` line, now-playing song and artist, user on the left, device on the right, then four icons for auto mode, transport, shuffle, and repeat. Only the `Random:` and `Resume:` lines scroll when they are too wide.

See `docs/oled-screens_.md` for the layout and icon reference.

Tag polling runs every 50 ms. The OLED I2C frame at 250 ms is the main-loop load.

### Notifications

| Notification | Meaning |
|---|---|
| `Jukeslot: new cartridge` | An unknown tag was added to a slot. Fill its name and playlist. |
| `Jukeslot: no free slots` | All 32 slots hold a tag. The device also shows **No free slot** for three seconds and flashes the LED red twice. |
| `Jukeslot mapping error` | The cartridge has no selected user, playlist, device, or mode. |
| `Jukeslot start failed` | The player did not reach `playing` within 30 seconds. |
| `Jukeslot tag sensor unavailable` | Play/Stop was ignored because the tag sensor was unavailable. |
| `Jukeslot: no current user` | The `resume` command ran with no selected user. |
| `Jukeslot: no music cartridge` | The `random` command found no music candidate. |
| `Jukeslot: unknown user` | The `user:` command matched no registered user. |
| `Jukeslot: unknown device` | The `device:` command matched no registered device. |
| `Jukeslot: user registered` | The player was added to the user registry and selected. |
| `Jukeslot: user not registered` | No player was supplied and the caller has no `user_players` entry. |
| `Jukeslot: user list full` | All 12 user entries are in use. |
| `Jukeslot: invalid user` | The remove action received a number outside `01`–`12`. |
| `Jukeslot: user already empty` | The selected user entry is already empty. |
| `Jukeslot: user removed` | The device removed the user. |
| `Jukeslot: invalid slot` | The remove action received a number outside `01`–`32`. |
| `Jukeslot: slot already empty` | The selected slot has no cartridge. |
| `Jukeslot: slot removed` | The device cleared the slot. |
| `Jukeslot: device unavailable` | The remove action could not reach the device. |

Errors never go to the LED.

### Minimal box

The core package works without an OLED, RGB LED, or buttons. With Auto Play/Stop on, the cartridge starts and pauses playback. Play Mode, Auto Play/Stop, users, devices, and slots are controlled from Home Assistant or the device web page.

---

## 9. Install and use the dashboard

The generator writes one dashboard per box to `homeassistant/dashboards/jukeslot_<suffix>_dashboard.yaml`. It is a normal Lovelace dashboard and is separate from the ESPHome device page and from the generated Overview, Home, and area views.

The Cartridge config rows and the Advanced editors use the `auto-entities` custom Lovelace card. The Cartridges table is a markdown card. Version 1.16.1 is installed locally as a Lovelace module. Install it as a resource before using those cards.

### Create the dashboard

1. Install the package and restart Home Assistant first, as described in Users and accounts (section 4). The dashboard uses helpers and sensors that the package creates.

2. Go to **Settings → Dashboards**, select **Add dashboard**, then **New dashboard from scratch**.

3. Enter a title, for example `Jukeslot 887360`. Enter a URL that contains a hyphen, for example `jukeslot-887360`. Choose an icon, for example `mdi:music-box`. Turn on **Add to sidebar**.

4. Select **Create**, then open the dashboard.

5. Select **Edit dashboard**, open the three-dot menu, and select **Raw configuration editor**.

6. Replace the editor contents with the full generated YAML. The file starts with `title:` and `views:`.

7. Select **Save**, then **Done**.

If Home Assistant uses YAML-mode dashboards, add the dashboard through `configuration.yaml` and point `filename` at the YAML file. YAML-mode dashboards cannot be edited from the UI.

### Main view

The Main view has five cards:

- **Now playing:** playback state, repeat state, and shuffle state.
- **Cartridges:** a read-only table of Slot, Name, and Playlist. The playlist column shows `<type>:<id>`.
- **Cartridge config:** a Slot picker, the selected slot's name and playlist rows, and the **Remove selected cartridge** button.
- **Config:** LED brightness, Play Mode, Auto Play/Stop, the **Device** dropdown, the **User** dropdown, and the **Remove selected user** button.
- **Register me:** a button shown while `sensor.<prefix>_registered_users` is `0`. It runs `script.<prefix>_register_user` and selects the registered account.

The Cartridges table hides slots with no RFID. A row with no name and no playlist reads **Needs a name and playlist**. A row with a name but no playlist reads **Needs a playlist**. A row with a playlist but no name reads **Needs a name**.

The Cartridge config card lists only slots that hold an RFID. Choosing a slot shows that slot's name and playlist text entities. Tapping a row opens the text entity in the dialog. The playlist accepts a full link, a Spotify URI, a `<type>:<id>` value, or a bare playlist ID. The device stores the canonical `<type>:<id>` form.

The Device and User dropdowns show the registered devices and users as `NN name` and `NN label`. Choosing an entry writes its number to `text.<prefix>_device` or `text.<prefix>_user`.

### Advanced view

The Advanced view has seven cards:

- A note that a slot is `rfid|name|playlist`, the user selection is `text.<prefix>_user`, and the device selection is `text.<prefix>_device`.
- RFID 01–32.
- Name 01–32.
- Users 01–12.
- Current user: `text.<prefix>_user` and `sensor.<prefix>_user_label`.
- Playlist 01–32.
- Device registry: `text.<prefix>_device` and `text.<prefix>_device_01` through `_device_12`.

Use Advanced for raw repairs and bulk inspection. The Main view is the everyday surface.

### Removal

Both removal buttons call package scripts, which validate the selection and call the device actions:

| Dashboard control | Script | Device action |
|---|---|---|
| Remove selected cartridge | `script.<prefix>_remove_slot` | `esphome.<prefix>_remove_slot` |
| Remove selected user | `script.<prefix>_remove_user` | `esphome.<prefix>_remove_user` |

The scripts raise a persistent notification on success or failure.

### Restart and reload

New package entities need a Home Assistant restart. The input helpers, sensors, scripts, and automations appear only after a restart. Reload actions do not create them.

The dashboard file needs no restart. Re-pasting its YAML in the raw configuration editor takes effect when you select **Save**.

---

## Troubleshooting

- **No entities after adding the integration:** check the host, the encryption key, and the ESPHome log. Remove and re-add the integration after correcting a wrong name.
- **Forward, Backward, or Config does nothing:** enable **Allow the device to perform Home Assistant actions** in the integration options.
- **Play does not respond immediately:** the box waits about 400 ms to confirm a single tap. A second tap within that window cycles LED brightness instead.
- **Cartridge is detected but nothing plays:** check the selected user, the selected device, the slot playlist, and Spotify Premium. Read the persistent notification for the specific failure.
- **Register me is missing:** at least one user is already registered. Run `script.<prefix>_register_user` from Developer Tools → Actions while logged in as the person to add.
- **User dropdown shows `--`:** no user is registered. Use Register me or the registration script.
- **Device dropdown shows `--`:** `source_list` is empty. Start playback on the speaker from the Spotify app, then reopen the dashboard.
- **OLED shows `Unconfigured`:** the tag is on the reader but its slot has no name. Fill the name field.
- **OLED shows `Choose your cartridge`:** the reader does not see a tag. Check placement and the RC522 wiring.
- **Tag UID does not match:** copy it from `sensor.<prefix>_active_rfid_tag`. The package compares the UID trimmed and case-insensitively, in uppercase. The `set_slot` script and the auto-add path store the uppercase form.
- **Cartridge config shows no rows:** the selected slot has no RFID. Choose a slot that holds a cartridge or write the RFID field in Advanced.
- **A slot write is ignored:** the write arrived during the first five seconds after boot, tried to empty a non-empty field, or used an unknown playlist type. Check the ESPHome log.
- **A user or slot removal reports an invalid number:** choose a real entry in the User dropdown or the Slot picker before pressing the remove button.
- **A slot number changed after an edit:** the list re-packs automatically. Use `esphome.<suffix>_move_slot` only for a deliberate manual move. See Slot ordering (section 7).
- **A slot remove or move reports an invalid number:** use a slot number from 1 to 32. `move_slot` needs both `from` and `to`.
- **RC522 timing:** tag polling is 50 ms. The OLED I2C frame at 250 ms is the main-loop load, not the reader poll.

---

## Reference links

**Spotify**

- [Spotify for Developers dashboard](https://developer.spotify.com/dashboard)
- [Spotify app concepts](https://developer.spotify.com/documentation/web-api/concepts/apps)
- [Spotify Web API scopes](https://developer.spotify.com/documentation/web-api/concepts/scopes)

**ESPHome**

- [ESPHome documentation](https://esphome.io/)
- [Home Assistant ESPHome integration](https://www.home-assistant.io/integrations/esphome/)

**Home Assistant**

- [Home Assistant Spotify integration](https://www.home-assistant.io/integrations/spotify/)
- [Home Assistant packages](https://www.home-assistant.io/docs/configuration/packages/)
- [My Home Assistant integration](https://www.home-assistant.io/integrations/my/)

**Repository files**

- [Build guide](../README_.md)
- [OLED screens](oled-screens_.md)
- [Tag mapping template](tag-mapping-template_.csv)
- Generated package: `homeassistant/packages/jukeslot_<suffix>.yaml`, created by `new_box.py`
- [Box generator](../tools/new_box.py)

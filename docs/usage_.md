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

   `device_name` is the base name, without the MAC suffix. The suffix is added at runtime. `device_slug` is the final entity prefix, with underscores. The firmware imports `sensor.<device_slug>_playback_state`, `sensor.<device_slug>_repeat_state`, `sensor.<device_slug>_target_player`, and `sensor.<device_slug>_volume_level`, so `device_slug` must match the prefix Home Assistant creates.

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
   | `text.<prefix>_target_speaker` | Spotify Connect source name |
   | `select.<prefix>_play_mode` | Normal, Random, Random Enhanced |
   | `switch.<prefix>_auto_play_stop` | Cartridge-driven playback |
   | `sensor.<prefix>_current_user` | Selected user's player |
   | `text.<prefix>_select_user` | Selects a registered user by entity id |
   | `text.<prefix>_user_01` … `_user_12` | User registry |
   | `text.<prefix>_01_rfid`, `_01_name`, `_01_playlist` … `_32_*` | Slot fields |
   | `binary_sensor.<prefix>_play_stop_button` | Momentary Play/Stop pulse |

   The RGB package adds `number.<prefix>_led_brightness`. The direct-button package adds `binary_sensor.<prefix>_forward_button`, `_backward_button`, and `_config_button`.

   If entities are missing, check that the device is online, the host is correct, and the encryption key matches. Read the ESPHome log.

   If the prefix does not match the flash name, remove the ESPHome integration entry, reflash with the correct substitutions, and add it again. A rename alone does not change existing entity ids.

---

## 3. Connect Spotify

The box needs one Spotify account with Premium for playback. The complete account and user chain, including the developer app, the OAuth redirect, authorization, package installation, and registration, is in Users and accounts (section 4). Work through it in order, then continue with the target speaker in section 5.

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
   - `sensor.<prefix>_target_player`
   - `sensor.<prefix>_volume_level`
   - `sensor.<prefix>_matched_player`
   - `sensor.<prefix>_user_label`

   The device provides `sensor.<prefix>_current_user`. **Developer Tools → Actions** should offer `script.<prefix>_set_slot` and `script.<prefix>_register_user`.

   If they are missing, the file is in the wrong directory, packages are not enabled, or Home Assistant was not restarted.

### The user_players map

The `register_user` script in the generated package contains a `user_players` map. It maps a Home Assistant user id to that person's Spotify `media_player` entity:

```yaml
user_players:
  "<home-assistant-user-id>": media_player.spotify_<name>
```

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
3. Writes `entity_id|display label` into that entry.
4. Writes the same entity id to `text.<prefix>_select_user`, which makes that person the current user.
5. Raises **Jukeslot: user registered**.

The button is visible only while `sensor.<prefix>_current_user` is empty. It disappears once any user is selected. The notification confirms the account is now selected.

If the player is already registered, the script stops without a change. If all twelve entries are full, it raises **Jukeslot: user list full**.

After a user is selected, the button is hidden. Later people switch accounts with the Play-hold menu. To register an account after that point, call `script.<prefix>_register_user` with the `player` field, or add the caller's id to `user_players` and run the action as that user.

### The device side

The device stores twelve user entries, `user_01` through `user_12`, each `entity_id|display label`. They are empty by default. The selected current user is persisted across reboots.

- `sensor.<prefix>_current_user` publishes the selected entity id. It is empty when no user is selected.
- `text.<prefix>_select_user` selects a registered user by entity id. An empty value clears the selection.
- The Play-hold menu opens on the OLED after Play/Stop is held for 0.6 seconds. It lists the registered entries and skips empty, unknown, unavailable, and none values. If no entry is registered, the menu does not open. Forward and Backward move between registered entries. Release selects the highlighted entry and closes the menu.

### Switching accounts

Hold Play/Stop for at least 0.6 seconds. Forward and Backward move between the registered entries. Release selects the highlighted user and closes the menu.

`sensor.<prefix>_current_user` changes, and the package follows it. If a cartridge is on the reader and music is playing, the follow-user automation pauses the old player, selects the source on the new account's player, and starts the same playlist. If nothing is playing, the selection changes without starting playback.

---

## 5. Set the target speaker

1. The **Target Speaker** must be the exact Spotify Connect source name. It is not the Bluetooth name and not the room name.

2. Start playback on the speaker once. In the Spotify app, open the device selector, choose the speaker, and play a track.

3. In Home Assistant, open `media_player.spotify_<name>` in **Developer Tools → States** and read the `source_list` attribute. Copy the speaker entry exactly.

   `source_list` is populated only while the account has an active or recently active device. If it is empty, play something on the speaker again and recheck.

4. Set the speaker from the dashboard's Config card. The dropdown is `input_select.<prefix>_speakers`. It is filled from the `source_list` of every Spotify player passed to `--players`, plus the speaker already stored on the box.

   The `--` entry is a sentinel and is never written to the box. Choosing a real speaker writes it to `text.<prefix>_target_speaker`.

   The raw `text.<prefix>_target_speaker` entity is in the dashboard's Advanced view. Use it when the dropdown has no entry for the speaker.

5. The dropdown refreshes on Home Assistant start, when a player's `source_list` changes, and every 30 seconds. A stored speaker stays selectable even when it is absent from `source_list`.

6. If playback starts on the wrong speaker or nowhere, compare Target Speaker with the player's `source` attribute. A near match routes nothing.

---

## 6. Configure cartridges

### Slot fields

Each of the 32 slots holds three text fields:

| Field | Entity | Max length | Contents |
|---|---|---:|---|
| RFID | `text.<prefix>_NN_rfid` | 64 | Tag UID, uppercase hex with hyphens |
| Name | `text.<prefix>_NN_name` | 64 | Label shown on the OLED |
| Playlist | `text.<prefix>_NN_playlist` | 255 | Spotify reference, stored as `<type>:<id>` |

There is no user field. Playback uses the selected current user. User registration and account switching are in Users and accounts (section 4).

The `set_slot` script uppercases the RFID value. The reader publishes uppercase hex with hyphens.

The playlist field accepts:

- A full Spotify link, with or without `?si=` parameters.
- A `spotify:` URI.
- `<type>:<id>`, for example `album:4aawyAB9vmqN3uQ7FjRGTy`.
- A bare ID, which becomes `playlist:<id>`.

Accepted types are `playlist`, `album`, `artist`, `track`, `show`, and `episode`. The device rewrites an accepted value to `<type>:<id>`. An unknown type is rejected, and the field keeps its previous value.

The firmware guards slot writes. A write during the first five seconds after boot is dropped. An empty write over a non-empty field is dropped. The last-good value is restored, and the device logs one warning per field per boot.

### Add a cartridge

1. Set the Target Speaker and turn Auto Play/Stop on if the cartridge should start playback by itself.

2. Place an unmapped tag flat on the reader and hold it still.

3. Home Assistant raises the persistent notification **Jukeslot: new cartridge**. It names the slot and says the tag was added with the name and playlist empty. If all 32 slots hold a tag, the notification **Jukeslot: no free slots** appears instead.

4. Fill the slot's name and playlist. There are three ways:

   - Open the dashboard's Names and Playlist editors. They list every slot that holds an RFID. Tap a row and edit the text entity in the dialog.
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

7. To test, lift the cartridge off the reader for at least two seconds, then place it again. With Auto Play/Stop on and the Target Speaker correct, the playlist starts and the OLED shows the slot name.

8. With Auto Play/Stop on, remove the cartridge and leave it off for two seconds. Playback pauses and the LED turns white.

---

## 7. Everyday use

### Buttons

| Button | Tap | Hold |
|---|---|---|
| Play/Stop | Toggles playback. If a player is playing on this box's speaker, pause it. Otherwise start the cartridge's playlist, or resume the last-started mapping when there is no cartridge. | At least 0.6 s opens the user menu of registered entries. |
| Forward | Next track on the target player. | At least 0.6 s ramps volume up by 0.02 every 200 ms, about 10 points per second. |
| Backward | Previous track. | At least 0.6 s ramps volume down by 0.02 every 200 ms. |
| Config | Single press cycles Play Mode Normal ↔ Random. Double press cycles repeat off → all → one → off. | A modifier. Holding it for at least 0.6 s shows the Brightness screen. Config plus Forward or Backward changes LED brightness by 100 points per second, a full 0-100 sweep in one second. Holding Config alone changes no value. |

The Play-hold user menu and account switching are described in Users and accounts (section 4).

The volume ramps stop on release and are suppressed while the user menu is open or Config is held. Releasing Config ends brightness mode.

Auto Play/Stop is changed from the dashboard. Random Enhanced is selected from the Play Mode select, not by the Config button.

### Volume

The box owns its volume. A fresh device starts at 0.5, and the value survives reboots. The stored value is pushed to the target player whenever the target appears or changes, including at boot. A change made from Spotify or the speaker is adopted back into the box when no ramp is active and at least 1.5 seconds have passed since the last ramp step. The volume screen shows while a ramp is active and for two seconds after an adopted external change.

### LED

The only LED control is the brightness number, 0–100. Zero means off. Colour is automatic:

| State | Colour |
|---|---|
| Not playing | White |
| Playing, Play Mode Normal | Cyan |
| Playing, Play Mode Random | Purple |
| Playing, Play Mode Random Enhanced | Blue |

The LED breathes on a 2 second sine between 70% and 100% and drifts through three tones of its family on a 6 second cycle. White breathes without drifting.

### OLED screens

- **Wi-Fi setup:** AP name, AP password, and the captive portal address.
- **Connecting:** the saved SSID and `Please wait`.
- **User menu:** up to five registered entries, selected row in the middle.
- **Brightness:** bar and percentage while Config is held after 0.6 seconds. Forward and Backward change the level by five points every 50 ms.
- **Volume:** bar and percentage while a ramp is active or an external change was just adopted.
- **Home Assistant link:** logo, spinner, and `Connecting to Home Assistant` when the API client is not connected.
- **Status:** device name, playlist name, selected user label, and four icons for auto mode, transport, shuffle, and repeat.

See `docs/oled-screens_.md` for the layout and icon reference.

### Notifications

| Notification | Meaning |
|---|---|
| `Jukeslot: new cartridge` | An unknown tag was added to a slot. Fill its name and playlist. |
| `Jukeslot: no free slots` | All 32 slots hold a tag. |
| `Jukeslot mapping error` | The cartridge has no current user, playlist, speaker, or mode. |
| `Jukeslot start failed` | The player did not reach `playing` within 30 seconds. |
| `Jukeslot tag sensor unavailable` | Play/Stop was ignored because the tag sensor was unavailable. |
| `Jukeslot: user registered` | The player was added to the user registry. |
| `Jukeslot: user not registered` | No player was supplied and the caller has no `user_players` entry. |
| `Jukeslot: user list full` | All 12 registry entries are in use. |

Errors never go to the LED.

### Minimal box

The core package works without an OLED, RGB LED, or buttons. With Auto Play/Stop on, the cartridge starts and pauses playback. Play Mode, Auto Play/Stop, Target Speaker, and slots are controlled from Home Assistant or the device web page.

---

## 8. Install and use the dashboard

The generator writes one dashboard per box to `homeassistant/dashboards/jukeslot_<suffix>_dashboard.yaml`. It is a normal Lovelace dashboard and is separate from the ESPHome device page and from the generated Overview, Home, and area views.

The Names and Playlist editors use the `auto-entities` custom Lovelace card. Version 1.16.1 is installed locally as a Lovelace module. Install it as a resource before using those cards.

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

The Main view has four cards:

- **Now playing:** playback state, repeat state, and shuffle state.
- **Config:** LED brightness, play mode, Auto Play/Stop, and the target speaker dropdown.
- **Register me:** a button shown when no current user is selected. It runs `script.<prefix>_register_user` and selects the registered account.
- **Cartridges:** a read-only table plus the Names and Playlist editors.

The Names and Playlist editors are `auto-entities` rows. They list only slots that hold an RFID. Tapping a row opens that slot's text entity in the dialog. The name is shown on the OLED. The playlist accepts a full link, a Spotify URI, a `<type>:<id>` value, or a bare playlist ID.

The Cartridges table shows slot number, name, and playlist ID. It hides slots with no RFID. Rows read **Needs a name and playlist**, **Needs a name**, or **Needs a playlist** when a field is empty. The playlist is reduced to its ID regardless of the stored form. The table never shows the RFID or the player entity.

### Advanced view

The Advanced view has seven cards:

- A note that a slot is `rfid|name|playlist`.
- RFID 01–32.
- Name 01–32.
- Users 01–12.
- Current user.
- Playlist 01–32.
- Target speaker.

Use Advanced for raw repairs and bulk inspection. The Main view is the everyday surface.

### Speaker dropdown

`input_select.<prefix>_speakers` is filled from the `source_list` attribute of every Spotify player passed to `--players`, plus the speaker already stored on the box. The sentinel `--` is never written to the device.

The dropdown refreshes on Home Assistant start, when a player's `source_list` changes, and every 30 seconds. If it shows only `--`, start playback on the speaker from the Spotify app and reopen the dashboard. Empty source lists do not erase the previous options.

### Restart and reload

New package entities need a Home Assistant restart. The input helpers, sensors, scripts, and automations appear only after a restart. Reload actions do not create them.

The dashboard file needs no restart. Re-pasting its YAML in the raw configuration editor takes effect when you select **Save**.

---

## Troubleshooting

- **No entities after adding the integration:** check the host, the encryption key, and the ESPHome log. Remove and re-add the integration after correcting a wrong name.
- **Forward, Backward, or Config does nothing:** enable **Allow the device to perform Home Assistant actions** in the integration options.
- **Cartridge is detected but nothing plays:** check the current user, the slot playlist, the Target Speaker, and Spotify Premium. Read the persistent notification for the specific failure.
- **OLED shows `Unconfigured`:** the tag is on the reader but its slot has no name. Fill the name field.
- **OLED shows `Choose your cartridge`:** the reader does not see a tag. Check placement and the RC522 wiring.
- **Tag UID does not match:** copy it from `sensor.<prefix>_active_rfid_tag`. The package compares the UID trimmed and case-insensitively, in uppercase. The `set_slot` script and the auto-add path store the uppercase form.
- **Speaker is wrong or silent:** make Target Speaker identical to the player's `source` attribute. Play a track first so `source_list` is populated.
- **Names or Playlist editors are empty:** the slot has no RFID yet. Place the cartridge first, or write the RFID field in Advanced.
- **A slot write is ignored:** the write arrived during the first five seconds after boot, tried to empty a non-empty field, or used an unknown playlist type. Check the ESPHome log.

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

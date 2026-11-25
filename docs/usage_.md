# Jukeslot — Setup and Usage

This guide takes a finished box from first power-on to playing a cartridge. It
assumes the hardware is assembled and the firmware is flashed. Commands are run
from the repository root, `/var/home/wmthomassen/repos/Jukeslot`.

Check two things before you start:

- `firmware/secrets.yaml` exists and holds your `wifi_ssid`, `wifi_password`,
  `api_encryption_key`, `ota_password`, and `ap_password`. Start from
  `firmware/secrets.example.yaml` if it does not.
- `firmware/jukeslot.yaml` includes only the optional packages for hardware you
  actually installed: `oled`, `rgb`, `buttons_direct`, or the expander package.

The Home Assistant package is installed in section 3, after the Spotify player
entity exists, because the package needs the real player entity id.

---

## 1. Power on and connect to Wi-Fi

1. Connect the 5 V USB supply. The box boots.
2. Watch the OLED. With no working saved network, it shows the Wi-Fi setup
   screen:

   ```
   Wi-Fi setup
   SSID
   jukeslot-34
   PASS
   <your AP password>
   192.168.4.1
   ```

   The AP name is the ESPHome `device_name`, which is `jukeslot-34`. The
   password is the `ap_password` value from `firmware/secrets.yaml`.

   If you have no OLED, the AP still starts. Continue at step 3.

3. On a phone, open the Wi-Fi settings and join `jukeslot-34`. Enter the
   password shown on the OLED.

   **If this does not work:** the phone may warn that the network has no
   internet and offer to switch back to mobile data. Choose the option to stay
   connected. If it switches away, reopen the Wi-Fi settings and rejoin
   `jukeslot-34`.

4. Open a browser on the phone and go to
   [the captive portal at 192.168.4.1](http://192.168.4.1). The ESPHome
   captive portal opens.

   **If this does not work:** turn off mobile data, make sure the phone is still
   on `jukeslot-34`, and type the address manually. Use `http`, not `https`.

5. The portal scans nearby networks and shows a list. Select your home Wi-Fi
   network, enter its password, and save.

   **If this does not work:** the ESP32-C3 is 2.4 GHz only. A 5 GHz-only SSID
   will not appear and cannot be joined. Use a 2.4 GHz network.

6. The box saves the credentials and reconnects. The OLED changes to
   `Connecting...` with the target SSID, then to the status screen.

7. Reconnect the phone to your home network. From a computer on the same
   network, open
   [the device page at jukeslot-34.local](http://jukeslot-34.local/). The device
   web page loads with
   Play Mode, Auto Play/Stop, Target Speaker, Active RFID Tag, Status LED, and
   Slot 01 through Slot 32.

   **If this does not work:** `.local` needs mDNS. If it does not resolve, find
   the device IP in the ESPHome log or in your router's client list and open
   `http://<ip>/`.

8. If the box cannot join the network, it falls back to the `jukeslot-34` AP
   and the setup screen returns. Rejoin the AP and repeat from step 4. The usual
   causes are a wrong Wi-Fi password, a 5 GHz-only network, or being out of
   range.

   **If the AP does not appear at all:** power-cycle the box. If it still does
   not appear, the flashed credentials may be wrong. Correct
   `firmware/secrets.yaml` and flash again.

> If you compiled working Wi-Fi credentials into `secrets.yaml`, the box may
> connect on its own and go straight to the status screen. In that case skip to
> section 2.

---

## 2. Connect to Home Assistant

1. Before adding the box to Home Assistant, confirm the name. In
   `firmware/jukeslot.yaml`:

   ```yaml
   device_name: jukeslot-34
   friendly_name: ${device_name}
   ```

   Set both to the name you want, flash, and only then add the integration.
   Home Assistant builds the entity ids from this name when the integration
   entry is created. Renaming the device later does not rename the entities.

2. In Home Assistant, go to **Settings → Devices & Services → Add Integration**
   and choose
   [**ESPHome**](https://www.home-assistant.io/integrations/esphome/).

3. Enter the connection details:

   - Host: `jukeslot-34.local` or the device IP
   - Port: `6053`
   - Encryption key: the `api_encryption_key` value from
     `firmware/secrets.yaml`

   Submit.

4. The integration entry appears. Open it and click **Configure**.

5. Enable **Allow the device to perform Home Assistant actions** and submit.

   This is the step people miss. Without it, the device's button service calls
   are rejected and Forward, Backward, and Config appear dead. Play/Stop still
   works because Home Assistant handles that one itself.

6. Open the device page at **Settings → Devices & Services → ESPHome →
   jukeslot-34**. Confirm these entities exist:

   - `sensor.jukeslot_34_active_rfid_tag`
   - `text.jukeslot_34_target_speaker`
   - `select.jukeslot_34_play_mode`
   - `switch.jukeslot_34_auto_play_stop`
   - `text.jukeslot_34_slot_01` through `text.jukeslot_34_slot_32`

   **If the entities are missing:** the device is offline, the host is wrong, or
   the encryption key does not match. Check the ESPHome log.

   **If the prefix is not `jukeslot_34`:** the device was added under a different
   name. Remove the ESPHome integration entry, fix `device_name` and
   `friendly_name`, flash, and add it again. The old entity ids will not change
   on a rename alone.

---

## 3. Connect Spotify, including app creation

1. Open the
   [Spotify Developer Dashboard](https://developer.spotify.com/dashboard) and
   log in with the Spotify
   account that will play the music. That account must have Premium for
   playback control.

2. Click **Create app**. Enter any name and description.

3. In **Redirect URIs**, add exactly this value,
   [the My Home Assistant OAuth redirect URI](https://my.home-assistant.io/redirect/oauth):

   ```
   https://my.home-assistant.io/redirect/oauth
   ```

   This redirect is handled by Home Assistant's
   [My Home Assistant integration](https://www.home-assistant.io/integrations/my/).

4. Under the APIs, select **Web API**. Save the app.

5. Open the app and go to **Settings**. Copy the **Client ID**. Click **View
   client secret** and copy the **Client Secret**.

6. In Home Assistant, go to **Settings → Devices & Services → Add Integration**
   and choose
   [**Spotify**](https://www.home-assistant.io/integrations/spotify/).

7. Paste the Client ID and Client Secret. Submit.

8. A browser window opens for Spotify authorization. Log in with the same
   account you used in step 1 and authorize the app.

9. Back in Home Assistant, a player entity appears:
   `media_player.spotify_<name>`. The `<name>` comes from the Spotify account
   display name. Confirm the exact id in **Developer Tools → States**.

   **If authorization fails:** the redirect URI must match character for
   character, with no trailing slash. Save the app again after adding it, and
   use the same Spotify account in the dashboard and in the browser.

10. Playback control requires Premium. A free account can authorize, but play,
    pause, skip, volume, and source selection will fail.

11. One account cannot stream to two Spotify Connect devices at once. For two
    boxes playing different music at the same time you need a second account
    and a second speaker.

### Install the Home Assistant package

12. Generate the package for this box, using the real player entity:

    ```
    python3 -I tools/new_box.py --name jukeslot-34 --players media_player.spotify_<name>
    ```

    This writes `homeassistant/packages/jukeslot_34.yaml` and
    `homeassistant/dashboards/jukeslot_34_dashboard.yaml`. The `--name` value
    must match the ESPHome `device_name` exactly, hyphen for hyphen. The entity
    prefix becomes `jukeslot_34`.

13. Copy `homeassistant/packages/jukeslot_34.yaml` into the `packages/`
    directory of your Home Assistant configuration.

14. Enable
    [packages](https://www.home-assistant.io/docs/configuration/packages/) in
    `configuration.yaml` if you have not already:

    ```yaml
    homeassistant:
      packages: !include_dir_named packages
    ```

15. Restart Home Assistant. Packages are read at startup and the reload
    services do not pick them up.

16. Confirm the package loaded. **Developer Tools → States** should show
    `sensor.jukeslot_34_matched_name` and `sensor.jukeslot_34_target_player`.
    **Developer Tools → Actions** should offer `script.jukeslot_34_set_slot`.

    **If they are missing:** the file is in the wrong directory, packages are not
    enabled, or Home Assistant has not been restarted.

17. Optional: import `homeassistant/dashboards/jukeslot_34_dashboard.yaml` as a
    Lovelace dashboard to get the slot editor and status cards.

---

## 4. Find the device and speaker names

1. The OLED title is `<device name>.local`. For this box that is
   `jukeslot-34.local`.

2. The Home Assistant entity prefix is the device name with hyphens turned into
   underscores. `jukeslot-34` becomes `jukeslot_34`, so the slots are
   `text.jukeslot_34_slot_01` through `_slot_32`.

3. The **Target Speaker** must be the exact Spotify Connect source name, not the
   Bluetooth name and not the room name. Set it in
   `text.jukeslot_34_target_speaker`, either on
   [the device page at jukeslot-34.local](http://jukeslot-34.local/) or in
   Home Assistant.

4. To find the exact name, start playback on the speaker once. In the Spotify
   app, open the device selector, choose the speaker, and play a track.

5. In Home Assistant, go to **Developer Tools → States**, open
   `media_player.spotify_<name>`, and read the `source_list` attribute. Copy the
   speaker entry exactly.

   You can also open the media player card and use its source selector to read
   the same names.

6. Caveat: `source_list` is only populated when the account has an active or
   recently active device. If it is empty, play something on the speaker again
   and recheck.

7. Optional: surface the list as a sensor. Add this to `configuration.yaml` or a
   package, replacing the entity id with your player:

   ```yaml
   template:
     - sensor:
         - name: "Spotify Sources"
           unique_id: spotify_sources
           state: "{{ (state_attr('media_player.spotify_<name>', 'source_list') or []) | join(', ') }}"
   ```

   Reload template entities or restart Home Assistant. The sensor can then go on
   a dashboard.

8. Enter the exact source name into Target Speaker. Case and spacing matter. The
   automation compares it with the player's `source` attribute, and a near match
   routes nothing.

   **If playback starts on the wrong speaker or nowhere:** play a track, check
   the `source` attribute on the player, and make Target Speaker identical to it.

---

## 5. Configure a cartridge for a new playlist or user

1. Set Target Speaker (section 4) and turn Auto Play/Stop on if you want the
   cartridge to start playback by itself. The switch is
   `switch.jukeslot_34_auto_play_stop`.

2. Place an unmapped tag flat on the reader and hold it still.

3. Within a few seconds Home Assistant raises the persistent notification
   **Jukeslot: new cartridge**. It says the UID was added to a slot such as
   `text.jukeslot_34_slot_05`, and that slot now contains `<uid>|||`.

   The UID is also visible in `sensor.jukeslot_34_active_rfid_tag`, in uppercase
   hex with hyphens, for example `74-10-37-94`.

   **If no notification appears:** the package automation is not loaded, or the
   tag is already mapped to a slot. Check the trace under
   **Settings → Automations & Scenes → Jukeslot 34**.

   **If the notification says no free slots:** all 32 slots are used. Clear one
   and try again.

4. Open the slot named in the notification. Either open
   [the device page at jukeslot-34.local](http://jukeslot-34.local/) and find
   that Slot 01–32 field, or open the
   `text.jukeslot_34_slot_NN` entity in Home Assistant.

5. Replace the whole value with four fields separated by three `|` characters:

   ```
   rfid|name|user|playlist
   ```

   Example:

   ```
   74-10-37-94|Friday Night|media_player.spotify_<name>|spotify:playlist:37i9dQZF1DXcBWIGoYBM5M
   ```

6. The fields mean:

   | Field | Value | Example |
   |---|---|---|
   | `rfid` | The tag UID exactly as the reader publishes it | `74-10-37-94` |
   | `name` | Human-readable label shown on the OLED | `Friday Night` |
   | `user` | Spotify media player entity | `media_player.spotify_<name>` |
   | `playlist` | Spotify URI | `spotify:playlist:37i9dQZF1DXcBWIGoYBM5M` |

   The name is truncated at 20 characters on the OLED. Do not put a `|` inside
   any field.

7. To convert a Spotify share link, copy it from **Share → Copy link**:

   ```
   https://open.spotify.com/playlist/37i9dQZF1DXcBWIGoYBM5M?si=abc123
   ```

   Drop the `?si=...` query string, keep the playlist ID, and prepend
   `spotify:playlist:`:

   ```
   spotify:playlist:37i9dQZF1DXcBWIGoYBM5M
   ```

8. Save the slot. On [the device page](http://jukeslot-34.local/), click the
   **Set** button next to the text field. In Home Assistant, submit the entity
   value. The entity state should now show the full four-field string.

9. The reliable way to write a slot from Home Assistant is **Developer Tools →
   Actions → `script.jukeslot_34_set_slot`**. Fill the fields:

   - `slot`: `3`
   - `value`: `74-10-37-94|Friday Night|media_player.spotify_<name>|spotify:playlist:37i9dQZF1DXcBWIGoYBM5M`

   Run it. This writes `text.jukeslot_34_slot_03`.

10. Test it. Lift the cartridge off the reader for at least 2 seconds, then place
    it again. The removal debounce is 2 seconds, so a quick lift is ignored.

11. With Auto Play/Stop on and Target Speaker correct, the mapped playlist
    starts on the speaker. The OLED shows the mapped name and the LED shows the
    Play Mode colour. With Auto off, the tag is detected but nothing starts
    until you press Play/Stop.

12. Remove the cartridge and leave it off for 2 seconds. Playback pauses and the
    LED turns white.

**If this does not work:**

- OLED shows `Unconfigured`: a tag is present but the `name` field is empty.
- OLED shows `No cartridge`: the reader does not see a tag. Check placement and
  the wiring.
- Persistent notification **Jukeslot mapping error**: the slot is missing a
  valid player, playlist, or Target Speaker. The message names the slot.
- Persistent notification **Jukeslot start failed**: the player did not reach
  `playing` within 30 seconds. Check the source name, Premium, and the URI.
- The UID does not match: copy it from `sensor.jukeslot_34_active_rfid_tag`
  rather than typing it by hand. Comparison is exact string equality.

---

## 6. Everyday use

The four direct buttons:

- **Play/Stop:** tap to pause when something is playing. When paused or idle,
  tap to resume, or to start the cartridge's playlist.
- **Forward:** tap for the next track. Hold for 0.6 seconds or longer to ramp the
  volume up by 1% per second. Release to stop.
- **Backward:** tap for the previous track. Hold to ramp the volume down by 1%
  per second. Release to stop.
- **Config:** single press cycles Play Mode Normal → Random → Random Enhanced.
  Double press cycles repeat off → all → one. Hold toggles Auto Play/Stop.

Holding Play/Stop for 0.6 seconds cycles the status LED manually through off,
blue, purple, cyan, and white. The next automatic update from Home Assistant
overrides it.

LED colours:

- Blue: Play Mode Normal.
- Purple: Play Mode Random.
- Cyan: Play Mode Random Enhanced.
- White: nothing is playing.

Errors go to persistent notifications, never the LED.

OLED screens:

- **Wi-Fi setup:** AP name, AP password, and
  [the captive portal at 192.168.4.1](http://192.168.4.1).
- **Connecting:** the saved SSID and `Please wait`.
- **Status:** `<device>.local`, the mapped playlist name or `No cartridge` or
  `Unconfigured`, and four icons for auto mode, transport, shuffle, and repeat.
- **Volume:** a bar and percentage, shown only while a Forward or Backward hold
  is ramping the volume.

The OLED, LED, and buttons are optional. A minimal box still works through Home
Assistant and the cartridge alone.

---

## 7. Install and use the dashboard

Each box gets a small Lovelace dashboard with two views: **Main** for everyday
use and **Advanced** for raw repair work. The generator writes it to
`homeassistant/dashboards/jukeslot_34_dashboard.yaml`. You paste its contents
into a dashboard you create in the Home Assistant interface.

This dashboard is separate from the ESPHome device page and from the
auto-generated Overview and area views. Editing or deleting it does not touch
the device page.

### Generate the file

1. Run the generator from the repository root:

   ```
   python3 -I tools/new_box.py --name jukeslot-34 --players media_player.spotify_<name>
   ```

   This also rewrites `homeassistant/packages/jukeslot_34.yaml`. Install that
   package and restart Home Assistant first, as described in section 3. The
   dashboard uses input helpers and sensors that only exist after that restart.

The menu names below were checked against the official Home Assistant dashboard
documentation and the current frontend labels. This box runs Home Assistant
2026.11.1. If a label has moved in a later release, the raw YAML editor may be
shown under a different name.

### Create the dashboard and paste the YAML

1. Go to **Settings → Dashboards**.
2. Select **Add dashboard**.
3. Choose **New dashboard from scratch**.
4. In the **Add dashboard** dialog, enter a **Title**, for example `Jukeslot 34`.
   Enter a **URL**. The URL must contain a hyphen, for example
   `jukeslot-34`. Choose an **Icon**, for example `mdi:music-box`. Turn on
   **Add to sidebar**. Leave **Admin-only** off unless only administrators
   should see this box.
5. Select **Create**. The new dashboard opens or appears in the sidebar.
6. Open the dashboard, then select **Edit dashboard** (the pencil icon in the
   top-right corner).
7. Open the three-dot menu (**Open dashboard menu**), then select
   **Raw configuration editor**.
8. Replace the entire contents of the editor with the full generated YAML. The
   file starts with `title:` and `views:` at the top level. Paste all of it.
9. Select **Save**, then **Done**.

**Edit in YAML is a different command.** That label appears when you edit one
view or one card and changes only that piece. For the whole dashboard use
**Raw configuration editor**.

If your Home Assistant stores dashboards in YAML mode (`mode: yaml` under
`lovelace:` in `configuration.yaml`), the UI editor is disabled. In that case
add the dashboard through `configuration.yaml` and point `filename` at a YAML
file, per the official dashboard documentation. YAML-mode dashboards cannot be
edited from the UI.

### Put it in the sidebar

- During creation, the **Add to sidebar** checkbox does this.
- Later, go to **Settings → Dashboards**, open the three-dot menu on the
  dashboard row, select **Edit**, turn on **Add to sidebar**, then select
  **Update**.
- To change the order or hide it for one user, open that user's profile, find
  **Change the order and hide items from the sidebar**, select **Edit**, drag
  or toggle, then select **Save**. That order is stored per user and synced to
  all of that user's devices.

### Make it a default page

Home Assistant supports both a system default and a per-user default.

- **System default, administrator:** go to **Settings → Dashboards**, open the
  three-dot menu, select **Set as default**, and confirm. This applies to every
  user who has not chosen a personal default.
- A dashboard marked **Admin-only** cannot be set as default. Turn that
  restriction off first.
- **Per-user default:** open your user profile, find the **Dashboard**
  dropdown, and pick the Jukeslot dashboard. Users who choose a personal
  dashboard are not affected by the system default.

### What each card shows

**Main** is the everyday page and has three cards.

- **Add or change cartridge:** the **Target speaker** dropdown and the
  **Playlist** text field, plus a short hint about the `Name|link` format.
- **Now playing:** playback state, repeat, shuffle, the matched cartridge
  name, the current user, the play mode control, and the auto play/stop
  switch.
- **Cartridges:** a markdown table of slot number, name, and playlist ID only.
  It never prints the RFID or the `media_player` entity.

**Advanced** has two cards.

- A note that a slot is `rfid|name|user|playlist`.
- An entities card with `text.jukeslot_34_target_speaker` and all 32 slot text
  entities, for when you need the raw string.

The raw slots are deliberately absent from Main. Each slot is one packed
four-field string. A stray `|`, a truncated id, or a missing user silently
breaks playback and is hard to spot in a list of 32 rows. The everyday flow
writes the complete string in one action, so the raw editor stays one tap away
in Advanced and is used for repairs, debugging, and bulk pastes.

### The Cartridges table rule

- A slot appears only when its RFID field is non-empty. That includes a value
  like `DC-9A-0A-49|||`, which is what the device writes when it auto-adds a
  cartridge whose playlist it does not know.
- Those rows read **Needs a name and playlist**, so you can see at a glance
  which cartridges still need configuring.
- A row with a name but no playlist reads **Needs a playlist**. A row with a
  playlist but no name reads **Needs a name**.
- Fully empty slots and slots with the value `unknown`, `unavailable`, or
  `none` are hidden. The device fills empty slots automatically, so listing
  them would only add noise.
- The playlist is reduced to its ID, for example `37i9dQZF1DXcBWIGoYBM5M`, no
  matter whether the stored value is a URI, a full link, or a bare ID.
- The table shows slot number, name, and playlist ID only. It never shows the
  RFID or the `media_player` entity.

### The playlist field

`input_text.jukeslot_34_playlist_input` accepts four forms:

- `Name|link`, for example
  `Friday Night|https://open.spotify.com/playlist/37i9dQZF1DXcBWIGoYBM5M?si=abc`.
- A full Spotify playlist link, with or without `?si=` tracking parameters.
- A Spotify URI, for example `spotify:playlist:37i9dQZF1DXcBWIGoYBM5M`.
- A bare playlist ID, for example `37i9dQZF1DXcBWIGoYBM5M`.

The name is optional. Without a `|name`, the playlist ID becomes the OLED name.
The `?si=` parameters are stripped before the slot is written.

**To copy a playlist link from Spotify:** open the playlist, open its three-dot
menu, choose **Share**, then **Copy link to playlist**. Paste that into the
Playlist field, with or without a `Name|` prefix.

**Put a cartridge on the reader first.** The automation writes the link into
the slot for the cartridge that is currently on the reader. If the reader has
no known tag, it uses the next empty or unknown slot. If no cartridge is
present, nothing is written and a persistent notification explains why.

Albums, artists, tracks, and other Spotify links are rejected on purpose. The
box plays playlists only. When the link kind is not `playlist`, the automation
raises a **Jukeslot: unsupported link** notification and writes nothing. A
failed write raises **Jukeslot: playlist not applied** and names the tag, slot,
and user it tried. On success the Playlist field is cleared automatically.

### The speaker dropdown

`input_select.jukeslot_34_speakers` is filled by the **refresh target
speakers** automation from the `source_list` attribute of every Spotify
account the package was generated with, that is every account passed to
`--players`. The lists are merged, de-duplicated, sorted, and prefixed with a
`--` sentinel.

Choosing a real speaker writes it to `text.jukeslot_34_target_speaker`, which
is the entity the box reads. The `--` sentinel is never written to the box.

**Caveat:** `source_list` is only populated while an account has an active or
recently active Spotify Connect device. If the dropdown shows only `--`, start
playback on the speaker from the Spotify app, then reopen the dashboard. The
automation skips empty source lists, so it does not erase the previous options.

### Automatic user selection

When you type a playlist, the automation chooses the Spotify `media_player` in
this order:

1. The user who typed it, looked up in the `user_players` map by Home Assistant
   user id.
2. The user already stored in the target slot.
3. The last user seen, `input_text.jukeslot_34_last_user`.

The caller wins because private playlists only play on the account that can see
them. The person adding the cartridge should own the playback.

The map lives in the **set slot from playlist** automation in the package:

```yaml
user_players:
  "9531888aa2e641d7a5f95c442ea2de6b": media_player.dungeon_spotify_werner
```

**To add a second Spotify account:**

1. Regenerate the package with both accounts in `--players`, then reinstall it
   and restart Home Assistant:

   ```
   python3 -I tools/new_box.py --name jukeslot-34 \
     --players media_player.spotify_first,media_player.spotify_second
   ```
2. Find the Home Assistant user id of the person who uses that account. In
   **Developer Tools → Template**, render:

   ```jinja
   {% for p in states.person %}
   {{ p.name }}: {{ p.attributes.user_id }}
   {% endfor %}
   ```

   User ids are 32-character hexadecimal strings. They are not Spotify
   usernames and not person names.
3. Add a line under `user_players` with that id and the account's
   `media_player`:

   ```yaml
   "0123456789abcdef0123456789abcdef": media_player.spotify_second_account
   ```

4. Restart Home Assistant, because packages and their automations are read at
   startup.
5. Test it: sign in as that user, put a cartridge on the reader, type a
   playlist, then check that the slot's third field holds that account's
   `media_player`.

If a person is not linked to a Home Assistant user, the template above prints
an empty value for that person. Link the person to the user in
**Settings → People** before using this method. If the user id is missing from
the map, the automation falls back to the slot's existing user, then to the
last user.

### Optional access from the Overview

A dashboard cannot be embedded inside another dashboard. To get a shortcut from
your Overview, add a **Button** card:

```yaml
type: button
name: Jukeslot
icon: mdi:music-box
tap_action:
  action: navigate
  navigation_path: /jukeslot-34/main
```

Replace `jukeslot-34` with the URL you chose when creating the dashboard. The
`main` segment is the Main view path. The dashboard path without a view opens
the first view.

### Restart and independence

- The package's input helpers, sensors, scripts, and automations appear only
  after a Home Assistant restart. Reload actions do not create them. If you
  paste the dashboard before restarting, its rows show as unavailable.
- This dashboard is independent of the ESPHome device page under
  **Settings → Devices & Services** and of the generated Overview and area
  views. It is a normal Lovelace dashboard, so packages never overwrite it and
  deleting it leaves the device page untouched.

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
- [Generated package for jukeslot-34](../homeassistant/packages/jukeslot_34.yaml)
- [Box generator](../tools/new_box.py)

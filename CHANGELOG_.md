# Changelog

## 1.0.0 — 2026-11-26

First release of the Jukeslot RFID cartridge jukebox.

- RFID cartridge playback on Spotify Connect speakers, with a required core firmware and optional OLED, RGB LED, and direct-button packages.
- Per-type cartridge icons for music, user, device, random, resume, and blank cartridges, with the insert and remove slide animation. The empty slot stays static behind the cartridge.
- Two-Z offline mark on the OLED for registered devices that are not reachable.
- Reserved playlist commands `resume`, `random`, `user:`, and `device:`.
- Sticky 24-number device registry and 12-number user registry. Entry numbers stay fixed, gaps are preserved, and offline devices carry a label.
- Full-screen warning for **No device selected** and **Device unavailable**.
- Three-line status screen with the cartridge name, the now-playing line, and the user and device labels. Overflowing lines marquee.
- Hold menus for users and devices. They list populated entries only, scroll with Forward and Backward, and commit on release only after the highlight moved.
- LED colour follows playback and Play Mode, with a 0 to 100 brightness control and a 2 s breathing animation. A matched `user:` or `device:` cartridge gives one 250 ms pulse, then solid green. A rejection gives one 250 ms pulse, then solid red. Both run at full level even at brightness 0 and end when the cartridge leaves the reader.
- 400 kHz I2C bus for the SSD1306 OLED.
- Auto Play/Stop is removed. Playback follows the cartridge and the Home Assistant automation.
- Per-box Home Assistant package and dashboard generation with `tools/new_box.py`, plus `tools/flash_box.sh` for MAC-derived naming.

# Deferred features

A backlog of features that were discussed and deliberately left out of the
current build. Each entry records what the feature does, why it is not built,
and what it would touch. Nothing here is scheduled.

---

## 1. Reserved playlist IDs: `blank` and `random`

The `NN_playlist` field normally takes a Spotify link, a `type:id` value, or a
bare ID. Two literal values are reserved as commands rather than URIs. Both
must be recognised before the normalisation runs and must be rejected by it, so
neither is ever rewritten into `playlist:blank` or `playlist:random` and sent
to Spotify as a type.

### `blank`

Do not start a playlist. Move the active playback to the current user's Spotify
account and press play, so whatever was already queued on that account
continues from where it stopped. If that account has nothing queued, nothing
happens.

### `random`

Pick a random slot that has a registered cartridge and play that slot's
playlist instead. A slot is registered when it has an RFID and a complete
three-field playlist. A slot with a name but no playlist is not a candidate, and
neither is a slot whose playlist is itself a reserved value. When no candidate
exists, raise a notification and start no playback.

### Behaviour

Both are per-slot values, stored like any other playlist. A cartridge carrying
`blank` or `random` behaves that way every time it is placed.

### Special cartridge icons

When the active cartridge's playlist value is `blank` or `random`, the status
screen shows a distinct icon in the auto-mode slot instead of the normal
cartridge glyph. The reader should see at a glance that this cartridge does not
play a fixed playlist.

Two candidate glyphs, one per case:

- `blank`: a disc with a play mark, reading as "resume what is queued."
- `random`: a die, or crossed arrows, reading as "leave the choice to chance."

Whichever is chosen must fit the existing 20×20 box and follow the approach
already in use on that row: either an MDI glyph from the compiled font, as the
hand uses, or a shape drawn with display primitives, as the cartridge uses.

### Touches

- The firmware playlist guard in `firmware/jukeslot-core.yaml`, which must
  accept the two literals and keep them out of `slot_normalize`.
- The Home Assistant playback path in `homeassistant/packages/jukeslot_887360.yaml`,
  which currently requires a valid Spotify type and URI before playing.
- The Cartridges table in `homeassistant/templates/jukeslot_dashboard.yaml.tmpl`,
  which should display the two values as commands rather than as playlist IDs.
- The status screen in `firmware/jukeslot-oled.yaml`, for the two special
  icons.

---

## 2. Local control of Spotify Connect devices

Connect playback is mediated through Spotify's cloud. There is no local API to
drive a Connect endpoint directly. A local path exists only when the endpoint
also exposes its own LAN API with a Home Assistant integration, such as Sonos or
Squeezebox, or when a librespot receiver is run against it.

Not pursued because the current soundbar exposes only SmartThings, which gives
no local playback control.

---

## 3. I2C at 400 kHz for the OLED

Running the display bus at 400 kHz would cut a full frame from roughly 92 ms to
roughly 23 ms and reduce the time the main loop spends blocked on the display.

Blocked by the optional PCF8574 expander, which is specified for 100 kHz. The
faster bus cannot be enabled while that board is assumed present.

---

## 4. Per-slot UI as a reusable card

`decluttering-card` could template a slot once and reuse it, in place of the
repeated YAML for each of the 32 slots.

Not built because core Home Assistant already covers the same ground with
entities rows, and a custom card would add a dependency for no new capability.

---

## 5. Retire Auto Play/Stop once `blank` and `random` exist

Today Auto Play/Stop decides whether a cartridge placement starts playback or
only records the mapping. Once a slot can say `blank`, that intent lives in the
cartridge itself. The global switch then becomes redundant, and two sources of
truth would disagree.

The order matters. Implement `blank` and `random` first, migrate every
cartridge to an explicit playlist value, then remove the Auto Play/Stop switch
from the package, the dashboard, and the firmware, and delete the two
automation branches that read it.

Migration risk: any slot relying on the implicit "off" behaviour must be set to
`blank` explicitly before the switch is removed. Removing the switch first would
silently turn those slots into play-on-insert.

---

## 6. Animate the cartridge icon on insert and remove

The status screen's leftmost icon currently shows a static cartridge when Auto
Play/Stop is on and a hand otherwise. Instead, animate it. When a tag appears,
the cartridge slides into the reader over roughly 300 ms. On removal it slides
out. The hand state is used only while no cartridge is present and the
animation is idle.

Constrain the motion to the existing 20×20 box, keep it non-blocking on
`millis()`, and keep the status screen's other elements stationary.

Touches `firmware/jukeslot-oled.yaml` only, plus the icon table in
`docs/oled-screens_.md`.

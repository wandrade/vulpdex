# Deferred features

A backlog of features that were discussed and deliberately left out of the
current build. Each entry records what the feature does, why it is not built,
and what it would touch. Nothing here is scheduled.

---

## 1. Local control of Spotify Connect devices

Connect playback is mediated through Spotify's cloud. There is no local API to
drive a Connect endpoint directly. A local path exists only when the endpoint
also exposes its own LAN API with a Home Assistant integration, such as Sonos or
Squeezebox, or when a librespot receiver is run against it.

Not pursued because the current soundbar exposes only SmartThings, which gives
no local playback control.

---

## 2. I2C at 400 kHz for the OLED

Running the display bus at 400 kHz would cut a full frame from roughly 92 ms to
roughly 23 ms and reduce the time the main loop spends blocked on the display.

Blocked by the optional PCF8574 expander, which is specified for 100 kHz. The
faster bus cannot be enabled while that board is assumed present.

---

## 3. Per-slot UI as a reusable card

`decluttering-card` could template a slot once and reuse it, in place of the
repeated YAML for each of the 32 slots.

Not built because core Home Assistant already covers the same ground with
entities rows, and a custom card would add a dependency for no new capability.

---

## 4. Retire Auto Play/Stop

Auto Play/Stop decides whether a cartridge placement starts playback or only
records the mapping. The `resume` and `random` commands exist, so a cartridge
can carry that intent itself. The global switch is redundant, and two sources of
truth can disagree.

Migration: set every slot that relies on the implicit "off" behaviour to
`resume` explicitly, then remove the Auto Play/Stop switch from the package, the
dashboard, and the firmware, and delete the two automation branches that read it.

Migration risk: removing the switch before the explicit values are in place
would silently turn those slots into play-on-insert.

---

## 5. Animate the cartridge icon on insert and remove

The status screen's leftmost icon currently shows a static cartridge when Auto
Play/Stop is on and a hand otherwise. Instead, animate it. When a tag appears,
the cartridge slides into the reader over roughly 300 ms. On removal it slides
out. The hand state is used only while no cartridge is present and the
animation is idle.

Constrain the motion to the existing 20×20 box, keep it non-blocking on
`millis()`, and keep the status screen's other elements stationary.

Touches `firmware/jukeslot-oled.yaml` only, plus the icon table in
`docs/oled-screens_.md`.

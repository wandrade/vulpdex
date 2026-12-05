#include "buttons.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "config_store.h"
#include "display.h"
#include "led.h"
#include "log.h"
#include "notification.h"
#include "registries.h"

#ifndef VULPDEX_LIKE_BUTTON_PIN
// GPIO9 is the BOOT strapping pin. Holding Like while powering on enters the
// ROM download mode. Move it with -DVULPDEX_LIKE_BUTTON_PIN=<gpio> if the
// owner wires the sixth button elsewhere.
#define VULPDEX_LIKE_BUTTON_PIN 9
#endif

namespace {

// Plan 1.5 and 5.4 plus Like. Order matches ButtonId.
const uint8_t kPins[] = {0, 1, 2, 3, 8, VULPDEX_LIKE_BUTTON_PIN};
const char* const kNames[] = {"play", "backward", "forward", "random",
                              "repeat", "like"};

// LED configure holds the brightness screen for the whole Repeat press. The
// deadline is dropped to zero on release.
constexpr uint32_t kBrightnessHoldMs = 3600000UL;

// A synthetic hold with no explicit release is capped so a dropped test can
// never leave a button stuck down. The WebServer can stall for several seconds
// under rapid debug polling, so the cap is generous enough for a test to finish
// before it fires.
constexpr uint32_t kInjectSafetyMs = 30000UL;

String twoDigit(int value) {
  char buffer[8];
  snprintf(buffer, sizeof(buffer), "%02d", value);
  return String(buffer);
}

const char* playModeName(uint8_t mode) {
  switch (mode) {
    case 1:
      return "Random";
    case 2:
      return "Enhanced";
    case 0:
    default:
      return "Normal";
  }
}

const char* repeatName(uint8_t repeat) {
  switch (repeat) {
    case 1:
      return "all";
    case 2:
      return "one";
    case 0:
    default:
      return "off";
  }
}

}  // namespace

const char* buttonName(ButtonId button) {
  const int index = static_cast<int>(button);
  if (index < 0 || index >= static_cast<int>(ButtonId::Count)) {
    return "unknown";
  }
  return kNames[index];
}

bool buttonFromName(const String& name, ButtonId& out) {
  String value = name;
  value.trim();
  value.toLowerCase();
  if (value == "play" || value == "play_stop" || value == "playstop" ||
      value == "stop") {
    out = ButtonId::Play;
    return true;
  }
  if (value == "backward" || value == "back" || value == "prev" ||
      value == "previous") {
    out = ButtonId::Backward;
    return true;
  }
  if (value == "forward" || value == "fwd" || value == "next") {
    out = ButtonId::Forward;
    return true;
  }
  if (value == "random" || value == "rnd") {
    out = ButtonId::Random;
    return true;
  }
  if (value == "repeat" || value == "rep") {
    out = ButtonId::Repeat;
    return true;
  }
  if (value == "like" || value == "heart") {
    out = ButtonId::Like;
    return true;
  }
  return false;
}

// ---------------------------------------------------------------------------
// LoggingPlaybackSink
// ---------------------------------------------------------------------------

bool LoggingPlaybackSink::playPause(bool playing) {
  if (log_ != nullptr) {
    log_->info("PLAY",
               "optimistic %s accepted (playback sink is a no-op until Phase 8)",
               playing ? "play" : "pause");
  }
  return true;
}

bool LoggingPlaybackSink::refuse(const char* operation) {
  if (log_ != nullptr) {
    log_->warn("PLAY", "%s refused: no target player until Phase 7", operation);
  }
  if (notifications_ != nullptr) {
    notifications_->emit("play.no_target", operation);
  }
  return false;
}

bool LoggingPlaybackSink::next() { return refuse("next track"); }

bool LoggingPlaybackSink::previous() { return refuse("previous track"); }

bool LoggingPlaybackSink::volumeStep(float delta) {
  (void)delta;
  return refuse("volume change");
}

// ---------------------------------------------------------------------------
// ButtonService
// ---------------------------------------------------------------------------

void ButtonService::begin(LogService& log, ConfigStore& config,
                          DisplayService& display, Registries& registries,
                          NotificationService& notifications,
                          PlaybackCommandSink& sink) {
  log_ = &log;
  config_ = &config;
  display_ = &display;
  registries_ = &registries;
  notifications_ = &notifications;
  sink_ = &sink;

  const uint32_t now = millis();
  for (int i = 0; i < kButtonCount; ++i) {
    Input& in = inputs_[i];
    in = Input();
    in.pin = kPins[i];
    pinMode(in.pin, INPUT_PULLUP);
    // A button already held at boot (the Random factory-reset hold is the only
    // one expected) must not synthesize a press. Mark it as a completed hold
    // so its release is consumed silently.
    const bool held = digitalRead(in.pin) == LOW;
    in.raw_pressed = held;
    in.stable_pressed = held;
    in.hold_fired = held;
    in.raw_change_ms = now;
    in.press_start_ms = now;
  }
  begun_ = true;

  log.info("BTN",
           "six buttons ready: Play GPIO0, Backward GPIO1, Forward GPIO2, "
           "Random GPIO3, Repeat GPIO8, Like GPIO%u; debounce %lu ms, hold "
           "%lu ms, tap on release before %lu ms, no double-tap window",
           static_cast<unsigned>(VULPDEX_LIKE_BUTTON_PIN),
           static_cast<unsigned long>(kDebounceMs),
           static_cast<unsigned long>(kHoldMs),
           static_cast<unsigned long>(kHoldMs));
  log.warn("BTN",
           "Like is on GPIO%u, the BOOT strapping pin: holding it while "
           "powering on enters download mode",
           static_cast<unsigned>(VULPDEX_LIKE_BUTTON_PIN));
}

uint32_t ButtonService::pinLevel(ButtonId button) const {
  return static_cast<uint32_t>(digitalRead(kPins[static_cast<int>(button)]));
}

bool ButtonService::menuOpen() const {
  return display_ != nullptr && display_->menuOpen();
}

void ButtonService::recordEvent(Input& in, const char* event, uint32_t now) {
  in.last_event = event;
  in.last_event_ms = now;
}

void ButtonService::loop() {
  if (!begun_) {
    return;
  }
  const uint32_t now = millis();

  processEdges(now);

  for (int i = 0; i < kButtonCount; ++i) {
    const ButtonId id = static_cast<ButtonId>(i);
    Input& in = inputs_[i];
    const bool raw = (digitalRead(in.pin) == LOW) || debug_low_[i];
    if (raw != in.raw_pressed) {
      in.raw_pressed = raw;
      in.raw_change_ms = now;
      if (log_ != nullptr) {
        log_->debug("BTN", "%s raw -> %s", buttonName(id),
                    raw ? "down" : "up");
      }
    }
    if (in.raw_pressed != in.stable_pressed &&
        now - in.raw_change_ms >= kDebounceMs) {
      in.stable_pressed = in.raw_pressed;
      if (log_ != nullptr) {
        log_->debug("BTN", "%s debounced %s", buttonName(id),
                    in.stable_pressed ? "down" : "up");
      }
      if (in.stable_pressed) {
        onPress(id, now);
      } else {
        onRelease(id, now);
      }
    }
  }

  // Holds fire while the button is still down, at the 600 ms threshold.
  for (int i = 0; i < kButtonCount; ++i) {
    Input& in = inputs_[i];
    if (in.stable_pressed && !in.hold_fired &&
        now - in.press_start_ms >= kHoldMs) {
      onHold(static_cast<ButtonId>(i), now);
    }
  }

  tickVolumeRamp(now);
  tickBrightnessRamp(now);

  if (optimistic_valid_until_ != 0 &&
      static_cast<int32_t>(now - optimistic_valid_until_) >= 0) {
    optimistic_valid_until_ = 0;
    optimistic_playing_ = false;
    // No real playback state exists until Phase 7, so expiry falls back to
    // stopped. Phase 7 replaces this fallback with the polled state.
    if (display_ != nullptr) {
      display_->setPlaybackState("stopped");
    }
    if (led_ != nullptr) {
      led_->clearOptimistic();
    }
    if (log_ != nullptr) {
      log_->debug("BTN", "optimistic playback display expired after 5 s");
    }
  }
}

void ButtonService::onPress(ButtonId button, uint32_t now) {
  const int index = static_cast<int>(button);
  Input& in = inputs_[index];
  in.presses++;
  in.press_start_ms = now;
  in.hold_fired = false;
  recordEvent(in, "press", now);

  if (display_ != nullptr) {
    display_->dismissWarning();
  }

  // Latch whether this Forward/Backward press began while Repeat owned the
  // side buttons. The latch is consumed at tap time, so releasing Repeat first
  // still cannot skip a track or change the volume.
  if (button == ButtonId::Forward || button == ButtonId::Backward) {
    // Assigned on every press, exactly like the reference, so a stale latch
    // from a hold cannot suppress a later, unrelated tap.
    in.led_tap_block = led_configure_ || repeat_press_active_;
  }

  if (button == ButtonId::Repeat) {
    repeat_press_active_ = true;
    volume_ramp_active_ = false;
    led_ramp_active_ = false;
    if (display_ != nullptr) {
      display_->setVolumeRampActive(false);
    }
  }

  // Forward/Backward scroll whichever menu is open on the press edge. Their
  // holds are suppressed below, so a held press scrolls once.
  if ((button == ButtonId::Forward || button == ButtonId::Backward) &&
      menuOpen()) {
    const int direction = button == ButtonId::Forward ? 1 : -1;
    display_->scrollMenu(direction);
    if (log_ != nullptr) {
      log_->info("BTN", "%s scrolls %s menu", buttonName(button),
                 display_->menuIsDevice() ? "device" : "user");
    }
  }

  if (log_ != nullptr) {
    log_->debug("BTN", "%s press #%lu (menu %s)", buttonName(button),
                static_cast<unsigned long>(in.presses),
                menuOpen() ? "open" : "closed");
  }
}

void ButtonService::onHold(ButtonId button, uint32_t now) {
  Input& in = inputs_[static_cast<int>(button)];
  in.hold_fired = true;
  in.holds++;
  recordEvent(in, "hold", now);

  if (log_ != nullptr) {
    log_->debug("BTN", "%s hold fired at %lu ms", buttonName(button),
                static_cast<unsigned long>(now - in.press_start_ms));
  }

  switch (button) {
    case ButtonId::Play:
      // Play is dedicated to play/pause. A hold has no action.
      break;

    case ButtonId::Like:
      if (menuOpen()) {
        in.suppressed++;
        if (log_ != nullptr) {
          log_->info("BTN", "Like hold suppressed: a menu is open");
        }
        break;
      }
      if (display_ == nullptr || !display_->openMenu(false)) {
        // No users: do nothing. hold_fired stays true so the release will not
        // toggle the like.
        if (log_ != nullptr) {
          log_->info("BTN",
                     "Like hold: no users registered, menu not opened and "
                     "like suppressed");
        }
      } else {
        like_menu_opened_ = true;
        if (log_ != nullptr) {
          log_->info("BTN", "Like hold opens the user menu");
        }
      }
      break;

    case ButtonId::Backward:
    case ButtonId::Forward: {
      const int direction = button == ButtonId::Forward ? 1 : -1;
      if (led_configure_) {
        startBrightnessRamp(direction, now);
      } else {
        startVolumeRamp(direction, now);
      }
      break;
    }

    case ButtonId::Random:
      if (menuOpen() || led_configure_) {
        in.suppressed++;
        if (log_ != nullptr) {
          log_->info("BTN", "Random hold suppressed: %s",
                     menuOpen() ? "a menu is open" : "LED configure active");
        }
        break;
      }
      if (display_ == nullptr || !display_->openMenu(true)) {
        if (log_ != nullptr) {
          log_->info("BTN",
                     "Random hold: device registry is empty, menu refused");
        }
      } else if (log_ != nullptr) {
        log_->info("BTN", "Random hold opens the device menu");
      }
      break;

    case ButtonId::Repeat:
      if (menuOpen()) {
        in.suppressed++;
        if (log_ != nullptr) {
          log_->info("BTN", "Repeat hold suppressed: a menu is open");
        }
        break;
      }
      led_configure_ = true;
      led_ramp_active_ = false;
      volume_ramp_active_ = false;
      if (display_ != nullptr) {
        display_->setVolumeRampActive(false);
        display_->showBrightness(kBrightnessHoldMs);
      }
      if (log_ != nullptr) {
        log_->info("BTN",
                   "Repeat hold enters LED configure (brightness %u)",
                   static_cast<unsigned>(config_->config().led_brightness));
      }
      break;

    case ButtonId::Count:
      break;
  }
}

void ButtonService::onRelease(ButtonId button, uint32_t now) {
  Input& in = inputs_[static_cast<int>(button)];
  recordEvent(in, "release", now);
  if (log_ != nullptr) {
    log_->debug("BTN", "%s release after %lu ms", buttonName(button),
                static_cast<unsigned long>(now - in.press_start_ms));
  }

  switch (button) {
    case ButtonId::Play:
      if (menuOpen()) {
        // Play is play/pause only. A tap while a menu is open neither commits
        // the menu nor starts playback.
        in.suppressed++;
        recordEvent(in, "tap_suppressed_menu", now);
        if (log_ != nullptr) {
          log_->info("BTN", "Play tap suppressed: a menu is open");
        }
        return;
      }
      if (in.hold_fired) {
        // Play hold has no action.
        return;
      }
      tapPlay(now);
      return;

    case ButtonId::Like:
      if (like_menu_opened_) {
        const bool committed =
            display_ != nullptr && display_->commitMenu();
        like_menu_opened_ = false;
        recordEvent(in, committed ? "menu_commit" : "menu_close_no_commit",
                    now);
        if (log_ != nullptr) {
          log_->info("BTN", "Like release commits user menu: %s",
                     committed ? "selection changed" : "no change");
        }
        return;
      }
      if (in.hold_fired) {
        // A suppressed hold (menu already open, or no users) must not like.
        return;
      }
      fireTap(ButtonId::Like, now);
      return;

    case ButtonId::Backward:
    case ButtonId::Forward:
      volume_ramp_active_ = false;
      led_ramp_active_ = false;
      if (display_ != nullptr) {
        display_->setVolumeRampActive(false);
      }
      if (in.hold_fired) {
        return;
      }
      fireTap(button, now);
      return;

    case ButtonId::Random:
      // The device menu is opened by the Random hold and committed on its
      // release, matching the reference's device_menu_commit. A user menu is
      // left alone: Random's tap action still runs while it is open.
      if (menuOpen() && display_->menuIsDevice()) {
        const bool committed = display_->commitMenu();
        recordEvent(in, committed ? "menu_commit" : "menu_close_no_commit", now);
        if (log_ != nullptr) {
          log_->info("BTN", "Random release commits device menu: %s",
                     committed ? "selection changed" : "no change");
        }
        return;
      }
      if (in.hold_fired) {
        return;
      }
      fireTap(ButtonId::Random, now);
      return;

    case ButtonId::Repeat:
      repeat_press_active_ = false;
      if (led_configure_) {
        exitLedConfigure();
      }
      if (in.hold_fired) {
        return;
      }
      fireTap(ButtonId::Repeat, now);
      return;

    case ButtonId::Count:
      return;
  }
}

void ButtonService::tapPlay(uint32_t now) {
  Input& in = inputs_[static_cast<int>(ButtonId::Play)];
  in.taps++;
  recordEvent(in, "tap", now);

  bool optimistic = false;
  bool accepted = false;
  String detail;
  if (play_stop_ != nullptr) {
    // Phase 8 precedence: pause a player playing to the selected source, else
    // start the present cartridge, else resume the last player and playlist.
    // No tag sensor means the tap is ignored without touching the display.
    bool playing = false;
    accepted = play_stop_->playStop(detail, playing);
    if (!accepted) {
      in.refused++;
      if (log_ != nullptr) {
        log_->info("BTN", "Play tap ignored%s%s",
                   detail.length() > 0 ? ": " : "",
                   detail.length() > 0 ? detail.c_str() : "");
      }
      return;
    }
    optimistic = playing;
  } else {
    const bool fresh =
        optimistic_valid_until_ != 0 &&
        static_cast<int32_t>(now - optimistic_valid_until_) < 0;
    const bool current = fresh ? optimistic_playing_ : false;
    optimistic = !current;
    accepted = sink_ != nullptr && sink_->playPause(optimistic);
  }

  optimistic_playing_ = optimistic;
  optimistic_valid_until_ = now + kOptimisticMs;
  if (display_ != nullptr) {
    display_->setPlaybackState(optimistic_playing_ ? "playing" : "paused");
  }
  if (led_ != nullptr) {
    // Phase 6: the tap's optimistic result selects the LED family. A pause
    // shows idle white, a play shows the current play-mode family.
    led_->onOptimisticPlay(optimistic_playing_,
                           config_->config().play_mode);
  }
  if (!accepted) {
    in.refused++;
  }
  if (log_ != nullptr) {
    log_->info("BTN", "Play tap -> optimistic %s%s%s",
               optimistic_playing_ ? "play" : "pause",
               sink_ != nullptr && sink_->hasTarget() ? "" : " (no target)",
               detail.length() > 0 ? detail.c_str() : "");
  }
}

void ButtonService::noteRealPlayback(bool playing) {
  if (optimistic_valid_until_ == 0) {
    return;
  }
  optimistic_valid_until_ = 0;
  optimistic_playing_ = playing;
  if (led_ != nullptr) {
    led_->clearOptimistic();
  }
  if (log_ != nullptr) {
    log_->info("BTN", "real playback state changed to %s; optimistic display "
                      "expired",
               playing ? "playing" : "paused");
  }
}

void ButtonService::fireTap(ButtonId button, uint32_t now) {
  Input& in = inputs_[static_cast<int>(button)];
  switch (button) {
    case ButtonId::Forward:
    case ButtonId::Backward: {
      if (menuOpen()) {
        in.suppressed++;
        recordEvent(in, "tap_suppressed_menu", now);
        if (log_ != nullptr) {
          log_->info("BTN", "%s tap suppressed: menu open", buttonName(button));
        }
        return;
      }
      if (in.led_tap_block || led_configure_ || repeat_press_active_) {
        in.led_tap_block = false;
        in.suppressed++;
        recordEvent(in, "tap_suppressed_led", now);
        if (log_ != nullptr) {
          log_->info("BTN",
                     "%s tap suppressed: press began in LED configure",
                     buttonName(button));
        }
        return;
      }
      in.taps++;
      recordEvent(in, "tap", now);
      const bool ok = sink_ != nullptr &&
                      (button == ButtonId::Forward ? sink_->next()
                                                   : sink_->previous());
      if (!ok) {
        in.refused++;
      }
      if (log_ != nullptr) {
        log_->info("BTN", "%s tap -> %s%s", buttonName(button),
                   button == ButtonId::Forward ? "next" : "previous",
                   ok ? "" : " refused");
      }
      return;
    }

    case ButtonId::Random: {
      in.taps++;
      recordEvent(in, "tap", now);
      const uint8_t mode = config_->config().play_mode;
      // Random Enhanced (2) is unreachable from the buttons: anything other
      // than Random lands on Random, and Random returns to Normal.
      const uint8_t next = mode == 1 ? 0 : 1;
      config_->setPlayMode(next);
      if (log_ != nullptr) {
        log_->info("BTN", "Random tap: play mode %s -> %s",
                   playModeName(mode), playModeName(next));
      }
      return;
    }

    case ButtonId::Repeat: {
      in.taps++;
      recordEvent(in, "tap", now);
      const uint8_t repeat = config_->config().repeat;
      const uint8_t next = static_cast<uint8_t>((repeat + 1) % 3);
      config_->setRepeat(next);
      if (log_ != nullptr) {
        log_->info("BTN", "Repeat tap: repeat %s -> %s", repeatName(repeat),
                   repeatName(next));
      }
      return;
    }

    case ButtonId::Like: {
      if (menuOpen()) {
        in.suppressed++;
        recordEvent(in, "tap_suppressed_menu", now);
        if (log_ != nullptr) {
          log_->info("BTN", "Like tap suppressed: a menu is open");
        }
        return;
      }
      in.taps++;
      recordEvent(in, "tap", now);
      const bool ok = sink_ != nullptr && sink_->toggleLike();
      if (!ok) {
        in.refused++;
      }
      if (log_ != nullptr) {
        log_->info("BTN", "Like tap -> like toggle%s", ok ? "" : " refused");
      }
      return;
    }

    case ButtonId::Play:
    case ButtonId::Count:
      return;
  }
}

void ButtonService::startVolumeRamp(int direction, uint32_t now) {
  Input& in = inputs_[static_cast<int>(direction > 0 ? ButtonId::Forward
                                                     : ButtonId::Backward)];
  if (menuOpen() || led_configure_ || repeat_press_active_) {
    in.suppressed++;
    if (log_ != nullptr) {
      log_->info("BTN", "volume ramp suppressed (%s)",
                 menuOpen() ? "menu open"
                            : (led_configure_ ? "LED configure"
                                              : "Repeat held"));
    }
    return;
  }
  if (sink_ == nullptr || !sink_->hasTarget()) {
    in.refused++;
    const char* operation = direction > 0 ? "volume up" : "volume down";
    if (log_ != nullptr) {
      log_->warn("BTN", "%s ramp refused: no target player until Phase 7",
                 operation);
    }
    if (notifications_ != nullptr) {
      notifications_->emit("play.no_target", operation);
    }
    return;
  }
  volume_ramp_active_ = true;
  volume_ramp_direction_ = direction;
  volume_next_ms_ = now + kRampMs;
  if (display_ != nullptr) {
    display_->setVolumeRampActive(true);
  }
  if (log_ != nullptr) {
    log_->info("BTN", "volume ramp %s starts at %.2f (0.02 per 200 ms)",
               direction > 0 ? "up" : "down",
               static_cast<double>(config_->config().stored_volume));
  }
}

void ButtonService::startBrightnessRamp(int direction, uint32_t now) {
  Input& in = inputs_[static_cast<int>(direction > 0 ? ButtonId::Forward
                                                     : ButtonId::Backward)];
  if (!led_configure_ || menuOpen()) {
    in.suppressed++;
    if (log_ != nullptr) {
      log_->info("BTN", "brightness ramp suppressed");
    }
    return;
  }
  led_ramp_active_ = true;
  led_ramp_direction_ = direction;
  brightness_next_ms_ = now + kRampMs;
  volume_ramp_active_ = false;
  if (display_ != nullptr) {
    display_->setVolumeRampActive(false);
    display_->showBrightness(kBrightnessHoldMs);
  }
  if (log_ != nullptr) {
    log_->info("BTN",
               "brightness ramp %s starts at %u (2 points per 200 ms)",
               direction > 0 ? "up" : "down",
               static_cast<unsigned>(config_->config().led_brightness));
  }
}

void ButtonService::exitLedConfigure() {
  led_configure_ = false;
  led_ramp_active_ = false;
  volume_ramp_active_ = false;
  if (display_ != nullptr) {
    display_->setVolumeRampActive(false);
    display_->showBrightness(0);
  }
  if (log_ != nullptr) {
    log_->info("BTN", "Repeat release leaves LED configure, status restored");
  }
}

void ButtonService::tickVolumeRamp(uint32_t now) {
  if (!volume_ramp_active_) {
    return;
  }
  if (sink_ == nullptr || !sink_->hasTarget()) {
    volume_ramp_active_ = false;
    if (display_ != nullptr) {
      display_->setVolumeRampActive(false);
    }
    if (log_ != nullptr) {
      log_->warn("BTN", "volume ramp stopped: target player disappeared");
    }
    return;
  }
  if (static_cast<int32_t>(now - volume_next_ms_) < 0) {
    return;
  }
  // Anchor the cadence at 200 ms. A blocked loop drops missed ticks instead of
  // bursting to catch up.
  volume_next_ms_ += kRampMs;
  if (static_cast<int32_t>(now - volume_next_ms_) >=
      static_cast<int32_t>(kRampMs)) {
    volume_next_ms_ = now + kRampMs;
  }
  volume_ramp_steps_++;
  last_volume_step_ms_ = now;

  float level = config_->config().stored_volume +
                static_cast<float>(volume_ramp_direction_) * kVolumeStep;
  if (level < 0.0f) {
    level = 0.0f;
  }
  if (level > 1.0f) {
    level = 1.0f;
  }
  config_->setStoredVolume(level);
  const bool ok = sink_->volumeStep(static_cast<float>(volume_ramp_direction_) *
                                    kVolumeStep);
  if (log_ != nullptr) {
    log_->info("BTN", "volume step %.2f (%s)", static_cast<double>(level),
               ok ? "sent" : "refused");
  }
}

void ButtonService::tickBrightnessRamp(uint32_t now) {
  if (!led_ramp_active_ || !led_configure_) {
    return;
  }
  if (static_cast<int32_t>(now - brightness_next_ms_) < 0) {
    return;
  }
  // Anchor the cadence at 200 ms. A blocked loop drops missed ticks instead of
  // bursting to catch up.
  brightness_next_ms_ += kRampMs;
  if (static_cast<int32_t>(now - brightness_next_ms_) >=
      static_cast<int32_t>(kRampMs)) {
    brightness_next_ms_ = now + kRampMs;
  }
  led_ramp_steps_++;
  last_led_step_ms_ = now;

  const uint8_t current = config_->config().led_brightness;
  int next = static_cast<int>(current) +
             led_ramp_direction_ * static_cast<int>(kBrightnessStep);
  if (next < 0) {
    next = 0;
  }
  if (next > 100) {
    next = 100;
  }
  if (next != current) {
    config_->setLedBrightness(static_cast<uint8_t>(next));
    if (log_ != nullptr) {
      log_->info("BTN", "brightness step %u -> %d", static_cast<unsigned>(current),
                 next);
    }
  }
  if (display_ != nullptr) {
    // Hold the brightness screen for as long as Repeat stays down.
    display_->showBrightness(kBrightnessHoldMs);
  }
}

// ---------------------------------------------------------------------------
// Debug injection
// ---------------------------------------------------------------------------

void ButtonService::scheduleEdge(ButtonId button, bool pressed, uint32_t at_ms) {
  for (int i = 0; i < kMaxEdges; ++i) {
    if (!edges_[i].active) {
      edges_[i].active = true;
      edges_[i].button = button;
      edges_[i].pressed = pressed;
      edges_[i].at_ms = at_ms;
      return;
    }
  }
  // The schedule is at most four edges per injection; this only runs if a test
  // floods the hook. Reuse the first slot for a release.
  edges_[0].active = true;
  edges_[0].button = button;
  edges_[0].pressed = false;
  edges_[0].at_ms = at_ms;
}

void ButtonService::clearEdges(ButtonId button) {
  for (int i = 0; i < kMaxEdges; ++i) {
    if (edges_[i].active && edges_[i].button == button) {
      edges_[i].active = false;
    }
  }
}

void ButtonService::processEdges(uint32_t now) {
  // Apply due edges in timestamp order. Only a handful are ever pending.
  for (int guard = 0; guard < kMaxEdges; ++guard) {
    int best = -1;
    for (int i = 0; i < kMaxEdges; ++i) {
      if (!edges_[i].active ||
          static_cast<int32_t>(now - edges_[i].at_ms) < 0) {
        continue;
      }
      if (best < 0 || static_cast<int32_t>(edges_[i].at_ms -
                                           edges_[best].at_ms) < 0) {
        best = i;
      }
    }
    if (best < 0) {
      return;
    }
    const Edge& edge = edges_[best];
    debug_low_[static_cast<int>(edge.button)] = edge.pressed;
    edges_[best].active = false;
  }
}

bool ButtonService::inject(const String& button, const String& event,
                           long press_ms, bool has_press_ms, int repeat,
                           long gap_ms, String& message) {
  if (!begun_) {
    message = "button service not started";
    return false;
  }
  ButtonId id;
  if (!buttonFromName(button, id)) {
    message =
        "unknown button (play, backward, forward, random, repeat, like)";
    return false;
  }
  String action = event;
  action.trim();
  action.toLowerCase();

  if (repeat < 1) {
    repeat = 1;
  }
  if (repeat > 8) {
    repeat = 8;
  }
  if (gap_ms < 0) {
    gap_ms = 0;
  }
  if (gap_ms > 5000) {
    gap_ms = 5000;
  }

  const uint32_t now = millis();
  clearEdges(id);
  if (action == "tap" || action == "press") {
    uint32_t ms = 120;
    if (action == "press") {
      ms = has_press_ms && press_ms > 0 ? static_cast<uint32_t>(press_ms)
                                        : 200;
    }
    for (int i = 0; i < repeat; ++i) {
      const uint32_t base = now + static_cast<uint32_t>(i) *
                                      static_cast<uint32_t>(gap_ms);
      scheduleEdge(id, true, base);
      scheduleEdge(id, false, base + ms);
    }
    // One cap covers the whole sequence and keeps a dropped test from leaving
    // the synthetic button down.
    scheduleEdge(id, false, now + kInjectSafetyMs);
    message = String(action == "tap" ? "tap" : "press") + " x" + String(repeat) +
              (repeat > 1 ? String(" gap ") + String(gap_ms) + " ms" : String()) +
              (action == "press" ? String(" press ") + String(ms) + " ms"
                                 : String(" 120 ms press"));
  } else if (action == "hold" || action == "down") {
    scheduleEdge(id, true, now);
    if (has_press_ms && press_ms > 0) {
      scheduleEdge(id, false, now + static_cast<uint32_t>(press_ms));
      message = String("hold scheduled for ") + String(press_ms) +
                " ms (release at the end)";
    } else {
      scheduleEdge(id, false, now + kInjectSafetyMs);
      message = "hold scheduled until a release event (30 s safety cap)";
    }
  } else if (action == "release" || action == "up") {
    scheduleEdge(id, false, now);
    message = "release scheduled";
  } else {
    message = "unknown event (tap, press, hold, down, release, up)";
    return false;
  }

  injected_edges_++;
  if (log_ != nullptr) {
    log_->info("BTN", "debug inject %s %s; %s", buttonName(id), action.c_str(),
               message.c_str());
  }
  return true;
}

void ButtonService::appendButtonJson(String& body, bool full) {
  body += "\"now_ms\":";
  body += static_cast<unsigned long>(millis());
  body += ",\"debounce_ms\":";
  body += static_cast<unsigned long>(kDebounceMs);
  body += ",\"hold_ms\":";
  body += static_cast<unsigned long>(kHoldMs);
  body += ",\"ramp_ms\":";
  body += static_cast<unsigned long>(kRampMs);
  body += ",\"menu_open\":";
  body += (menuOpen() ? "true" : "false");
  body += ",\"menu_device\":";
  body += (display_ != nullptr && display_->menuIsDevice() ? "true" : "false");
  body += ",\"led_configure\":";
  body += (led_configure_ ? "true" : "false");
  body += ",\"repeat_press_active\":";
  body += (repeat_press_active_ ? "true" : "false");
  body += ",\"optimistic_playing\":";
  body += (optimistic_playing_ ? "true" : "false");
  body += ",\"led_brightness\":";
  body += static_cast<unsigned>(config_->config().led_brightness);
  body += ",\"stored_volume\":";
  body += String(config_->config().stored_volume, 2);
  body += ",\"volume_ramp\":{\"active\":";
  body += (volume_ramp_active_ ? "true" : "false");
  body += ",\"direction\":";
  body += volume_ramp_direction_;
  body += ",\"steps\":";
  body += static_cast<unsigned long>(volume_ramp_steps_);
  body += ",\"last_step_ms\":";
  body += static_cast<unsigned long>(last_volume_step_ms_);
  body += "}";
  body += ",\"led_ramp\":{\"active\":";
  body += (led_ramp_active_ ? "true" : "false");
  body += ",\"direction\":";
  body += led_ramp_direction_;
  body += ",\"steps\":";
  body += static_cast<unsigned long>(led_ramp_steps_);
  body += ",\"last_step_ms\":";
  body += static_cast<unsigned long>(last_led_step_ms_);
  body += "}";
  body += ",\"target\":{\"present\":";
  body += (sink_ != nullptr && sink_->hasTarget() ? "true" : "false");
  body += ",\"name\":\"";
  if (sink_ != nullptr) {
    body += sink_->targetName();
  }
  body += "\"}";
  body += ",\"injected_edges\":";
  body += static_cast<unsigned long>(injected_edges_);
  body += ",\"buttons\":{";

  for (int i = 0; i < kButtonCount; ++i) {
    const ButtonId id = static_cast<ButtonId>(i);
    const Input& in = inputs_[i];
    if (i != 0) {
      body += ',';
    }
    body += '"';
    body += buttonName(id);
    body += "\":{\"pin\":";
    body += static_cast<unsigned>(in.pin);
    body += ",\"raw\":";
    body += static_cast<unsigned long>(pinLevel(id));
    body += ",\"active\":";
    body += (in.raw_pressed ? "true" : "false");
    body += ",\"stable\":";
    body += (in.stable_pressed ? "true" : "false");
    body += ",\"hold_fired\":";
    body += (in.hold_fired ? "true" : "false");
    body += ",\"presses\":";
    body += static_cast<unsigned long>(in.presses);
    body += ",\"taps\":";
    body += static_cast<unsigned long>(in.taps);
    body += ",\"holds\":";
    body += static_cast<unsigned long>(in.holds);
    body += ",\"suppressed\":";
    body += static_cast<unsigned long>(in.suppressed);
    body += ",\"refused\":";
    body += static_cast<unsigned long>(in.refused);
    body += ",\"last_event\":\"";
    body += in.last_event;
    body += "\",\"last_event_ms\":";
    body += static_cast<unsigned long>(in.last_event_ms);
    body += '}';
  }
  body += '}';

  if (full) {
    body += ",\"scheduled\":[";
    bool first = true;
    const uint32_t now = millis();
    for (int i = 0; i < kMaxEdges; ++i) {
      if (!edges_[i].active) {
        continue;
      }
      if (!first) {
        body += ',';
      }
      first = false;
      body += "{\"button\":\"";
      body += buttonName(edges_[i].button);
      body += "\",\"level\":";
      body += edges_[i].pressed ? "0" : "1";
      body += ",\"in_ms\":";
      body += static_cast<long>(static_cast<int32_t>(edges_[i].at_ms - now));
      body += '}';
    }
    body += ']';
  }
}

String ButtonService::debugJson() {
  String body;
  body.reserve(2200);
  body += "{\"ok\":true,";
  appendButtonJson(body, true);
  body += '}';
  return body;
}

String ButtonService::statusJson() {
  String body;
  body.reserve(1100);
  body += '{';
  appendButtonJson(body, false);
  body += '}';
  return body;
}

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

namespace {


// pins in button id order and their names
const uint8_t kPins[] = {0, 1, 2, 3, 8};
const char* const kNames[] = {"play", "backward", "forward", "random",
                              "repeat"};



// how long the combo splash stays up while both buttons are held
constexpr uint32_t kSplashHoldMs = 3600000UL;

// window that turns a second Back click into a previous-track command
constexpr uint32_t kDoubleTapMs = 350UL;

// safety release for injected holds without a release
constexpr uint32_t kInjectSafetyMs = 30000UL;

// readable name for a play mode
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

// readable name for a repeat mode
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

}

// name for a button id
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
  return false;
}









// store the services and initialise the pins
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
  // seed each input from the current pin level
  for (int i = 0; i < kButtonCount; ++i) {
    Input& in = inputs_[i];
    in = Input();
    in.pin = kPins[i];
    pinMode(in.pin, INPUT_PULLUP);
    
    
    
    const bool held = digitalRead(in.pin) == LOW;
    in.raw_pressed = held;
    in.stable_pressed = held;
    in.hold_fired = held;
    in.raw_change_ms = now;
    in.press_start_ms = now;
  }
  begun_ = true;

  log.info("BTN",
           "five buttons ready: Play GPIO0, Backward GPIO1, Forward GPIO2, "
           "Random GPIO3, Repeat GPIO8; debounce %lu ms, hold %lu ms, tap on "
           "release before %lu ms, no double-tap window",
           static_cast<unsigned long>(kDebounceMs),
           static_cast<unsigned long>(kHoldMs),
           static_cast<unsigned long>(kHoldMs));
}

// read the raw pin level
uint32_t ButtonService::pinLevel(ButtonId button) const {
  return static_cast<uint32_t>(digitalRead(kPins[static_cast<int>(button)]));
}

// true while a menu is showing
bool ButtonService::menuOpen() const {
  return display_->menuOpen();
}

// remember the last event for the debug json
void ButtonService::recordEvent(Input& in, const char* event, uint32_t now) {
  in.last_event = event;
  in.last_event_ms = now;
}

// debounce inputs, fire edges and tick the ramps
void ButtonService::loop() {
  if (!begun_) {
    return;
  }
  const uint32_t now = millis();
  const bool locked = sink_ != nullptr && sink_->locked();
  if (locked && volume_ramp_active_) {
    // freeze the ramp without persisting a new level
    volume_ramp_active_ = false;
    volume_ramp_direction_ = 0;
    display_->setVolumeRampActive(false);
    log_->debug("BTN", "volume ramp stopped by reader lockout");
  }

  processEdges(now);

  // sample raw levels and debounce changes
  for (int i = 0; i < kButtonCount; ++i) {
    const ButtonId id = static_cast<ButtonId>(i);
    Input& in = inputs_[i];
    const bool raw = (digitalRead(in.pin) == LOW) || debug_low_[i];
    if (raw != in.raw_pressed) {
      in.raw_pressed = raw;
      in.raw_change_ms = now;
      log_->debug("BTN", "%s raw -> %s", buttonName(id),
                  raw ? "down" : "up");
    }
    if (in.raw_pressed != in.stable_pressed &&
        now - in.raw_change_ms >= kDebounceMs) {
      in.stable_pressed = in.raw_pressed;
      log_->debug("BTN", "%s debounced %s", buttonName(id),
                  in.stable_pressed ? "down" : "up");
      if (in.stable_pressed) {
        onPress(id, now);
      } else {
        onRelease(id, now);
      }
    }
  }

  
  // fire a hold once the press is long enough
  for (int i = 0; i < kButtonCount; ++i) {
    Input& in = inputs_[i];
    if (in.stable_pressed && !in.hold_fired &&
        now - in.press_start_ms >= kHoldMs) {
      onHold(static_cast<ButtonId>(i), now);
    }
  }

  tickVolumeRamp(now);

  // a single Back click restarts the track once the double-tap window ends
  if (back_restart_pending_ && now - back_restart_ms_ >= kDoubleTapMs) {
    back_restart_pending_ = false;
    Input& in = inputs_[static_cast<int>(ButtonId::Backward)];
    if (locked || menuOpen() || sink_ == nullptr) {
      ++in.suppressed;
      recordEvent(in, "restart_suppressed", now);
    } else {
      const bool ok = sink_->restartTrack();
      recordEvent(in, "tap_restart", now);
      if (!ok) {
        ++in.refused;
      }
      log_->debug("BTN", "Back tap -> restart%s", ok ? "" : " refused");
    }
  }

  // drop the optimistic display when its window ends
  if (optimistic_valid_until_ != 0 &&
      static_cast<int32_t>(now - optimistic_valid_until_) >= 0) {
    optimistic_valid_until_ = 0;
    optimistic_playing_ = false;


    // restore the real state instead of assuming playback stopped
    display_->setPlaybackState(sink_->playbackStateLabel());
    led_->clearOptimistic();
    log_->debug("BTN", "optimistic playback display expired after 5 s");
  }
}

// start a press, count it and handle menu scroll
void ButtonService::onPress(ButtonId button, uint32_t now) {
  const int index = static_cast<int>(button);
  Input& in = inputs_[index];
  in.presses++;
  in.press_start_ms = now;
  in.hold_fired = false;
  recordEvent(in, "press", now);

  // the reader lockout freezes every input, including menus and scroll
  if (sink_ != nullptr && sink_->locked()) {
    in.hold_fired = true;
    in.suppressed++;
    recordEvent(in, "lockout_suppressed", now);
    return;
  }

  display_->dismissWarning();

  // forward and back scroll an open menu
  if ((button == ButtonId::Forward || button == ButtonId::Backward) &&
      menuOpen()) {
    const int direction = button == ButtonId::Forward ? 1 : -1;
    display_->scrollMenu(direction);
    log_->debug("BTN", "%s scrolls %s menu", buttonName(button),
               display_->menuIsDevice() ? "device" : "user");
  }

  // a second Back press inside the window converts the pending restart into
  // a previous-track click on release
  if (button == ButtonId::Backward && !menuOpen() && back_restart_pending_ &&
      now - back_restart_ms_ <= kDoubleTapMs) {
    back_restart_pending_ = false;
    back_second_tap_ = true;
    log_->debug("BTN", "Back second click: previous track");
  }

  log_->debug("BTN", "%s press #%lu (menu %s)", buttonName(button),
              static_cast<unsigned long>(in.presses),
              menuOpen() ? "open" : "closed");
}

// act on a long press for each button
void ButtonService::onHold(ButtonId button, uint32_t now) {
  Input& in = inputs_[static_cast<int>(button)];
  in.hold_fired = true;
  if (sink_ != nullptr && sink_->locked()) {
    in.suppressed++;
    recordEvent(in, "lockout_suppressed", now);
    return;
  }
  in.holds++;
  recordEvent(in, "hold", now);

  log_->debug("BTN", "%s hold fired at %lu ms", buttonName(button),
              static_cast<unsigned long>(now - in.press_start_ms));

  switch (button) {
    // play hold toggles the strip at runtime
    case ButtonId::Play:
      if (led_ != nullptr) {
        led_->toggleEnabled();
        const bool enabled = led_->isEnabled();
        display_->showLedState(enabled, config_->config().led_brightness, 2000);
        recordEvent(in, enabled ? "leds_on" : "leds_off", now);
        log_->debug("BTN", "Play hold toggles LEDs -> %s",
                   enabled ? "on" : "off");
      }
      break;

    // holds ramp volume only
    case ButtonId::Backward:
    case ButtonId::Forward:
      startVolumeRamp(button == ButtonId::Forward ? 1 : -1, now);
      break;

    // random/repeat hold alone opens its menu; both held shows the splash
    case ButtonId::Random:
    case ButtonId::Repeat: {
      const ButtonId other = button == ButtonId::Random ? ButtonId::Repeat
                                                       : ButtonId::Random;
      const Input& other_in = inputs_[static_cast<int>(other)];
      if (other_in.stable_pressed && other_in.hold_fired) {
        // the second hold of the combo: close a menu the first hold opened,
        // then show the splash once for this combo
        const bool device_menu = display_->menuIsDevice();
        display_->closeMenu();
        combo_hold_active_ = true;
        if (device_menu) {
          // closing the device menu commits playback to the selected device
          sink_->ensureSelectedDevicePlaying();
        }
        if (!combo_splash_active_) {
          display_->showSplash(kSplashHoldMs);
          combo_splash_active_ = true;
          log_->debug("BTN", "Random+Repeat hold shows splash");
        }
        break;
      }
      const bool device = button == ButtonId::Repeat;
      if (!display_->openMenu(device)) {
        in.refused++;
        log_->debug("BTN", "%s hold: %s menu unavailable",
                   buttonName(button), device ? "device" : "user");
      } else {
        log_->debug("BTN", "%s hold opens the %s menu", buttonName(button),
                   device ? "device" : "user");
      }
      break;
    }

    case ButtonId::Count:
      break;
  }
}

// finish a press and fire the tap or commit
void ButtonService::onRelease(ButtonId button, uint32_t now) {
  Input& in = inputs_[static_cast<int>(button)];
  recordEvent(in, "release", now);
  if (sink_ != nullptr && sink_->locked()) {
    in.suppressed++;
    recordEvent(in, "lockout_suppressed", now);
    if (button == ButtonId::Backward) {
      back_restart_pending_ = false;
      back_second_tap_ = false;
    }
    return;
  }
  log_->debug("BTN", "%s release after %lu ms", buttonName(button),
              static_cast<unsigned long>(now - in.press_start_ms));

  switch (button) {
    // play hold toggles the LEDs; a tap is suppressed while a menu is open
    case ButtonId::Play:
      if (in.hold_fired) {
        return;
      }
      if (menuOpen()) {
        in.suppressed++;
        recordEvent(in, "tap_suppressed_menu", now);
        log_->debug("BTN", "Play tap suppressed: a menu is open");
        return;
      }
      tapPlay(now);
      return;

    // stop the volume ramp and fire a track tap when no menu is open
    case ButtonId::Backward:
    case ButtonId::Forward:
      if (volume_ramp_active_) {
        config_->setStoredVolume(config_->config().stored_volume);
      }
      volume_ramp_active_ = false;
      display_->setVolumeRampActive(false);
      if (in.hold_fired) {
        // a hold is a volume ramp, not the second click of a double tap
        if (button == ButtonId::Backward) {
          back_second_tap_ = false;
        }
        return;
      }
      fireTap(button, now);
      return;

    // random release commits its user menu, otherwise toggles the play mode
    case ButtonId::Random:
      if (combo_splash_active_) {
        display_->showSplash(0);
        combo_splash_active_ = false;
        if (!inputs_[static_cast<int>(ButtonId::Repeat)].stable_pressed) {
          combo_hold_active_ = false;
        }
        recordEvent(in, "splash_hide", now);
        log_->debug("BTN", "Random+Repeat combo hides splash");
        return;
      }
      if (combo_hold_active_) {
        // second release of the combo: never fire a tap
        combo_hold_active_ = false;
        recordEvent(in, "combo_release_suppressed", now);
        log_->debug("BTN", "Random combo release suppressed");
        return;
      }
      if (menuOpen() && display_->menuIsDevice()) {
        // a Random tap must not cycle shuffle behind an open device menu
        in.suppressed++;
        recordEvent(in, "tap_suppressed_device_menu", now);
        log_->debug("BTN", "Random tap suppressed: device menu open");
        return;
      }
      if (menuOpen() && !display_->menuIsDevice()) {
        const bool committed = display_->commitMenu();
        recordEvent(in, committed ? "menu_commit" : "menu_close_no_commit", now);
        log_->debug("BTN", "Random release commits user menu: %s",
                   committed ? "selection changed" : "no change");
        if (committed) {
          // the same selection-change path as a user command tag
          sink_->ensureSelectedUserPlaying();
        }
        return;
      }
      if (in.hold_fired) {
        return;
      }
      fireTap(ButtonId::Random, now);
      return;

    // repeat release commits its device menu, otherwise cycles repeat
    case ButtonId::Repeat:
      if (combo_splash_active_) {
        display_->showSplash(0);
        combo_splash_active_ = false;
        if (!inputs_[static_cast<int>(ButtonId::Random)].stable_pressed) {
          combo_hold_active_ = false;
        }
        recordEvent(in, "splash_hide", now);
        log_->debug("BTN", "Random+Repeat combo hides splash");
        return;
      }
      if (combo_hold_active_) {
        // second release of the combo: never fire a tap
        combo_hold_active_ = false;
        recordEvent(in, "combo_release_suppressed", now);
        log_->debug("BTN", "Repeat combo release suppressed");
        return;
      }
      if (menuOpen() && display_->menuIsDevice()) {
        const bool committed = display_->commitMenu();
        recordEvent(in, committed ? "menu_commit" : "menu_close_no_commit", now);
        log_->debug("BTN", "Repeat release commits device menu: %s",
                   committed ? "selection changed" : "no change");
        // closing the device menu always moves playback to the selected device
        sink_->ensureSelectedDevicePlaying();
        return;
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
  if (sink_ != nullptr && sink_->locked()) {
    in.suppressed++;
    recordEvent(in, "lockout_suppressed", now);
    return;
  }
  in.taps++;
  recordEvent(in, "tap", now);

  bool optimistic = false;
  bool accepted = false;
  String detail;
  if (play_stop_ != nullptr) {
    
    
    
    bool playing = false;
    accepted = play_stop_->playStop(detail, playing);
    if (!accepted) {
      in.refused++;
      log_->debug("BTN", "Play tap ignored%s%s",
                 detail.length() > 0 ? ": " : "",
                 detail.length() > 0 ? detail.c_str() : "");
      return;
    }
    optimistic = playing;
  } else {
    // fall back to the sink when no handler is set
    const bool fresh =
        optimistic_valid_until_ != 0 &&
        static_cast<int32_t>(now - optimistic_valid_until_) < 0;
    const bool current = fresh ? optimistic_playing_ : false;
    optimistic = !current;
    accepted = sink_->playPause(optimistic);
  }

  optimistic_playing_ = optimistic;
  optimistic_valid_until_ = now + kOptimisticMs;
  display_->setPlaybackState(optimistic_playing_ ? "playing" : "paused");
  
  
  // show expected state until real feedback arrives
  led_->onOptimisticPlay(optimistic_playing_,
                         config_->config().play_mode);
  if (!accepted) {
    in.refused++;
  }
  log_->debug("BTN", "Play tap -> optimistic %s%s%s",
             optimistic_playing_ ? "play" : "pause",
             sink_->hasTarget() ? "" : " (no target)",
             detail.length() > 0 ? detail.c_str() : "");
}

// real state replaces the optimistic display
void ButtonService::noteRealPlayback(bool playing) {
  if (optimistic_valid_until_ == 0) {
    return;
  }
  optimistic_valid_until_ = 0;
  optimistic_playing_ = playing;
  led_->clearOptimistic();
  log_->debug("BTN", "real playback state changed to %s; optimistic display "
                    "expired",
             playing ? "playing" : "paused");
}

void ButtonService::fireTap(ButtonId button, uint32_t now) {
  Input& in = inputs_[static_cast<int>(button)];
  if (sink_ != nullptr && sink_->locked()) {
    in.suppressed++;
    recordEvent(in, "lockout_suppressed", now);
    return;
  }
  switch (button) {
    // forward changes track when no menu is open
    case ButtonId::Forward: {
      if (menuOpen()) {
        in.suppressed++;
        recordEvent(in, "tap_suppressed_menu", now);
        log_->debug("BTN", "%s tap suppressed: menu open", buttonName(button));
        return;
      }
      in.taps++;
      recordEvent(in, "tap", now);
      const bool ok = sink_->next();
      if (!ok) {
        in.refused++;
      }
      log_->debug("BTN", "Forward tap -> next%s", ok ? "" : " refused");
      return;
    }

    // back restarts the track on a single click. The second click of a double
    // tap cancels the restart and goes to the previous track instead.
    case ButtonId::Backward: {
      if (menuOpen()) {
        in.suppressed++;
        recordEvent(in, "tap_suppressed_menu", now);
        log_->debug("BTN", "%s tap suppressed: menu open", buttonName(button));
        return;
      }
      in.taps++;
      recordEvent(in, "tap", now);
      if (back_second_tap_) {
        back_second_tap_ = false;
        const bool ok = sink_->previous();
        if (!ok) {
          in.refused++;
        }
        log_->debug("BTN", "Back second tap -> previous%s",
                   ok ? "" : " refused");
        return;
      }
      // wait out the double-tap window before restarting
      back_restart_pending_ = true;
      back_restart_ms_ = now;
      log_->debug("BTN", "Back tap armed: restart in %lu ms",
                  static_cast<unsigned long>(kDoubleTapMs));
      return;
    }

    // random tap toggles the play mode
    case ButtonId::Random: {
      if (menuOpen()) {
        in.suppressed++;
        recordEvent(in, "tap_suppressed_menu", now);
        log_->debug("BTN", "Random tap suppressed: a menu is open");
        return;
      }
      in.taps++;
      recordEvent(in, "tap", now);
      const bool ok = sink_->toggleShuffle();
      if (!ok) {
        in.refused++;
      }
      log_->debug("BTN", "Random tap: shuffle cycle %s",
                 ok ? "sent" : "refused");
      return;
    }

    // repeat tap cycles off, all and one
    case ButtonId::Repeat: {
      in.taps++;
      recordEvent(in, "tap", now);
      const uint8_t repeat = config_->config().repeat;
      const uint8_t next = static_cast<uint8_t>((repeat + 1) % 3);
      config_->setRepeat(next);
      log_->debug("BTN", "Repeat tap: repeat %s -> %s", repeatName(repeat),
                 repeatName(next));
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
  if (sink_ != nullptr && sink_->locked()) {
    in.suppressed++;
    recordEvent(in, "lockout_suppressed", now);
    return;
  }
  if (menuOpen()) {
    in.suppressed++;
    log_->debug("BTN", "volume ramp suppressed (menu open)");
    return;
  }
  if (!sink_->hasTarget()) {
    in.refused++;
    const char* operation = direction > 0 ? "volume up" : "volume down";
    log_->warn("BTN", "%s ramp refused: no target player until Phase 7",
               operation);
    notifications_->emit("play.no_target", operation);
    return;
  }
  volume_ramp_active_ = true;
  volume_ramp_direction_ = direction;
  volume_next_ms_ = now + kRampMs;
  display_->setVolumeRampActive(true);
  log_->debug("BTN", "volume ramp %s starts at %.2f (0.02 per 200 ms)",
             direction > 0 ? "up" : "down",
             static_cast<double>(config_->config().stored_volume));
}

// step volume while the ramp is active
void ButtonService::tickVolumeRamp(uint32_t now) {
  if (!volume_ramp_active_) {
    return;
  }
  if (sink_ != nullptr && sink_->locked()) {
    volume_ramp_active_ = false;
    volume_ramp_direction_ = 0;
    display_->setVolumeRampActive(false);
    return;
  }
  if (!sink_->hasTarget()) {
    // persist the reached value and latch it for the next target
    config_->setStoredVolume(config_->config().stored_volume);
    sink_->volumeStep(0.0f);
    volume_ramp_active_ = false;
    display_->setVolumeRampActive(false);
    log_->warn("BTN", "volume ramp stopped: target player disappeared");
    return;
  }
  if (static_cast<int32_t>(now - volume_next_ms_) < 0) {
    return;
  }
  
  
  // resync when the loop fell far behind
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
  config_->setStoredVolumeLive(level);
  const bool ok = sink_->volumeStep(static_cast<float>(volume_ramp_direction_) *
                                    kVolumeStep);
  log_->debug("BTN", "volume step %.2f (%s)", static_cast<double>(level),
             ok ? "sent" : "refused");
}

// queue a synthetic edge at a given time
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
  
  
  // overwrite the first slot when the queue is full
  edges_[0].active = true;
  edges_[0].button = button;
  edges_[0].pressed = false;
  edges_[0].at_ms = at_ms;
}

// drop queued edges for a button
void ButtonService::clearEdges(ButtonId button) {
  for (int i = 0; i < kMaxEdges; ++i) {
    if (edges_[i].active && edges_[i].button == button) {
      edges_[i].active = false;
    }
  }
}

// apply due edges in time order
void ButtonService::processEdges(uint32_t now) {
  
  // apply edges in the order they were scheduled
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
        "unknown button (play, backward, forward, random, repeat)";
    return false;
  }
  String action = event;
  action.trim();
  action.toLowerCase();

  // keep requested repeat and gap values sane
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
  // tap and press schedule press and release pairs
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
    
    
    // safety release in case no later event arrives
    scheduleEdge(id, false, now + kInjectSafetyMs);
    message = String(action == "tap" ? "tap" : "press") + " x" + String(repeat) +
              (repeat > 1 ? String(" gap ") + String(gap_ms) + " ms" : String()) +
              (action == "press" ? String(" press ") + String(ms) + " ms"
                                 : String(" 120 ms press"));
  // hold stays down until released or the safety cap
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
  // release schedules a single up edge
  } else if (action == "release" || action == "up") {
    scheduleEdge(id, false, now);
    message = "release scheduled";
  } else {
    message = "unknown event (tap, press, hold, down, release, up)";
    return false;
  }

  injected_edges_++;
  log_->debug("BTN", "debug inject %s %s; %s", buttonName(id), action.c_str(),
             message.c_str());
  return true;
}

// build the shared button json body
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
  body += (display_->menuIsDevice() ? "true" : "false");
  body += ",\"leds_enabled\":";
  body += (led_ != nullptr && led_->isEnabled() ? "true" : "false");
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
  body += ",\"target\":{\"present\":";
  body += (sink_->hasTarget() ? "true" : "false");
  body += ",\"name\":\"";
  body += sink_->targetName();
  body += "\"}";
  body += ",\"injected_edges\":";
  body += static_cast<unsigned long>(injected_edges_);
  body += ",\"buttons\":{";

  // per-button counters and state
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

  // include scheduled edges in the full output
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

// full snapshot for the debug endpoint
String ButtonService::debugJson() {
  String body;
  body.reserve(2200);
  body += "{\"ok\":true,";
  appendButtonJson(body, true);
  body += '}';
  return body;
}

// compact snapshot for the status endpoint
String ButtonService::statusJson() {
  String body;
  body.reserve(1100);
  body += '{';
  appendButtonJson(body, false);
  body += '}';
  return body;
}

#include "led.h"

#include <esp_system.h>
#include <math.h>
#include <stdio.h>

#include "config_store.h"
#include "log.h"
#include "state_lock.h"

namespace {

constexpr float kPi = 3.14159265f;

// clamp a level into a pixel byte
uint8_t toByte(float value) {
  if (value <= 0.0f) {
    return 0;
  }
  if (value >= 255.0f) {
    return 255;
  }
  return static_cast<uint8_t>(value + 0.5f);
}

// format a float with fixed decimals into a string
void appendFixed(String& out, float value, uint8_t decimals) {
  char buffer[20];
  snprintf(buffer, sizeof(buffer), "%.*f", static_cast<int>(decimals),
           static_cast<double>(value));
  out += buffer;
}

}  

// map a family id to a readable name
const char* LedService::familyName(uint8_t family) {
  switch (family) {
    case kFamilyCyan:
      return "cyan";
    case kFamilyPurple:
      return "purple";
    case kFamilyBlue:
      return "blue";
    case kFamilyWhite:
      return "white";
    case kFamilyOff:
    default:
      return "off";
  }
}

float LedService::randomUnit() {
  
  // random value from zero to one
  return static_cast<float>(esp_random() & 0x00FFFFFFu) / 16777215.0f;
}

void LedService::begin(LogService& log, ConfigStore& config) {
  log_ = &log;
  config_ = &config;

  // start with the strip dark
  strip_.begin();
  strip_.setBrightness(255);
  strip_.clear();

  // seed each pixel with its own animation variation
  for (uint8_t i = 0; i < kPixelCount; ++i) {
    rate_[i] = 0.92f + randomUnit() * 0.16f;
    phase_[i] = randomUnit();
    drift_[i] = randomUnit();
  }

  // restore saved brightness and playback mode
  const uint8_t brightness = config_->config().led_brightness;
  play_mode_cache_ = config_->config().play_mode;
  derived_family_ = familyFor(playing_, play_mode_cache_);

  // start the task clock and paint the first frame
  const uint32_t now = millis();
  last_tick_ms_ = now;
  last_derive_ms_ = now;
  begun_ = true;
  tick(now);

  log_->info("LED",
             "WS2812B %u px GPIO%u GRB via RMT, tick %lu ms, derive %lu ms, "
             "brightness %u",
             static_cast<unsigned>(kPixelCount),
             static_cast<unsigned>(kDataPin),
             static_cast<unsigned long>(kTickMs),
             static_cast<unsigned long>(kDeriveMs),
             static_cast<unsigned>(brightness));
  log_->info("LED",
             "per-pixel rate %.2f-%.2f, random phase and drift offset per boot",
             0.92, 1.08);
}

void LedService::loop() {
  StateGuard guard(__FILE__, __LINE__);
  if (!begun_) {
    return;
  }
  // run a tick only when the interval is due
  const uint32_t now = millis();
  if (now - last_tick_ms_ < kTickMs) {
    return;
  }
  
  
  last_tick_ms_ = now;
  tick(now);
}

void LedService::tick(uint32_t now) {
  ++ticks_;

  // refresh the derived family on its slower timer
  if (now - last_derive_ms_ >= kDeriveMs) {
    last_derive_ms_ = now;
    updateDerived();
  }

  // clear the optimistic family once it expires
  if (optimistic_active_ &&
      static_cast<int32_t>(now - optimistic_until_ms_) >= 0) {
    optimistic_active_ = false;
    log_->debug("LED", "optimistic family expired after %lu ms",
                static_cast<unsigned long>(kOptimisticMs));
  }

  
  
  // blink the active acknowledgement or rejection pattern
  if (reject_active_ || ack_active_) {
    const uint8_t kind = reject_active_ ? 2 : 1;
    const uint32_t start = reject_active_ ? reject_start_ms_ : ack_start_ms_;
    const uint32_t elapsed = now - start;
    const bool on = pulseOn(elapsed);
    bool& last_on = reject_active_ ? reject_last_on_ : ack_last_on_;
    if (on != last_on) {
      last_on = on;
      recordTransition(kind, on, elapsed);
      logTransition(kind, on, elapsed);
    }
    off_painted_ = false;
    if (on) {
      if (reject_active_) {
        writeUniform(now, 255, 0, 0);
      } else {
        writeUniform(now, 0, 255, 0);
      }
    } else {
      paintBlack(now);
    }
    return;
  }

  // hold the strip black when brightness is zero
  const uint8_t brightness = config_->config().led_brightness;
  if (brightness == 0) {
    
    
    if (!off_painted_) {
      paintBlack(now);
      off_painted_ = true;
      log_->info("LED", "brightness 0: black painted once and held");
    }
    return;
  }
  off_painted_ = false;

  // animate the family that should currently show
  const uint8_t family =
      optimistic_active_ ? optimistic_family_ : derived_family_;
  if (family == kFamilyOff) {
    paintBlack(now);
    return;
  }
  writeAnimation(now, family, brightness);
}

void LedService::updateDerived() {
  // follow the latest play mode
  const uint8_t mode = config_->config().play_mode;
  const bool mode_changed = mode != play_mode_cache_;
  play_mode_cache_ = mode;
  derived_family_ = familyFor(playing_, mode);
  
  
  // keep an optimistic family aligned with the mode change
  if (mode_changed && optimistic_active_ && optimistic_playing_) {
    optimistic_family_ = familyFor(true, mode);
  }
}

uint8_t LedService::familyFor(bool playing, uint8_t play_mode) const {
  // pick the family for the playback state and mode
  if (!playing) {
    return kFamilyWhite;
  }
  switch (play_mode) {
    case 1:
      return kFamilyPurple;
    case 2:
      return kFamilyBlue;
    case 0:
    default:
      return kFamilyCyan;
  }
}

void LedService::setPlaybackPlaying(bool playing) {
  StateGuard guard(__FILE__, __LINE__);
  // ignore calls that match the current state
  if (playing == playing_) {
    return;
  }
  playing_ = playing;
  updateDerived();
  // real playback state wins over optimistic feedback
  if (optimistic_active_) {
    optimistic_active_ = false;
    log_->debug("LED", "real playback state changed, optimistic family cleared");
  }
}

void LedService::onOptimisticPlay(bool playing, uint8_t play_mode) {
  StateGuard guard(__FILE__, __LINE__);
  // show the expected family until playback confirms
  optimistic_active_ = true;
  optimistic_playing_ = playing;
  optimistic_family_ = playing ? familyFor(true, play_mode) : kFamilyWhite;
  optimistic_until_ms_ = millis() + kOptimisticMs;
  log_->debug("LED", "optimistic family %s for %lu ms",
              familyName(optimistic_family_),
              static_cast<unsigned long>(kOptimisticMs));
}

void LedService::setOptimisticFamily(uint8_t family) {
  StateGuard guard(__FILE__, __LINE__);
  // accept only known families
  if (family < kFamilyCyan || family > kFamilyWhite) {
    return;
  }
  // hold the family for the optimistic window
  optimistic_active_ = true;
  optimistic_playing_ = family != kFamilyWhite;
  optimistic_family_ = family;
  optimistic_until_ms_ = millis() + kOptimisticMs;
}

void LedService::clearOptimistic() {
  StateGuard guard(__FILE__, __LINE__);
  optimistic_active_ = false;
}

void LedService::acknowledge() {
  StateGuard guard(__FILE__, __LINE__);
  const uint32_t now = millis();
  // start the green acknowledgement pulse
  ack_active_ = true;
  ack_start_ms_ = now;
  ack_last_on_ = false;
  reject_active_ = false;
  reject_last_on_ = false;
  off_painted_ = false;
  resetTransitions();
  log_->info("LED",
             "acknowledgement: green %u x %lu ms on/off then solid "
             "(full level)",
             static_cast<unsigned>(kPulseCount),
             static_cast<unsigned long>(kPulseHalfMs));
}

void LedService::reject() {
  StateGuard guard(__FILE__, __LINE__);
  const uint32_t now = millis();
  // start the red rejection pulse
  reject_active_ = true;
  reject_start_ms_ = now;
  reject_last_on_ = false;
  ack_active_ = false;
  ack_last_on_ = false;
  off_painted_ = false;
  resetTransitions();
  log_->warn("LED",
             "rejection: red %u x %lu ms on/off then solid (full level)",
             static_cast<unsigned>(kPulseCount),
             static_cast<unsigned long>(kPulseHalfMs));
}

void LedService::clearTagFeedback() {
  StateGuard guard(__FILE__, __LINE__);
  // cancel any running tag feedback
  const bool was_active = ack_active_ || reject_active_;
  ack_active_ = false;
  reject_active_ = false;
  ack_last_on_ = false;
  reject_last_on_ = false;
  if (was_active) {
    log_->debug("LED", "tag feedback cleared");
  }
}

uint8_t LedService::effectiveFamily() const {
  StateGuard guard(__FILE__, __LINE__);
  // prefer the optimistic family while it is valid
  if (optimisticValid()) {
    return optimistic_family_;
  }
  return familyFor(playing_, config_->config().play_mode);
}

bool LedService::optimisticValid() const {
  return optimistic_active_ && optimistic_until_ms_ != 0 &&
         static_cast<int32_t>(millis() - optimistic_until_ms_) < 0;
}

bool LedService::pulseOn(uint32_t elapsed) const {
  // stay solid after the pulse sequence ends
  const uint32_t solid_at =
      kPulseHalfMs * 2U * static_cast<uint32_t>(kPulseCount);
  if (elapsed >= solid_at) {
    return true;
  }
  return ((elapsed / kPulseHalfMs) % 2U) == 0;
}

void LedService::writeAnimation(uint32_t now, uint8_t family,
                                uint8_t brightness) {
  
  // colour stops for each family blend
  static const float tones[3][3][3] = {
      {{0.0f, 1.0f, 1.0f},
       {0.0f, 190.0f / 255.0f, 1.0f},
       {0.0f, 1.0f, 190.0f / 255.0f}},
      {{128.0f / 255.0f, 0.0f, 1.0f},
       {170.0f / 255.0f, 0.0f, 220.0f / 255.0f},
       {95.0f / 255.0f, 0.0f, 205.0f / 255.0f}},
      {{0.0f, 0.0f, 1.0f},
       {0.0f, 90.0f / 255.0f, 1.0f},
       {60.0f / 255.0f, 0.0f, 1.0f}},
  };

  // scale the configured brightness into a level
  const float base = static_cast<float>(brightness) / 100.0f;
  for (uint8_t i = 0; i < kPixelCount; ++i) {
    const float period_mult = rate_[i];

    
    // breathe with a per-pixel rate and phase
    const float breath_period = 2000.0f * period_mult;
    float breath =
        static_cast<float>(now % static_cast<uint32_t>(breath_period)) /
            breath_period +
        phase_[i];
    while (breath >= 1.0f) {
      breath -= 1.0f;
    }
    const float wave = 0.85f + 0.15f * sinf(2.0f * kPi * breath);

    float r = 1.0f;
    float g = 1.0f;
    float b = 1.0f;
    float drift_value = 0.0f;
    if (family != kFamilyWhite) {
      
      // drift through the family colour stops
      const float drift_period = 6000.0f * period_mult;
      float drift_phase =
          static_cast<float>(now % static_cast<uint32_t>(drift_period)) /
              drift_period +
          drift_[i];
      while (drift_phase >= 1.0f) {
        drift_phase -= 1.0f;
      }
      drift_value = drift_phase * 3.0f;
      int segment = static_cast<int>(drift_value);
      if (segment > 2) {
        segment = 2;
      }
      float t = drift_value - static_cast<float>(segment);
      t = t * t * (3.0f - 2.0f * t);
      const int next = (segment + 1) % 3;
      const float* from = tones[family - 1][segment];
      const float* to = tones[family - 1][next];
      r = from[0] + (to[0] - from[0]) * t;
      g = from[1] + (to[1] - from[1]) * t;
      b = from[2] + (to[2] - from[2]) * t;
    }

    // scale the colour and write the pixel
    const float level = base * wave;
    const uint8_t r8 = toByte(r * level * 255.0f);
    const uint8_t g8 = toByte(g * level * 255.0f);
    const uint8_t b8 = toByte(b * level * 255.0f);

    last_rgb_[i][0] = r8;
    last_rgb_[i][1] = g8;
    last_rgb_[i][2] = b8;
    strip_.setPixelColor(i, r8, g8, b8);

    // keep the first pixel values for diagnostics
    if (i == 0) {
      last_wave0_ = wave;
      last_breath0_ = breath;
      last_drift0_ = drift_value;
    }
  }

  // push the frame and cache what was painted
  strip_.show();
  last_write_ms_ = now;
  last_on_ = true;
  last_family_ = family;
  last_base_ = base;
}

void LedService::writeUniform(uint32_t now, uint8_t r, uint8_t g, uint8_t b) {
  // paint every pixel the same colour
  for (uint8_t i = 0; i < kPixelCount; ++i) {
    last_rgb_[i][0] = r;
    last_rgb_[i][1] = g;
    last_rgb_[i][2] = b;
    strip_.setPixelColor(i, r, g, b);
  }
  strip_.show();
  last_write_ms_ = now;
  last_on_ = true;
}

void LedService::paintBlack(uint32_t now) {
  // clear every pixel and the cached frame
  for (uint8_t i = 0; i < kPixelCount; ++i) {
    last_rgb_[i][0] = 0;
    last_rgb_[i][1] = 0;
    last_rgb_[i][2] = 0;
    strip_.setPixelColor(i, 0, 0, 0);
  }
  strip_.show();
  last_write_ms_ = now;
  last_on_ = false;
  last_family_ = kFamilyOff;
  last_base_ = 0.0f;
  last_wave0_ = 0.0f;
  last_breath0_ = 0.0f;
  last_drift0_ = 0.0f;
}

void LedService::resetTransitions() {
  // empty the transition log
  transition_count_ = 0;
  transition_next_ = 0;
}

void LedService::recordTransition(uint8_t kind, bool on, uint32_t elapsed) {
  // copy the edge into the log
  Transition entry;
  entry.elapsed_ms = elapsed;
  entry.kind = kind;
  entry.on = on;
  if (transition_count_ < kMaxTransitions) {
    transitions_[transition_count_] = entry;
    ++transition_count_;
  } else {
    // overwrite the oldest entry when full
    transitions_[transition_next_] = entry;
    transition_next_ = (transition_next_ + 1) % kMaxTransitions;
  }
}

void LedService::logTransition(uint8_t kind, bool on,
                               uint32_t elapsed) const {
  // log each pulse edge with its elapsed time
  const char* name = kind == 2 ? "reject" : "ack";
  const uint32_t solid_at =
      kPulseHalfMs * 2U * static_cast<uint32_t>(kPulseCount);
  if (on && elapsed >= solid_at) {
    log_->info("LED", "%s solid %s at %lu ms", name,
               kind == 2 ? "red" : "green",
               static_cast<unsigned long>(elapsed));
  } else {
    log_->info("LED", "%s %s at %lu ms", name, on ? "on" : "off",
               static_cast<unsigned long>(elapsed));
  }
}

String LedService::statusJson() const {
  StateGuard guard(__FILE__, __LINE__);
  // build the led status response
  const uint8_t family = effectiveFamily();
  String out;
  out.reserve(260);
  out += "{\"family\":";
  out += static_cast<unsigned>(family);
  out += ",\"family_name\":\"";
  out += familyName(family);
  out += "\",\"derived_family\":";
  out += static_cast<unsigned>(derived_family_);
  out += ",\"brightness\":";
  out += static_cast<unsigned>(config_->config().led_brightness);
  out += ",\"level\":";
  appendFixed(out,
              static_cast<float>(config_->config().led_brightness) / 100.0f, 2);
  out += ",\"playing\":";
  out += playing_ ? "true" : "false";
  out += ",\"optimistic\":";
  out += optimisticValid() ? "true" : "false";
  out += ",\"ack\":";
  out += ack_active_ ? "true" : "false";
  out += ",\"reject\":";
  out += reject_active_ ? "true" : "false";
  out += ",\"off\":";
  out += off_painted_ ? "true" : "false";
  out += ",\"pixels\":";
  out += static_cast<unsigned>(kPixelCount);
  out += '}';
  return out;
}

String LedService::debugJson() const {
  StateGuard guard(__FILE__, __LINE__);
  // build the detailed led debug response
  const uint32_t now = millis();
  const uint8_t family = effectiveFamily();
  const uint8_t brightness = config_->config().led_brightness;
  const uint32_t ack_elapsed =
      ack_active_ ? now - ack_start_ms_ : 0;
  const uint32_t reject_elapsed =
      reject_active_ ? now - reject_start_ms_ : 0;

  // start with strip and timing details
  String out;
  out.reserve(4096);
  out += "{\"pixels\":";
  out += static_cast<unsigned>(kPixelCount);
  out += ",\"pin\":";
  out += static_cast<unsigned>(kDataPin);
  out += ",\"order\":\"GRB\",\"chipset\":\"WS2812\",\"backend\":\"RMT\"";
  out += ",\"tick_ms\":";
  out += static_cast<unsigned long>(kTickMs);
  out += ",\"derive_ms\":";
  out += static_cast<unsigned long>(kDeriveMs);
  out += ",\"now_ms\":";
  out += static_cast<unsigned long>(now);
  out += ",\"ticks\":";
  out += static_cast<unsigned long>(ticks_);

  // report brightness and playback state
  out += ",\"brightness\":";
  out += static_cast<unsigned>(brightness);
  out += ",\"level\":";
  appendFixed(out, static_cast<float>(brightness) / 100.0f, 2);
  out += ",\"off_painted\":";
  out += off_painted_ ? "true" : "false";

  out += ",\"playing\":";
  out += playing_ ? "true" : "false";
  out += ",\"play_mode\":";
  out += static_cast<unsigned>(config_->config().play_mode);
  out += ",\"derived_family\":";
  out += static_cast<unsigned>(derived_family_);
  out += ",\"derived_family_name\":\"";
  out += familyName(derived_family_);
  out += "\",\"effective_family\":";
  out += static_cast<unsigned>(family);
  out += ",\"effective_family_name\":\"";
  out += familyName(family);
  out += '"';

  // report the optimistic family window
  out += ",\"optimistic\":{\"active\":";
  out += optimisticValid() ? "true" : "false";
  out += ",\"playing\":";
  out += optimistic_playing_ ? "true" : "false";
  out += ",\"family\":";
  out += static_cast<unsigned>(optimistic_family_);
  out += ",\"family_name\":\"";
  out += familyName(optimistic_family_);
  out += "\",\"until_ms\":";
  out += static_cast<unsigned long>(optimistic_until_ms_);
  out += ",\"remaining_ms\":";
  out += static_cast<unsigned long>(
      optimisticValid() ? optimistic_until_ms_ - now : 0UL);
  out += '}';

  // report acknowledgement pulse state
  out += ",\"ack\":{\"active\":";
  out += ack_active_ ? "true" : "false";
  out += ",\"elapsed_ms\":";
  out += static_cast<unsigned long>(ack_elapsed);
  out += ",\"on\":";
  out += ack_active_ && pulseOn(ack_elapsed) ? "true" : "false";
  out += ",\"solid_at_ms\":";
  out += static_cast<unsigned long>(kPulseHalfMs * 2U * kPulseCount);
  out += '}';

  // report rejection pulse state
  out += ",\"reject\":{\"active\":";
  out += reject_active_ ? "true" : "false";
  out += ",\"elapsed_ms\":";
  out += static_cast<unsigned long>(reject_elapsed);
  out += ",\"on\":";
  out += reject_active_ && pulseOn(reject_elapsed) ? "true" : "false";
  out += ",\"solid_at_ms\":";
  out += static_cast<unsigned long>(kPulseHalfMs * 2U * kPulseCount);
  out += '}';

  // report the last painted animation values
  out += ",\"animation\":{\"family\":";
  out += static_cast<unsigned>(last_family_);
  out += ",\"family_name\":\"";
  out += familyName(last_family_);
  out += "\",\"base\":";
  appendFixed(out, last_base_, 3);
  out += ",\"wave_p0\":";
  appendFixed(out, last_wave0_, 4);
  out += ",\"breath_p0\":";
  appendFixed(out, last_breath0_, 4);
  out += ",\"drift_p0\":";
  appendFixed(out, last_drift0_, 4);
  out += ",\"rate\":[";
  for (uint8_t i = 0; i < kPixelCount; ++i) {
    if (i != 0) {
      out += ',';
    }
    appendFixed(out, rate_[i], 4);
  }
  out += "],\"phase\":[";
  for (uint8_t i = 0; i < kPixelCount; ++i) {
    if (i != 0) {
      out += ',';
    }
    appendFixed(out, phase_[i], 4);
  }
  out += "],\"drift\":[";
  for (uint8_t i = 0; i < kPixelCount; ++i) {
    if (i != 0) {
      out += ',';
    }
    appendFixed(out, drift_[i], 4);
  }
  out += "]}";

  out += ",\"last_write_ms\":";
  out += static_cast<unsigned long>(last_write_ms_);
  out += ",\"last_on\":";
  out += last_on_ ? "true" : "false";

  // list recent pulse edges
  out += ",\"transitions\":[";
  const uint8_t count = transition_count_;
  const uint8_t start =
      count == kMaxTransitions ? transition_next_ : static_cast<uint8_t>(0);
  for (uint8_t i = 0; i < count; ++i) {
    const Transition& tr = transitions_[(start + i) % kMaxTransitions];
    if (i != 0) {
      out += ',';
    }
    out += "{\"kind\":\"";
    out += tr.kind == 2 ? "reject" : "ack";
    out += "\",\"on\":";
    out += tr.on ? "true" : "false";
    out += ",\"elapsed_ms\":";
    out += static_cast<unsigned long>(tr.elapsed_ms);
    out += '}';
  }
  out += ']';

  
  // list the last pixel buffer
  out += ",\"buffer\":[";
  for (uint8_t i = 0; i < kPixelCount; ++i) {
    if (i != 0) {
      out += ',';
    }
    out += '[';
    out += static_cast<unsigned>(last_rgb_[i][0]);
    out += ',';
    out += static_cast<unsigned>(last_rgb_[i][1]);
    out += ',';
    out += static_cast<unsigned>(last_rgb_[i][2]);
    out += ']';
  }
  out += "]}";
  return out;
}

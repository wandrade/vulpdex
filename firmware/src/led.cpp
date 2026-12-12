#include "led.h"

#include <esp_heap_caps.h>
#include <esp_system.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "config_store.h"
#include "crash_breadcrumb.h"
#include "log.h"
#include "state_lock.h"

namespace {

constexpr float kPi = 3.14159265f;

uint8_t toByte(float value) {
  if (value <= 0.0f) {
    return 0;
  }
  if (value >= 255.0f) {
    return 255;
  }
  return static_cast<uint8_t>(value + 0.5f);
}

void appendFixed(String& out, float value, uint8_t decimals) {
  char buffer[20];
  snprintf(buffer, sizeof(buffer), "%.*f", static_cast<int>(decimals),
           static_cast<double>(value));
  out += buffer;
}

void appendEscaped(String& out, const String& value) {
  for (size_t i = 0; i < value.length(); ++i) {
    const unsigned char c = static_cast<unsigned char>(value[i]);
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (c < 0x20) {
          char buffer[7];
          snprintf(buffer, sizeof(buffer), "\\u%04x", c);
          out += buffer;
        } else {
          out += static_cast<char>(c);
        }
        break;
    }
  }
}

// folds accented letters
char foldAccent(unsigned char lead, unsigned char trail) {
  if (lead != 0xC3) {
    return '\0';
  }
  switch (trail) {
    case 0x81:
    case 0xA1:
      return 'a';
    case 0x87:
    case 0xA7:
      return 'c';
    case 0x89:
    case 0xA9:
      return 'e';
    case 0x8D:
    case 0xAD:
      return 'i';
    case 0x91:
    case 0xB1:
      return 'n';
    case 0x93:
    case 0xB3:
      return 'o';
    case 0x9A:
    case 0xBA:
    case 0x9C:
    case 0xBC:
      return 'u';
    default:
      return '\0';
  }
}

// normalizes a seasonal name
String normalizeSeasonalName(const String& input) {
  String out;
  out.reserve(input.length());
  char last = '\0';
  for (size_t i = 0; i < input.length(); ++i) {
    unsigned char uc = static_cast<unsigned char>(input[i]);
    char c = input[i];
    if (uc == 0xC3 && i + 1 < input.length()) {
      const char folded =
          foldAccent(uc, static_cast<unsigned char>(input[i + 1]));
      if (folded != '\0') {
        c = folded;
        ++i;
      }
    } else if (c >= 'A' && c <= 'Z') {
      c = static_cast<char>(c - 'A' + 'a');
    }
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) {
      continue;
    }
    if (c == last) {
      continue;
    }
    out += c;
    last = c;
  }
  return out;
}

String christmasVariantFor(const String& normalized) {
  static const char* const kVariants[] = {
      "feliznatal", "navidad", "navideno", "navidena", "papanoel",
      "xmas",       "christmas", "xristmas", "xhirstmas", "xhristmas",
      "natal"};
  for (const char* variant : kVariants) {
    // excludes longer natal names
    if (strcmp(variant, "natal") == 0) {
      int pos = normalized.indexOf(variant);
      while (pos >= 0) {
        const size_t after = static_cast<size_t>(pos) + 5;
        if (after >= normalized.length() || normalized[after] != 'i') {
          return String(variant);
        }
        pos = normalized.indexOf(variant, static_cast<unsigned int>(pos + 1));
      }
      continue;
    }
    if (normalized.indexOf(variant) >= 0) {
      return String(variant);
    }
  }
  return String();
}

String newYearVariantFor(const String& normalized) {
  static const char* const kVariants[] = {"newyear", "anonovo", "reveillon",
                                          "reveilon", "anonuevo",
                                          "nochevieja"};
  for (const char* variant : kVariants) {
    if (normalized.indexOf(variant) >= 0) {
      return String(variant);
    }
  }
  return String();
}

void appendColorHex(String& out, uint32_t rgb) {
  char buffer[10];
  snprintf(buffer, sizeof(buffer), "\"#%06lX\"",
           static_cast<unsigned long>(rgb & 0x00FFFFFFu));
  out += buffer;
}

void appendColorHex(String& out, const float rgb[3]) {
  const uint8_t r = toByte(rgb[0] * 255.0f);
  const uint8_t g = toByte(rgb[1] * 255.0f);
  const uint8_t b = toByte(rgb[2] * 255.0f);
  appendColorHex(out, (static_cast<uint32_t>(r) << 16) |
                          (static_cast<uint32_t>(g) << 8) | b);
}

void unpackColor(uint32_t rgb, float out[3]) {
  out[0] = static_cast<float>((rgb >> 16) & 0xFFu) / 255.0f;
  out[1] = static_cast<float>((rgb >> 8) & 0xFFu) / 255.0f;
  out[2] = static_cast<float>(rgb & 0xFFu) / 255.0f;
}

void mixColor(const float from[3], const float to[3], float t, float out[3]) {
  out[0] = from[0] + (to[0] - from[0]) * t;
  out[1] = from[1] + (to[1] - from[1]) * t;
  out[2] = from[2] + (to[2] - from[2]) * t;
}

// lightens without whitening
void lightenColor(const float in[3], float amount, float out[3]) {
  float max_channel = in[0];
  if (in[1] > max_channel) {
    max_channel = in[1];
  }
  if (in[2] > max_channel) {
    max_channel = in[2];
  }
  if (max_channel <= 0.0f || max_channel >= 1.0f) {
    memcpy(out, in, sizeof(float) * 3);
    return;
  }
  const float scale = 1.0f + ((1.0f / max_channel) - 1.0f) * amount;
  out[0] = in[0] * scale;
  out[1] = in[1] * scale;
  out[2] = in[2] * scale;
  for (uint8_t i = 0; i < 3; ++i) {
    if (out[i] > 1.0f) {
      out[i] = 1.0f;
    }
  }
}

void darkenColor(const float in[3], float amount, float out[3]) {
  out[0] = in[0] * amount;
  out[1] = in[1] * amount;
  out[2] = in[2] * amount;
}

}

const char* LedService::familyName(uint8_t family) {
  switch (family) {
    case kFamilyIdle:
      return "idle";
    case kFamilyNormal:
      return "normal";
    case kFamilyRandom:
      return "random";
    case kFamilyOff:
    default:
      return "off";
  }
}

const char* LedService::animationName(uint8_t animation) {
  switch (animation) {
    case 0:
      return "idle";
    case 1:
      return "normal";
    case 2:
      return "random";
    default:
      return "idle";
  }
}

float LedService::randomUnit() {
  return static_cast<float>(esp_random() & 0x00FFFFFFu) / 16777215.0f;
}

void LedService::seedPixels(uint8_t from, uint8_t to) {
  if (to > kMaxPixelCount) {
    to = kMaxPixelCount;
  }
  for (uint8_t i = from; i < to; ++i) {
    rate_[i] = 0.92f + randomUnit() * 0.16f;
    phase_[i] = randomUnit();
    drift_[i] = randomUnit();
    heat_[i] = randomUnit();
  }
}

void LedService::begin(LogService& log, ConfigStore& config) {
  log_ = &log;
  config_ = &config;

  // reads stored brightness
  const DeviceConfig cfg = config_->config();
  const uint8_t brightness = cfg.led_brightness;

  // clears the full strip
  strip_.updateLength(kMaxPixelCount);
  strip_.begin();
  strip_.setBrightness(toByte(static_cast<float>(brightness) * 2.55f));
  strip_.clear();
  strip_.show();

  pixel_count_ = cfg.led_count;
  if (pixel_count_ < kMinPixelCount || pixel_count_ > kMaxPixelCount) {
    pixel_count_ = kDefaultPixelCount;
  }
  strip_.updateLength(pixel_count_);
  strip_.begin();
  // keeps library brightness neutral
  strip_.setBrightness(255);
  strip_.clear();

  seedPixels(0, pixel_count_);

  memcpy(palette_mains_, cfg.led_palette, sizeof(palette_mains_));
  rebuildPalette();

  play_mode_cache_ = cfg.play_mode;
  derived_family_ = familyFor(playing_, play_mode_cache_);

  const uint32_t now = millis();
  last_tick_ms_ = now;
  last_derive_ms_ = now;
  begun_ = true;
  tick(now);

  log_->info("LED",
             "WS2812B %u px GPIO%u GRB via RMT, tick %lu ms, derive %lu ms, "
             "brightness %u",
             static_cast<unsigned>(pixel_count_),
             static_cast<unsigned>(kDataPin),
             static_cast<unsigned long>(kTickMs),
             static_cast<unsigned long>(kDeriveMs),
             static_cast<unsigned>(brightness));
  log_->info("LED",
             "per-pixel rate %.2f-%.2f, random phase and drift offset per boot; "
             "six-tone palettes for idle, normal and random",
             0.92, 1.08);
}

void LedService::loop() {
  if (!begun_) {
    return;
  }
  const uint32_t now = millis();
  if (now - last_tick_ms_ < kTickMs) {
    return;
  }
  last_tick_ms_ = now;

  // advances ack without the lock
  if (ack_active_ && enabled_ && !lockout_alarm_) {
    const uint32_t elapsed = now - ack_start_ms_;
    if (elapsed < kAckTotalMs) {
      if (elapsed < kAckGrowMs) {
        writeAckGrow(now, elapsed * 255UL / kAckGrowMs);
      } else {
        writeUniform(now, 0, 255, 0);
      }
      return;
    }
    ack_active_ = false;
    ack_last_on_ = false;
    log_->debug("LED", "acknowledgement finished after %lu ms",
                static_cast<unsigned long>(elapsed));
  }

  StateGuard guard(__FILE__, __LINE__);
  tick(now);
}

void LedService::applyPixelCount(uint8_t count) {
  if (count < kMinPixelCount) {
    count = kMinPixelCount;
  }
  if (count > kMaxPixelCount) {
    count = kMaxPixelCount;
  }
  const uint8_t previous = pixel_count_;
  if (count == previous) {
    return;
  }

  // applies the new pixel count
  const uint8_t brightness = config_->config().led_brightness;
  strip_.updateLength(kMaxPixelCount);
  strip_.begin();
  strip_.setBrightness(toByte(static_cast<float>(brightness) * 2.55f));
  strip_.clear();
  strip_.show();

  pixel_count_ = count;
  strip_.updateLength(count);
  strip_.begin();
  strip_.setBrightness(255);
  strip_.clear();
  strip_.show();

  if (count > previous) {
    seedPixels(previous, count);
  }
  memset(last_rgb_, 0, sizeof(last_rgb_));
  off_painted_ = false;
  last_on_ = false;
  log_->info("LED", "strip reinitialised to %u px (was %u), no reboot",
             static_cast<unsigned>(count), static_cast<unsigned>(previous));
}

void LedService::rebuildPalette() {
  for (uint8_t anim = 0; anim < kAnimationCount; ++anim) {
    float a[3];
    float b[3];
    unpackColor(palette_mains_[anim][0], a);
    unpackColor(palette_mains_[anim][1], b);

    // builds the palette ring
    memcpy(palette_[anim][0], a, sizeof(a));
    // widens the light tones
    float la[3];
    float lb[3];
    lightenColor(a, 0.35f, la);
    lightenColor(b, 0.35f, lb);
    mixColor(la, b, 0.25f, palette_[anim][1]);
    mixColor(lb, a, 0.25f, palette_[anim][2]);
    memcpy(palette_[anim][3], b, sizeof(b));
    darkenColor(b, 0.65f, palette_[anim][4]);
    darkenColor(a, 0.65f, palette_[anim][5]);
  }
}

void LedService::fireColor(uint8_t animation, float hue, float out[3]) const {
  // mixes the fire hues
  mixColor(palette_[animation][0], palette_[animation][3], hue, out);
}

void LedService::tick(uint32_t now) {
  // guards against low heap
  const uint32_t free_now = static_cast<uint32_t>(ESP.getFreeHeap());
  const uint32_t largest_now =
      static_cast<uint32_t>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
  if (free_now < 8192UL || largest_now < 2048UL) {
    paintBlack(now);
    ++critical_heap_skips_;
    const uint32_t stamp = millis();
    if (last_guard_log_ms_ == 0 ||
        stamp - last_guard_log_ms_ >= 30000UL) {
      last_guard_log_ms_ = stamp;
      log_->warn("LED",
                 "critical heap guard: strip black free=%lu largest=%lu "
                 "skips=%lu",
                 static_cast<unsigned long>(free_now),
                 static_cast<unsigned long>(largest_now),
                 static_cast<unsigned long>(critical_heap_skips_));
    }
    return;
  }

  CrashBreadcrumb::Guard crumb("led_tick", "led");
  ++ticks_;

  // paints black when disabled
  if (!enabled_) {
    paintBlack(now);
    return;
  }

  const DeviceConfig cfg = config_->config();
  if (cfg.led_count != pixel_count_) {
    applyPixelCount(cfg.led_count);
  }
  if (memcmp(cfg.led_palette, palette_mains_, sizeof(palette_mains_)) != 0) {
    memcpy(palette_mains_, cfg.led_palette, sizeof(palette_mains_));
    rebuildPalette();
    log_->info("LED", "palette updated: idle #%06lX/#%06lX normal "
                      "#%06lX/#%06lX random #%06lX/#%06lX",
               static_cast<unsigned long>(palette_mains_[0][0]),
               static_cast<unsigned long>(palette_mains_[0][1]),
               static_cast<unsigned long>(palette_mains_[1][0]),
               static_cast<unsigned long>(palette_mains_[1][1]),
               static_cast<unsigned long>(palette_mains_[2][0]),
               static_cast<unsigned long>(palette_mains_[2][1]));
  }

  if (now - last_derive_ms_ >= kDeriveMs) {
    last_derive_ms_ = now;
    updateDerived();
  }

  if (optimistic_active_ &&
      static_cast<int32_t>(now - optimistic_until_ms_) >= 0) {
    optimistic_active_ = false;
    log_->debug("LED", "optimistic family expired after %lu ms",
                static_cast<unsigned long>(kOptimisticMs));
  }

  // draws the lockout alarm
  if (lockout_alarm_) {
    writeLockoutAlarm(now);
    return;
  }

  if (ack_active_ && now - ack_start_ms_ >= kAckTotalMs) {
    ack_active_ = false;
    ack_last_on_ = false;
    log_->debug("LED", "acknowledgement finished after %lu ms",
                static_cast<unsigned long>(now - ack_start_ms_));
  }

  if (reject_active_ || ack_active_) {
    const uint8_t kind = reject_active_ ? 2 : 1;
    const uint32_t start = reject_active_ ? reject_start_ms_ : ack_start_ms_;
    const uint32_t elapsed = now - start;
    bool on;
    if (reject_active_) {
      on = pulseOn(elapsed);
    } else {
      // counts the ack as on
      on = elapsed < kAckTotalMs;
    }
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
      } else if (elapsed < kAckGrowMs) {
        writeAckGrow(now, elapsed * 255UL / kAckGrowMs);
      } else {
        writeUniform(now, 0, 255, 0);
      }
    } else {
      paintBlack(now);
    }
    return;
  }
  const uint8_t brightness = cfg.led_brightness;
  if (brightness == 0) {
    if (!off_painted_) {
      paintBlack(now);
      off_painted_ = true;
      log_->info("LED", "brightness 0: black painted once and held");
    }
    return;
  }
  off_painted_ = false;

  // draws seasonal patterns
  if (seasonal_ == Seasonal::Christmas) {
    writeChristmas(now, brightness);
    return;
  }
  if (seasonal_ == Seasonal::NewYear) {
    writeNewYear(now, brightness);
    return;
  }

  const uint8_t family =
      optimistic_active_ ? optimistic_family_ : derived_family_;
  if (family == kFamilyOff) {
    paintBlack(now);
    return;
  }
  writeAnimation(now, family, brightness);
}

void LedService::updateDerived() {
  const uint8_t mode = config_->config().play_mode;
  const bool mode_changed = mode != play_mode_cache_;
  play_mode_cache_ = mode;
  derived_family_ = familyFor(playing_, mode);

  if (mode_changed && optimistic_active_ && optimistic_playing_) {
    optimistic_family_ = familyFor(true, mode);
  }
}

uint8_t LedService::familyFor(bool playing, uint8_t play_mode) const {
  // picks the family from shuffle
  (void)play_mode;
  if (!playing) {
    return kFamilyIdle;
  }
  if (shuffle_state_ == 1) {
    return kFamilyRandom;
  }
  return kFamilyNormal;
}

void LedService::setShuffleState(uint8_t state) {
  StateGuard guard(__FILE__, __LINE__);
  if (state > 1 || state == shuffle_state_) {
    return;
  }
  shuffle_state_ = state;
  updateDerived();
}

void LedService::setPlaybackProgress(long progress_ms, long duration_ms,
                                     bool playing) {
  StateGuard guard(__FILE__, __LINE__);
  if (duration_ms <= 0 || progress_ms < 0) {
    progress_valid_ = false;
    return;
  }
  const uint32_t now = millis();
  const uint32_t reported = static_cast<uint32_t>(progress_ms);
  bool rebase = !progress_valid_ || !playing;
  if (!rebase) {
    int32_t elapsed = static_cast<int32_t>(now - progress_base_at_);
    if (elapsed < 0) {
      elapsed = 0;
    }
    const uint32_t extrapolated =
        progress_base_ms_ +
        (progress_playing_ ? static_cast<uint32_t>(elapsed) : 0U);
    // rebases the progress clock
    if (reported > extrapolated ||
        static_cast<int32_t>(extrapolated - reported) > 3000) {
      rebase = true;
    }
  }
  if (rebase) {
    progress_base_ms_ = reported;
    progress_base_at_ = now;
  }
  progress_duration_ms_ = static_cast<uint32_t>(duration_ms);
  progress_playing_ = playing;
  progress_valid_ = true;
  // re-arms the end poll
  if (progress_base_ms_ + 2000U < progress_duration_ms_) {
    end_poll_fired_ = false;
  }
}

// invalidates progress
void LedService::invalidateProgress() {
  StateGuard guard(__FILE__, __LINE__);
  progress_valid_ = false;
  progress_playing_ = false;
  progress_base_ms_ = 0;
  progress_duration_ms_ = 0;
  end_poll_fired_ = false;
}

bool LedService::takeEndPollRequest() {
  StateGuard guard(__FILE__, __LINE__);
  const bool due = end_poll_requested_;
  end_poll_requested_ = false;
  return due;
}

void LedService::setPlaybackPlaying(bool playing) {
  StateGuard guard(__FILE__, __LINE__);
  if (playing == playing_) {
    return;
  }
  playing_ = playing;
  updateDerived();
  // clears optimistic feedback
  if (optimistic_active_) {
    optimistic_active_ = false;
    log_->debug("LED", "real playback state changed, optimistic family cleared");
  }
}

void LedService::onOptimisticPlay(bool playing, uint8_t play_mode) {
  StateGuard guard(__FILE__, __LINE__);
  optimistic_active_ = true;
  optimistic_playing_ = playing;
  optimistic_family_ = playing ? familyFor(true, play_mode) : kFamilyIdle;
  optimistic_until_ms_ = millis() + kOptimisticMs;
  log_->debug("LED", "optimistic family %s for %lu ms",
              familyName(optimistic_family_),
              static_cast<unsigned long>(kOptimisticMs));
}

void LedService::setOptimisticFamily(uint8_t family) {
  StateGuard guard(__FILE__, __LINE__);
  if (family < kFamilyIdle || family > kFamilyRandom) {
    return;
  }
  optimistic_active_ = true;
  optimistic_playing_ = family != kFamilyIdle;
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
  ack_active_ = true;
  ack_start_ms_ = now;
  ack_last_on_ = false;
  reject_active_ = false;
  reject_last_on_ = false;
  off_painted_ = false;
  for (uint8_t i = 0; i < pixel_count_; ++i) {
    ack_start_rgb_[i][0] = last_rgb_[i][0];
    ack_start_rgb_[i][1] = last_rgb_[i][1];
    ack_start_rgb_[i][2] = last_rgb_[i][2];
  }
  resetTransitions();
  log_->info("LED",
             "acknowledgement: grow %lu ms to full green, hold %lu ms",
             static_cast<unsigned long>(kAckGrowMs),
             static_cast<unsigned long>(kAckHoldMs));
}

void LedService::reject() {
  StateGuard guard(__FILE__, __LINE__);
  const uint32_t now = millis();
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
  const bool was_active = ack_active_ || reject_active_;
  ack_active_ = false;
  reject_active_ = false;
  ack_last_on_ = false;
  reject_last_on_ = false;
  if (was_active) {
    log_->debug("LED", "tag feedback cleared");
  }
}

// draws the lockout alarm
void LedService::setLockoutAlarm(bool on) {
  StateGuard guard(__FILE__, __LINE__);
  if (lockout_alarm_ == on) {
    return;
  }
  lockout_alarm_ = on;
  off_painted_ = false;
  if (on) {
    log_->warn("LED", "lockout alarm on: police pattern at full output");
  } else {
    log_->info("LED", "lockout alarm cleared");
  }
}

void LedService::setActiveCartridge(const String& name) {
  StateGuard guard(__FILE__, __LINE__);
  active_cartridge_name_ = name;
  const String normalized = normalizeSeasonalName(name);
  christmas_normalized_ = normalized;
  newyear_normalized_ = normalized;
  christmas_variant_ = christmasVariantFor(normalized);
  newyear_variant_ = newYearVariantFor(normalized);
  Seasonal next = Seasonal::None;
  if (christmas_variant_.length() > 0) {
    next = Seasonal::Christmas;
    newyear_variant_ = "";
  } else if (newyear_variant_.length() > 0) {
    next = Seasonal::NewYear;
  } else {
    christmas_normalized_ = "";
    newyear_normalized_ = "";
  }
  if (next != seasonal_) {
    seasonal_ = next;
    if (next == Seasonal::Christmas) {
      log_->info("LED",
                 "seasonal pattern armed for cartridge '%s' (matched %s, "
                 "christmas)",
                 active_cartridge_name_.c_str(), christmas_variant_.c_str());
    } else if (next == Seasonal::NewYear) {
      log_->info("LED",
                 "seasonal pattern armed for cartridge '%s' (matched %s, "
                 "new year)",
                 active_cartridge_name_.c_str(), newyear_variant_.c_str());
    }
  }
}

void LedService::clearActiveCartridge() {
  StateGuard guard(__FILE__, __LINE__);
  if (seasonal_ != Seasonal::None) {
    log_->debug("LED", "seasonal pattern cleared");
  }
  active_cartridge_name_ = "";
  christmas_normalized_ = "";
  christmas_variant_ = "";
  newyear_normalized_ = "";
  newyear_variant_ = "";
  seasonal_ = Seasonal::None;
}

void LedService::setEnabled(bool enabled) {
  StateGuard guard(__FILE__, __LINE__);
  if (enabled == enabled_) {
    return;
  }
  enabled_ = enabled;
  if (!enabled_) {
    // paints black
    paintBlack(millis());
    log_->info("LED",
               "strip disabled at runtime; brightness %u and palette kept",
               static_cast<unsigned>(config_->config().led_brightness));
  } else {
    log_->info("LED", "strip enabled at runtime; brightness %u restored",
               static_cast<unsigned>(config_->config().led_brightness));
  }
}

void LedService::toggleEnabled() {
  StateGuard guard(__FILE__, __LINE__);
  setEnabled(!enabled_);
}

bool LedService::isEnabled() const {
  StateGuard guard(__FILE__, __LINE__);
  return enabled_;
}

uint8_t LedService::effectiveFamily() const {
  StateGuard guard(__FILE__, __LINE__);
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
  // stays solid after the pulses
  const uint32_t solid_at =
      kPulseHalfMs * 2U * static_cast<uint32_t>(kPulseCount);
  if (elapsed >= solid_at) {
    return true;
  }
  return ((elapsed / kPulseHalfMs) % 2U) == 0;
}

void LedService::writeChristmas(uint32_t now, uint8_t brightness) {
  // draws alternating red and green
  const uint8_t level =
      toByte(static_cast<float>(brightness) / 100.0f * 255.0f);
  const bool red_half = ((now / 1000U) % 2U) == 0U;
  for (uint8_t i = 0; i < pixel_count_; ++i) {
    const bool red = red_half ^ ((i & 1U) != 0U);
    const uint8_t r = red ? level : 0;
    const uint8_t g = red ? 0 : level;
    last_rgb_[i][0] = r;
    last_rgb_[i][1] = g;
    last_rgb_[i][2] = 0;
    strip_.setPixelColor(i, r, g, 0);
  }
  strip_.show();
  last_write_ms_ = now;
  last_on_ = true;
  last_seasonal_ = Seasonal::Christmas;
  last_base_ = static_cast<float>(brightness) / 100.0f;
  last_wave0_ = 0.0f;
  last_breath0_ = 0.0f;
  last_drift0_ = 0.0f;
  last_heat0_ = 0.0f;
}

void LedService::writeNewYear(uint32_t now, uint8_t brightness) {
  // draws twinkling new year lights
  const float base = static_cast<float>(brightness) / 100.0f;
  const uint8_t white = toByte(base * 0.25f * 255.0f);
  for (uint8_t i = 0; i < pixel_count_; ++i) {
    const float period = 1800.0f * rate_[i];
    float t =
        static_cast<float>(now % static_cast<uint32_t>(period)) / period +
        phase_[i] + drift_[i];
    t -= floorf(t);
    float twinkle = 0.0f;
    if (t < 0.08f) {
      twinkle = sinf(kPi * (t / 0.08f));
    }
    uint8_t r = white;
    uint8_t g = white;
    uint8_t b = white;
    if (twinkle > 0.0f) {
      const float level = base * twinkle;
      r = toByte(level * 255.0f);
      g = toByte(level * 196.0f);  // warm gold tone
      b = 0;
    }
    last_rgb_[i][0] = r;
    last_rgb_[i][1] = g;
    last_rgb_[i][2] = b;
    strip_.setPixelColor(i, r, g, b);
  }
  strip_.show();
  last_write_ms_ = now;
  last_on_ = true;
  last_seasonal_ = Seasonal::NewYear;
  last_base_ = base;
  last_wave0_ = 0.0f;
  last_breath0_ = 0.0f;
  last_drift0_ = 0.0f;
  last_heat0_ = 0.0f;
}

void LedService::writeAnimation(uint32_t now, uint8_t family,
                                uint8_t brightness) {
  if (family < kFamilyIdle || family > kFamilyRandom) {
    return;
  }
  const uint8_t animation = family - kFamilyIdle;
  const bool fire = family == kFamilyIdle;
  // scales idle fire
  const float idle_scale =
      fire ? static_cast<float>(config_->config().led_idle_brightness) / 100.0f
           : 1.0f;
  const float base =
      static_cast<float>(brightness) / 100.0f * idle_scale;
  const bool progress_bar = config_->config().led_progress_bar;

  for (uint8_t i = 0; i < pixel_count_; ++i) {
    const float period_mult = rate_[i];

    const float slow_period = (fire ? 1400.0f : 4000.0f) * period_mult;
    float breath =
        static_cast<float>(now % static_cast<uint32_t>(slow_period)) /
            slow_period +
        phase_[i];
    while (breath >= 1.0f) {
      breath -= 1.0f;
    }

    float r = 1.0f;
    float g = 1.0f;
    float b = 1.0f;
    float level = base;
    float drift_value = 0.0f;

    if (fire) {
      // flickers like a fire
      const float target = randomUnit();
      heat_[i] += (target - heat_[i]) * (0.28f + 0.10f * period_mult);
      const float ember = 0.5f + 0.5f * sinf(2.0f * kPi * breath);
      float heat = 0.16f + 0.84f * (0.68f * heat_[i] + 0.32f * ember);
      if (heat < 0.0f) {
        heat = 0.0f;
      } else if (heat > 1.0f) {
        heat = 1.0f;
      }

      const float drift_period = 5200.0f * period_mult;
      float drift_phase =
          static_cast<float>(now % static_cast<uint32_t>(drift_period)) /
              drift_period +
          drift_[i];
      while (drift_phase >= 1.0f) {
        drift_phase -= 1.0f;
      }
      drift_value = drift_phase * 6.0f;
      float color[3];
      fireColor(animation, drift_phase, color);
      r = color[0];
      g = color[1];
      b = color[2];
      level = base * (0.25f + 0.75f * heat);

      if (i == 0) {
        last_wave0_ = 0.0f;
        last_breath0_ = breath;
        last_drift0_ = drift_value;
        last_heat0_ = heat;
      }
    } else {
      const float wave = 0.85f + 0.15f * sinf(2.0f * kPi * breath);

      const float drift_period = 12000.0f * period_mult;
      float drift_phase =
          static_cast<float>(now % static_cast<uint32_t>(drift_period)) /
              drift_period +
          drift_[i];
      while (drift_phase >= 1.0f) {
        drift_phase -= 1.0f;
      }
      drift_value = drift_phase * static_cast<float>(kPaletteSize);
      int segment = static_cast<int>(drift_value);
      if (segment > kPaletteSize - 1) {
        segment = kPaletteSize - 1;
      }
      float t = drift_value - static_cast<float>(segment);
      t = t * t * (3.0f - 2.0f * t);
      const int next = (segment + 1) % kPaletteSize;
      const float* from = palette_[animation][segment];
      const float* to = palette_[animation][next];
      r = from[0] + (to[0] - from[0]) * t;
      g = from[1] + (to[1] - from[1]) * t;
      b = from[2] + (to[2] - from[2]) * t;
      // keeps the bar steady
      const bool steady_bar =
          progress_bar && progress_valid_ && progress_duration_ms_ > 0;
      level = base * (steady_bar ? 1.0f : wave);

      if (i == 0) {
        last_wave0_ = wave;
        last_breath0_ = breath;
        last_drift0_ = drift_value;
        last_heat0_ = 0.0f;
      }
    }

    float mask = 1.0f;
    if (!fire && progress_bar && progress_valid_ &&
        progress_duration_ms_ > 0) {
      int32_t elapsed = static_cast<int32_t>(now - progress_base_at_);
      if (elapsed < 0) {
        elapsed = 0;
      }
      const uint32_t position =
          progress_base_ms_ +
          (progress_playing_ ? static_cast<uint32_t>(elapsed) : 0U);
      float progress =
          static_cast<float>(position) /
          static_cast<float>(progress_duration_ms_);
      if (progress > 1.0f) {
        progress = 1.0f;
      }
      // requests an end poll
      if (progress_playing_ && !end_poll_fired_ &&
          position + 1000U >= progress_duration_ms_) {
        end_poll_fired_ = true;
        end_poll_requested_ = true;
      }
      // fills the progress buckets
      if (i > 0) {
        const float bucket = 1.0f / static_cast<float>(pixel_count_);
        const float start = static_cast<float>(i) * bucket;
        if (progress <= start) {
          mask = 0.0f;
        } else if (progress >= start + bucket) {
          mask = 1.0f;
        } else {
          mask = (progress - start) / bucket;
        }
      }
    }
    const uint8_t r8 = toByte(r * level * mask * 255.0f);
    const uint8_t g8 = toByte(g * level * mask * 255.0f);
    const uint8_t b8 = toByte(b * level * mask * 255.0f);

    last_rgb_[i][0] = r8;
    last_rgb_[i][1] = g8;
    last_rgb_[i][2] = b8;
    strip_.setPixelColor(i, r8, g8, b8);
  }

  strip_.show();
  last_write_ms_ = now;
  last_on_ = true;
  last_family_ = family;
  last_base_ = base;
  last_seasonal_ = Seasonal::None;
}

void LedService::writeUniform(uint32_t now, uint8_t r, uint8_t g, uint8_t b) {
  for (uint8_t i = 0; i < pixel_count_; ++i) {
    last_rgb_[i][0] = r;
    last_rgb_[i][1] = g;
    last_rgb_[i][2] = b;
    strip_.setPixelColor(i, r, g, b);
  }
  strip_.show();
  last_write_ms_ = now;
  last_on_ = true;
  last_seasonal_ = Seasonal::None;
}

void LedService::writeAckGrow(uint32_t now, uint32_t step) {
  const uint32_t inv = 255UL - step;
  for (uint8_t i = 0; i < pixel_count_; ++i) {
    const uint8_t sr = ack_start_rgb_[i][0];
    const uint8_t sg = ack_start_rgb_[i][1];
    const uint8_t sb = ack_start_rgb_[i][2];
    const uint8_t r = static_cast<uint8_t>(sr * inv / 255UL);
    const uint8_t g = static_cast<uint8_t>(sg + (255U - sg) * step / 255UL);
    const uint8_t b = static_cast<uint8_t>(sb * inv / 255UL);
    last_rgb_[i][0] = r;
    last_rgb_[i][1] = g;
    last_rgb_[i][2] = b;
    strip_.setPixelColor(i, r, g, b);
  }
  strip_.show();
  last_write_ms_ = now;
  last_on_ = true;
  last_seasonal_ = Seasonal::None;
}

void LedService::writeLockoutAlarm(uint32_t now) {
  // alternates red and blue
  if (pixel_count_ <= 1) {
    const bool red = (now % 1000UL) < 500UL;
    const uint8_t r = red ? 255 : 0;
    const uint8_t b = red ? 0 : 255;
    last_rgb_[0][0] = r;
    last_rgb_[0][1] = 0;
    last_rgb_[0][2] = b;
    strip_.setPixelColor(0, r, 0, b);
    strip_.show();
    last_write_ms_ = now;
    last_on_ = true;
    last_family_ = kFamilyOff;
    last_seasonal_ = Seasonal::None;
    return;
  }

  // computes the alarm wave
  const float span = static_cast<float>(pixel_count_ - 1);
  const float phase = static_cast<float>(now % 1000UL) / 1000.0f;
  const float p =
      phase < 0.5f ? phase * 2.0f : (1.0f - phase) * 2.0f;
  const float red_pos = p * span;
  const float blue_pos = (1.0f - p) * span;
  const float red_dir = phase < 0.5f ? 1.0f : -1.0f;
  const float blue_dir = -red_dir;

  // scales the alarm trail
  float trail = span * 0.22f;
  if (trail < 1.5f) {
    trail = 1.5f;
  }
  float core = trail * 0.30f;
  if (core < 0.45f) {
    core = 0.45f;
  }
  const float trail_span = trail - core;

  for (uint8_t i = 0; i < pixel_count_; ++i) {
    const float x = static_cast<float>(i);
    const float rd = x - red_pos;
    const float bd = x - blue_pos;
    const float rdist = fabsf(rd);
    const float bdist = fabsf(bd);
    float ri = 0.0f;
    float bi = 0.0f;
    if (rdist <= core) {
      ri = 1.0f;
    } else if ((rd * red_dir) < 0.0f && rdist <= trail) {
      ri = 1.0f - (rdist - core) / trail_span;
    }
    if (bdist <= core) {
      bi = 1.0f;
    } else if ((bd * blue_dir) < 0.0f && bdist <= trail) {
      bi = 1.0f - (bdist - core) / trail_span;
    }
    if (ri < 0.0f) {
      ri = 0.0f;
    }
    if (bi < 0.0f) {
      bi = 0.0f;
    }
    const uint8_t r = static_cast<uint8_t>(ri >= 1.0f ? 255 : ri * 255.0f);
    const uint8_t b = static_cast<uint8_t>(bi >= 1.0f ? 255 : bi * 255.0f);
    // mixes the crossing colours
    const uint8_t g = r < b ? r : b;
    last_rgb_[i][0] = r;
    last_rgb_[i][1] = g;
    last_rgb_[i][2] = b;
    strip_.setPixelColor(i, r, g, b);
  }
  strip_.show();
  last_write_ms_ = now;
  last_on_ = true;
  last_family_ = kFamilyOff;
  last_seasonal_ = Seasonal::None;
}

void LedService::paintBlack(uint32_t now) {
  for (uint8_t i = 0; i < pixel_count_; ++i) {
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
  last_heat0_ = 0.0f;
  last_seasonal_ = Seasonal::None;
}

void LedService::resetTransitions() {
  transition_count_ = 0;
  transition_next_ = 0;
}

void LedService::recordTransition(uint8_t kind, bool on, uint32_t elapsed) {
  Transition entry;
  entry.elapsed_ms = elapsed;
  entry.kind = kind;
  entry.on = on;
  if (transition_count_ < kMaxTransitions) {
    transitions_[transition_count_] = entry;
    ++transition_count_;
  } else {
    transitions_[transition_next_] = entry;
    transition_next_ = (transition_next_ + 1) % kMaxTransitions;
  }
}

void LedService::logTransition(uint8_t kind, bool on,
                               uint32_t elapsed) const {
  const char* name = kind == 2 ? "reject" : "ack";
  const uint32_t solid_at =
      kPulseHalfMs * 2U * static_cast<uint32_t>(kPulseCount);
  if (on && elapsed >= solid_at) {
    log_->debug("LED", "%s solid %s at %lu ms", name,
               kind == 2 ? "red" : "green",
               static_cast<unsigned long>(elapsed));
  } else {
    log_->debug("LED", "%s %s at %lu ms", name, on ? "on" : "off",
               static_cast<unsigned long>(elapsed));
  }
}

String LedService::statusJson() const {
  StateGuard guard(__FILE__, __LINE__);
  const uint8_t family = effectiveFamily();
  String out;
  out.reserve(320);
  out += "{\"family\":";
  out += static_cast<unsigned>(family);
  out += ",\"family_name\":\"";
  out += familyName(family);
  out += "\",\"derived_family\":";
  out += static_cast<unsigned>(derived_family_);
  out += ",\"brightness\":";
  out += static_cast<unsigned>(config_->config().led_brightness);
  out += ",\"enabled\":";
  out += enabled_ ? "true" : "false";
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
  out += ",\"lockout_alarm\":";
  out += lockout_alarm_ ? "true" : "false";
  out += ",\"critical_heap_skips\":";
  out += static_cast<unsigned long>(critical_heap_skips_);
  out += ",\"off\":";
  out += off_painted_ ? "true" : "false";
  out += ",\"pixels\":";
  out += static_cast<unsigned>(pixel_count_);
  out += '}';
  return out;
}

String LedService::debugJson() const {
  StateGuard guard(__FILE__, __LINE__);
  const uint32_t now = millis();
  const uint8_t family = effectiveFamily();
  const uint8_t brightness = config_->config().led_brightness;
  const uint32_t ack_elapsed =
      ack_active_ ? now - ack_start_ms_ : 0;
  const uint32_t reject_elapsed =
      reject_active_ ? now - reject_start_ms_ : 0;

  String out;
  out.reserve(6144);
  out += "{\"pixels\":";
  out += static_cast<unsigned>(pixel_count_);
  out += ",\"count\":";
  out += static_cast<unsigned>(pixel_count_);
  out += ",\"enabled\":";
  out += enabled_ ? "true" : "false";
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
  out += ",\"lockout_alarm\":";
  out += lockout_alarm_ ? "true" : "false";
  out += ",\"critical_heap_skips\":";
  out += static_cast<unsigned long>(critical_heap_skips_);

  out += ",\"palette\":{";
  for (uint8_t anim = 0; anim < kAnimationCount; ++anim) {
    if (anim != 0) {
      out += ',';
    }
    out += '"';
    out += animationName(anim);
    out += "\":{\"mains\":[";
    appendColorHex(out, palette_mains_[anim][0]);
    out += ',';
    appendColorHex(out, palette_mains_[anim][1]);
    out += "],\"colors\":[";
    for (uint8_t tone = 0; tone < kPaletteSize; ++tone) {
      if (tone != 0) {
        out += ',';
      }
      appendColorHex(out, palette_[anim][tone]);
    }
    out += "]}";
  }
  out += '}';

  out += ",\"christmas\":{\"active\":";
  out += seasonal_ == Seasonal::Christmas ? "true" : "false";
  out += ",\"name\":\"";
  appendEscaped(out, active_cartridge_name_);
  out += "\",\"normalized\":\"";
  appendEscaped(out, christmas_normalized_);
  out += "\",\"matched\":\"";
  appendEscaped(out, christmas_variant_);
  out += "\"},\"new_year\":{\"active\":";
  out += seasonal_ == Seasonal::NewYear ? "true" : "false";
  out += ",\"name\":\"";
  appendEscaped(out, active_cartridge_name_);
  out += "\",\"normalized\":\"";
  appendEscaped(out, newyear_normalized_);
  out += "\",\"matched\":\"";
  appendEscaped(out, newyear_variant_);
  out += "\"}";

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

  out += ",\"ack\":{\"active\":";
  out += ack_active_ ? "true" : "false";
  out += ",\"elapsed_ms\":";
  out += static_cast<unsigned long>(ack_elapsed);
  out += ",\"on\":";
  out += ack_active_ && ack_elapsed < kAckTotalMs ? "true" : "false";
  out += ",\"end_at_ms\":";
  out += static_cast<unsigned long>(kAckTotalMs);
  out += '}';

  out += ",\"reject\":{\"active\":";
  out += reject_active_ ? "true" : "false";
  out += ",\"elapsed_ms\":";
  out += static_cast<unsigned long>(reject_elapsed);
  out += ",\"on\":";
  out += reject_active_ && pulseOn(reject_elapsed) ? "true" : "false";
  out += ",\"solid_at_ms\":";
  out += static_cast<unsigned long>(kPulseHalfMs * 2U * kPulseCount);
  out += '}';

  out += ",\"animation\":{\"family\":";
  out += static_cast<unsigned>(last_family_);
  out += ",\"family_name\":\"";
  out += familyName(last_family_);
  out += "\",\"base\":";
  appendFixed(out, last_base_, 3);
  out += ",\"christmas\":";
  out += last_seasonal_ == Seasonal::Christmas ? "true" : "false";
  out += ",\"new_year\":";
  out += last_seasonal_ == Seasonal::NewYear ? "true" : "false";
  out += ",\"wave_p0\":";
  appendFixed(out, last_wave0_, 4);
  out += ",\"breath_p0\":";
  appendFixed(out, last_breath0_, 4);
  out += ",\"drift_p0\":";
  appendFixed(out, last_drift0_, 4);
  out += ",\"heat_p0\":";
  appendFixed(out, last_heat0_, 4);
  out += ",\"rate\":[";
  for (uint8_t i = 0; i < pixel_count_; ++i) {
    if (i != 0) {
      out += ',';
    }
    appendFixed(out, rate_[i], 4);
  }
  out += "],\"phase\":[";
  for (uint8_t i = 0; i < pixel_count_; ++i) {
    if (i != 0) {
      out += ',';
    }
    appendFixed(out, phase_[i], 4);
  }
  out += "],\"drift\":[";
  for (uint8_t i = 0; i < pixel_count_; ++i) {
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

  out += ",\"buffer\":[";
  for (uint8_t i = 0; i < pixel_count_; ++i) {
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

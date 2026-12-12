#pragma once

#include <Arduino.h>

#include "ws2812_bitbang.h"

class ConfigStore;
class LogService;

class LedService {
 public:
  static constexpr uint8_t kMinPixelCount = 1;
  static constexpr uint8_t kMaxPixelCount = 64;
  static constexpr uint8_t kDefaultPixelCount = 26;
  static constexpr uint8_t kDataPin = 21;
  static constexpr uint32_t kTickMs = 10;
  static constexpr uint32_t kDeriveMs = 100;
  static constexpr uint32_t kOptimisticMs = 5000;
  static constexpr uint32_t kPulseHalfMs = 250;
  static constexpr uint8_t kPulseCount = 3;
  // ack animation timing
  static constexpr uint32_t kAckGrowMs = 800;
  static constexpr uint32_t kAckHoldMs = 400;
  static constexpr uint32_t kAckTotalMs = kAckGrowMs + kAckHoldMs;

  enum Family : uint8_t {
    kFamilyOff = 0,
    kFamilyIdle = 1,
    kFamilyNormal = 2,
    kFamilyRandom = 3,
  };

  // animation families
  static constexpr uint8_t kAnimationCount = 3;
  // palette tones per animation
  static constexpr uint8_t kPaletteSize = 6;

  void begin(LogService& log, ConfigStore& config);
  void loop();

  void setPlaybackPlaying(bool playing);
  // sets shuffle mode
  void setShuffleState(uint8_t state);
  void setPlaybackProgress(long progress_ms, long duration_ms, bool playing);
  // invalidates progress clock
  void invalidateProgress();
  // takes end-poll request
  bool takeEndPollRequest();

  // starts optimistic feedback
  void onOptimisticPlay(bool playing, uint8_t play_mode);
  void setOptimisticFamily(uint8_t family);
  void clearOptimistic();

  void acknowledge();
  void reject();
  void clearTagFeedback();

  // sets the lockout alarm
  void setLockoutAlarm(bool on);
  bool lockoutAlarm() const { return lockout_alarm_; }

  // sets the active cartridge
  void setActiveCartridge(const String& name);
  void clearActiveCartridge();

  // enables the strip
  void setEnabled(bool enabled);
  void toggleEnabled();
  bool isEnabled() const;

  bool ackActive() const { return ack_active_; }
  bool rejectActive() const { return reject_active_; }
  uint8_t effectiveFamily() const;

  String debugJson() const;
  String statusJson() const;

 private:
  static constexpr uint8_t kMaxTransitions = 16;

  struct Transition {
    uint32_t elapsed_ms = 0;
    uint8_t kind = 0;
    bool on = false;
  };

  void tick(uint32_t now);
  void updateDerived();
  uint8_t familyFor(bool playing, uint8_t play_mode) const;
  void writeAnimation(uint32_t now, uint8_t family, uint8_t brightness);
  void writeLockoutAlarm(uint32_t now);
  void writeChristmas(uint32_t now, uint8_t brightness);
  void writeNewYear(uint32_t now, uint8_t brightness);
  void writeUniform(uint32_t now, uint8_t r, uint8_t g, uint8_t b);
  void writeAckGrow(uint32_t now, uint32_t step);
  void paintBlack(uint32_t now);
  void resetTransitions();
  void recordTransition(uint8_t kind, bool on, uint32_t elapsed);
  void logTransition(uint8_t kind, bool on, uint32_t elapsed) const;
  bool pulseOn(uint32_t elapsed) const;
  bool optimisticValid() const;
  static const char* familyName(uint8_t family);
  static const char* animationName(uint8_t animation);
  static float randomUnit();

  void applyPixelCount(uint8_t count);
  void seedPixels(uint8_t from, uint8_t to);
  void rebuildPalette();
  void fireColor(uint8_t animation, float hue, float out[3]) const;

  LogService* log_ = nullptr;
  ConfigStore* config_ = nullptr;
  // led strip driver
  Ws2812Strip strip_{kMaxPixelCount, kDataPin};

  bool begun_ = false;
  uint32_t last_tick_ms_ = 0;
  uint32_t last_derive_ms_ = 0;
  uint32_t ticks_ = 0;

  uint8_t pixel_count_ = kDefaultPixelCount;
  uint32_t palette_mains_[kAnimationCount][2] = {
      {0xFF2A00u, 0xFFB000u},
      {0x00FFFFu, 0x00BEFFu},
      {0xFF00AEu, 0x00FF04u},
  };
  // derived palettes
  float palette_[kAnimationCount][kPaletteSize][3] = {};

  bool playing_ = false;
  uint8_t shuffle_state_ = 0;
  // progress clock state
  bool progress_valid_ = false;
  bool progress_playing_ = false;
  uint32_t progress_base_ms_ = 0;
  uint32_t progress_base_at_ = 0;
  uint32_t progress_duration_ms_ = 0;
  bool end_poll_requested_ = false;
  bool end_poll_fired_ = false;
  uint8_t play_mode_cache_ = 0;
  uint8_t derived_family_ = kFamilyIdle;

  // strip enabled flag
  bool enabled_ = true;

  bool optimistic_active_ = false;
  bool optimistic_playing_ = false;
  uint8_t optimistic_family_ = kFamilyIdle;
  uint32_t optimistic_until_ms_ = 0;

  bool ack_active_ = false;
  uint32_t ack_start_ms_ = 0;
  bool ack_last_on_ = false;
  uint8_t ack_start_rgb_[kMaxPixelCount][3] = {{0}};
  bool reject_active_ = false;
  uint32_t reject_start_ms_ = 0;
  bool reject_last_on_ = false;

  bool lockout_alarm_ = false;

  uint32_t critical_heap_skips_ = 0;
  uint32_t last_guard_log_ms_ = 0;

  // seasonal pattern state
  enum class Seasonal : uint8_t {
    None = 0,
    Christmas,
    NewYear,
  };
  Seasonal seasonal_ = Seasonal::None;
  String active_cartridge_name_;
  String christmas_normalized_;
  String christmas_variant_;
  String newyear_normalized_;
  String newyear_variant_;
  Seasonal last_seasonal_ = Seasonal::None;

  bool off_painted_ = false;

  float rate_[kMaxPixelCount] = {0};
  float phase_[kMaxPixelCount] = {0};
  float drift_[kMaxPixelCount] = {0};
  float heat_[kMaxPixelCount] = {0};

  uint8_t last_rgb_[kMaxPixelCount][3] = {{0}};
  uint32_t last_write_ms_ = 0;
  bool last_on_ = false;
  uint8_t last_family_ = kFamilyOff;
  float last_base_ = 0.0f;
  float last_wave0_ = 0.0f;
  float last_breath0_ = 0.0f;
  float last_drift0_ = 0.0f;
  float last_heat0_ = 0.0f;

  Transition transitions_[kMaxTransitions];
  uint8_t transition_count_ = 0;
  uint8_t transition_next_ = 0;
};

#pragma once

#include <Adafruit_NeoPixel.h>
#include <Arduino.h>

class ConfigStore;
class LogService;

// led animation service with a configurable pixel count and per-animation
// palettes
class LedService {
 public:
  // strip limits and timing defaults
  static constexpr uint8_t kMinPixelCount = 1;
  static constexpr uint8_t kMaxPixelCount = 64;
  static constexpr uint8_t kDefaultPixelCount = 26;
  static constexpr uint8_t kDataPin = 21;
  static constexpr uint32_t kTickMs = 10;
  static constexpr uint32_t kDeriveMs = 100;
  static constexpr uint32_t kOptimisticMs = 5000;
  static constexpr uint32_t kPulseHalfMs = 250;
  static constexpr uint8_t kPulseCount = 3;
  // green config-tag acknowledgement: two short blinks
  static constexpr uint32_t kAckOnMs = 100;
  static constexpr uint32_t kAckOffMs = 35;
  static constexpr uint8_t kAckBlinks = 2;

  // animations shown on the strip
  enum Family : uint8_t {
    kFamilyOff = 0,
    kFamilyIdle = 1,
    kFamilyNormal = 2,
    kFamilyRandom = 3,
    kFamilyEnhanced = 4,
  };

  // number of palette animations, in family order Idle..Enhanced
  static constexpr uint8_t kAnimationCount = 4;
  // six derived tones per animation: A, A light, B light, B, B dark, A dark
  static constexpr uint8_t kPaletteSize = 6;

  void begin(LogService& log, ConfigStore& config);
  void loop();

  // follow real playback state
  void setPlaybackPlaying(bool playing);
  // 0 = off, 1 = normal shuffle, 2 = smart/enhanced shuffle
  void setShuffleState(uint8_t state);
  // song progress for the playback progress filter
  void setPlaybackProgress(long progress_ms, long duration_ms, bool playing);
  // drop the local progress clock while a skip waits for the immediate poll
  void invalidateProgress();
  // true once when the song is about to end, so playback can poll early
  bool takeEndPollRequest();

  // show an expected family before playback confirms
  void onOptimisticPlay(bool playing, uint8_t play_mode);
  void setOptimisticFamily(uint8_t family);
  void clearOptimistic();

  void acknowledge();
  void reject();
  void clearTagFeedback();

  // red/blue police alarm shown while the reader is locked out
  void setLockoutAlarm(bool on);
  bool lockoutAlarm() const { return lockout_alarm_; }

  // hidden seasonal pattern driven by the active cartridge name
  void setActiveCartridge(const String& name);
  void clearActiveCartridge();

  // runtime strip enable, independent of the stored brightness
  void setEnabled(bool enabled);
  void toggleEnabled();
  bool isEnabled() const;

  bool ackActive() const { return ack_active_; }
  bool rejectActive() const { return reject_active_; }
  uint8_t effectiveFamily() const;

  // diagnostic responses
  String debugJson() const;
  String statusJson() const;

 private:
  // transition log size
  static constexpr uint8_t kMaxTransitions = 16;

  // one recorded pulse edge
  struct Transition {
    uint32_t elapsed_ms = 0;
    uint8_t kind = 0;
    bool on = false;
  };

  // animation internals
  void tick(uint32_t now);
  void updateDerived();
  uint8_t familyFor(bool playing, uint8_t play_mode) const;
  void writeAnimation(uint32_t now, uint8_t family, uint8_t brightness);
  void writeLockoutAlarm(uint32_t now);
  void writeChristmas(uint32_t now, uint8_t brightness);
  void writeNewYear(uint32_t now, uint8_t brightness);
  void writeUniform(uint32_t now, uint8_t r, uint8_t g, uint8_t b);
  void paintBlack(uint32_t now);
  void resetTransitions();
  void recordTransition(uint8_t kind, bool on, uint32_t elapsed);
  void logTransition(uint8_t kind, bool on, uint32_t elapsed) const;
  bool pulseOn(uint32_t elapsed) const;
  bool optimisticValid() const;
  static const char* familyName(uint8_t family);
  static const char* animationName(uint8_t animation);
  static float randomUnit();

  // strip sizing and palette rebuild
  void applyPixelCount(uint8_t count);
  void seedPixels(uint8_t from, uint8_t to);
  void rebuildPalette();
  void fireColor(uint8_t animation, float hue, float out[3]) const;

  // service dependencies
  LogService* log_ = nullptr;
  ConfigStore* config_ = nullptr;
  // strip backing the animation; the buffer is resized to the live count
  Adafruit_NeoPixel strip_{kMaxPixelCount, kDataPin, NEO_GRB + NEO_KHZ800};

  // task timing and tick state
  bool begun_ = false;
  uint32_t last_tick_ms_ = 0;
  uint32_t last_derive_ms_ = 0;
  uint32_t ticks_ = 0;

  // live pixel count and the mains the palette was built from
  uint8_t pixel_count_ = kDefaultPixelCount;
  uint32_t palette_mains_[kAnimationCount][2] = {
      {0xFF2A00u, 0xFFB000u},
      {0x00FFFFu, 0x00BEFFu},
      {0x8000FFu, 0xAA00DCu},
      {0x0000FFu, 0x005AFFu},
  };
  // derived six-colour palette per animation, normalised 0..1
  float palette_[kAnimationCount][kPaletteSize][3] = {};

  // playback state and derived family
  bool playing_ = false;
  uint8_t shuffle_state_ = 0;
  // local clock for the song progress bar; rebased on every player poll
  bool progress_valid_ = false;
  bool progress_playing_ = false;
  uint32_t progress_base_ms_ = 0;
  uint32_t progress_base_at_ = 0;
  uint32_t progress_duration_ms_ = 0;
  bool end_poll_requested_ = false;
  bool end_poll_fired_ = false;
  uint8_t play_mode_cache_ = 0;
  uint8_t derived_family_ = kFamilyIdle;

  // runtime strip enable; never persisted
  bool enabled_ = true;

  // temporary family shown before playback confirms
  bool optimistic_active_ = false;
  bool optimistic_playing_ = false;
  uint8_t optimistic_family_ = kFamilyIdle;
  uint32_t optimistic_until_ms_ = 0;

  // tag feedback pulse state
  bool ack_active_ = false;
  uint32_t ack_start_ms_ = 0;
  bool ack_last_on_ = false;
  bool reject_active_ = false;
  uint32_t reject_start_ms_ = 0;
  bool reject_last_on_ = false;

  // reader lockout police alarm override
  bool lockout_alarm_ = false;

  // critical-heap guard evidence
  uint32_t critical_heap_skips_ = 0;
  uint32_t last_guard_log_ms_ = 0;

  // hidden seasonal pattern driven by the active cartridge name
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

  // black frame already painted
  bool off_painted_ = false;

  // per-pixel animation parameters
  float rate_[kMaxPixelCount] = {0};
  float phase_[kMaxPixelCount] = {0};
  float drift_[kMaxPixelCount] = {0};
  float heat_[kMaxPixelCount] = {0};

  // last painted frame for diagnostics
  uint8_t last_rgb_[kMaxPixelCount][3] = {{0}};
  uint32_t last_write_ms_ = 0;
  bool last_on_ = false;
  uint8_t last_family_ = kFamilyOff;
  float last_base_ = 0.0f;
  float last_wave0_ = 0.0f;
  float last_breath0_ = 0.0f;
  float last_drift0_ = 0.0f;
  float last_heat0_ = 0.0f;

  // recent pulse edges for diagnostics
  Transition transitions_[kMaxTransitions];
  uint8_t transition_count_ = 0;
  uint8_t transition_next_ = 0;
};

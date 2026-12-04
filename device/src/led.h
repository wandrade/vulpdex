#pragma once

#include <Adafruit_NeoPixel.h>
#include <Arduino.h>

class ConfigStore;
class LogService;

// Phase 6: addressable status strip (plan features 74-77 and 5.2).
//
// Fifteen WS2812B pixels on GPIO21 (plan 1.5), GRB, driven through
// Adafruit_NeoPixel's ESP32 RMT backend. The service owns the strip: the
// brightness setting is the only exposed control, as in the reference.
//
// Every pixel runs the same palette, breathing and drift on its own time base.
// The rate stays inside 0.92-1.08 so the strip reads as one installation, while
// phase and drift offset are randomised per boot so adjacent pixels visibly
// differ. White breathes without drifting.
//
// Acknowledgement (green) and rejection (red) are uniform across every pixel,
// run at full level even at brightness 0, and are three 250 ms on / 250 ms off
// pulses followed by solid until cleared. Red is checked before green. This
// deviates from feature 77's single pulse per the owner's instruction.
class LedService {
 public:
  static constexpr uint8_t kPixelCount = 15;
  static constexpr uint8_t kDataPin = 21;
  static constexpr uint32_t kTickMs = 50;
  static constexpr uint32_t kDeriveMs = 100;
  static constexpr uint32_t kOptimisticMs = 5000;
  static constexpr uint32_t kPulseHalfMs = 250;
  static constexpr uint8_t kPulseCount = 3;

  // Colour family numbering matches the reference. Off is 0.
  enum Family : uint8_t {
    kFamilyOff = 0,
    kFamilyCyan = 1,
    kFamilyPurple = 2,
    kFamilyBlue = 3,
    kFamilyWhite = 4,
  };

  void begin(LogService& log, ConfigStore& config);
  void loop();

  // Real playback feedback (Phase 7/8). A change wins over the optimistic
  // family, exactly like the reference's derived recompute.
  void setPlaybackPlaying(bool playing);
  bool playbackPlaying() const { return playing_; }

  // Play tap feedback from Phase 5. The optimistic family follows the tap's
  // result: playing shows the current play-mode family, pausing shows idle
  // white. It expires after 5 s or when setPlaybackPlaying() changes.
  void onOptimisticPlay(bool playing, uint8_t play_mode);
  void setOptimisticFamily(uint8_t family);
  void clearOptimistic();

  // Tag feedback hooks for Phase 8 and the debug endpoint. Both patterns are
  // three 250 ms on / 250 ms off pulses, then solid until cleared. Calling one
  // clears the other, and the tick checks reject first.
  void acknowledge();
  void reject();
  void clearTagFeedback();

  bool ackActive() const { return ack_active_; }
  bool rejectActive() const { return reject_active_; }
  uint8_t effectiveFamily() const;

  // Debug mirrors. Pixels are logical RGB tuples, not GRB wire order.
  String debugJson() const;
  String statusJson() const;

 private:
  static constexpr uint8_t kMaxTransitions = 16;

  struct Transition {
    uint32_t elapsed_ms = 0;
    uint8_t kind = 0;  // 1 acknowledgement, 2 rejection
    bool on = false;
  };

  void tick(uint32_t now);
  void updateDerived(uint32_t now);
  uint8_t familyFor(bool playing, uint8_t play_mode) const;
  void writeAnimation(uint32_t now, uint8_t family, uint8_t brightness);
  void writeUniform(uint32_t now, uint8_t r, uint8_t g, uint8_t b);
  void paintBlack(uint32_t now);
  void resetTransitions();
  void recordTransition(uint8_t kind, bool on, uint32_t elapsed);
  void logTransition(uint8_t kind, bool on, uint32_t elapsed) const;
  bool pulseOn(uint32_t elapsed) const;
  bool optimisticValid() const;
  static const char* familyName(uint8_t family);
  static float randomUnit();

  LogService* log_ = nullptr;
  ConfigStore* config_ = nullptr;
  Adafruit_NeoPixel strip_{kPixelCount, kDataPin, NEO_GRB + NEO_KHZ800};

  bool begun_ = false;
  uint32_t last_tick_ms_ = 0;
  uint32_t last_derive_ms_ = 0;
  uint32_t ticks_ = 0;

  bool playing_ = false;
  uint8_t play_mode_cache_ = 0;
  uint8_t derived_family_ = kFamilyWhite;

  bool optimistic_active_ = false;
  bool optimistic_playing_ = false;
  uint8_t optimistic_family_ = kFamilyWhite;
  uint32_t optimistic_until_ms_ = 0;

  bool ack_active_ = false;
  uint32_t ack_start_ms_ = 0;
  bool ack_last_on_ = false;
  bool reject_active_ = false;
  uint32_t reject_start_ms_ = 0;
  bool reject_last_on_ = false;

  bool off_painted_ = false;
  uint8_t brightness_ = 100;

  // Per-boot, per-pixel randomisation. Rate 0.92-1.08, phase and drift 0-1.
  float rate_[kPixelCount] = {0};
  float phase_[kPixelCount] = {0};
  float drift_[kPixelCount] = {0};

  // Last frame diagnostics.
  uint8_t last_rgb_[kPixelCount][3] = {{0}};
  uint32_t last_write_ms_ = 0;
  bool last_on_ = false;
  uint8_t last_family_ = kFamilyOff;
  float last_base_ = 0.0f;
  float last_wave0_ = 0.0f;
  float last_breath0_ = 0.0f;
  float last_drift0_ = 0.0f;

  Transition transitions_[kMaxTransitions];
  uint8_t transition_count_ = 0;
  uint8_t transition_next_ = 0;
};

#pragma once

#include <Adafruit_NeoPixel.h>
#include <Arduino.h>

class ConfigStore;
class LogService;
















// led animation service for the fifteen pixel strip
class LedService {
 public:
  // strip size and timing defaults
  static constexpr uint8_t kPixelCount = 15;
  static constexpr uint8_t kDataPin = 21;
  static constexpr uint32_t kTickMs = 50;
  static constexpr uint32_t kDeriveMs = 100;
  static constexpr uint32_t kOptimisticMs = 5000;
  static constexpr uint32_t kPulseHalfMs = 250;
  static constexpr uint8_t kPulseCount = 3;

  
  // colour families shown on the strip
  enum Family : uint8_t {
    kFamilyOff = 0,
    kFamilyCyan = 1,
    kFamilyPurple = 2,
    kFamilyBlue = 3,
    kFamilyWhite = 4,
  };

  // start and drive the service
  void begin(LogService& log, ConfigStore& config);
  void loop();

  
  
  // follow real playback state
  void setPlaybackPlaying(bool playing);

  
  
  
  // show an expected family before playback confirms
  void onOptimisticPlay(bool playing, uint8_t play_mode);
  void setOptimisticFamily(uint8_t family);
  void clearOptimistic();

  
  
  
  // run tag acknowledgement and rejection pulses
  void acknowledge();
  void reject();
  void clearTagFeedback();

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
  void writeUniform(uint32_t now, uint8_t r, uint8_t g, uint8_t b);
  void paintBlack(uint32_t now);
  void resetTransitions();
  void recordTransition(uint8_t kind, bool on, uint32_t elapsed);
  void logTransition(uint8_t kind, bool on, uint32_t elapsed) const;
  bool pulseOn(uint32_t elapsed) const;
  bool optimisticValid() const;
  static const char* familyName(uint8_t family);
  static float randomUnit();

  // service dependencies
  LogService* log_ = nullptr;
  ConfigStore* config_ = nullptr;
  // strip backing the animation
  Adafruit_NeoPixel strip_{kPixelCount, kDataPin, NEO_GRB + NEO_KHZ800};

  // task timing and tick state
  bool begun_ = false;
  uint32_t last_tick_ms_ = 0;
  uint32_t last_derive_ms_ = 0;
  uint32_t ticks_ = 0;

  // playback state and derived family
  bool playing_ = false;
  uint8_t play_mode_cache_ = 0;
  uint8_t derived_family_ = kFamilyWhite;

  // temporary family shown before playback confirms
  bool optimistic_active_ = false;
  bool optimistic_playing_ = false;
  uint8_t optimistic_family_ = kFamilyWhite;
  uint32_t optimistic_until_ms_ = 0;

  // tag feedback pulse state
  bool ack_active_ = false;
  uint32_t ack_start_ms_ = 0;
  bool ack_last_on_ = false;
  bool reject_active_ = false;
  uint32_t reject_start_ms_ = 0;
  bool reject_last_on_ = false;

  // black frame already painted
  bool off_painted_ = false;

  
  // per-pixel animation parameters
  float rate_[kPixelCount] = {0};
  float phase_[kPixelCount] = {0};
  float drift_[kPixelCount] = {0};

  
  // last painted frame for diagnostics
  uint8_t last_rgb_[kPixelCount][3] = {{0}};
  uint32_t last_write_ms_ = 0;
  bool last_on_ = false;
  uint8_t last_family_ = kFamilyOff;
  float last_base_ = 0.0f;
  float last_wave0_ = 0.0f;
  float last_breath0_ = 0.0f;
  float last_drift0_ = 0.0f;

  // recent pulse edges for diagnostics
  Transition transitions_[kMaxTransitions];
  uint8_t transition_count_ = 0;
  uint8_t transition_next_ = 0;
};

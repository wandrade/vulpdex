#pragma once

#include <Arduino.h>

class LogService;
class ConfigStore;
class DisplayService;
class LedService;
class Registries;
class NotificationService;

















enum class ButtonId : uint8_t {
  Play = 0,
  Backward = 1,
  Forward = 2,
  Random = 3,
  Repeat = 4,
  Count = 5,
};

const char* buttonName(ButtonId button);
bool buttonFromName(const String& name, ButtonId& out);





// playback command interface used by the buttons
class PlaybackCommandSink {
 public:
  virtual ~PlaybackCommandSink() {}
  virtual bool hasTarget() const = 0;
  virtual String targetName() const = 0;
  virtual bool playPause(bool playing) = 0;
  virtual bool next() = 0;
  virtual bool previous() = 0;
  virtual bool volumeStep(float delta) = 0;

  // real playback label used when an optimistic window expires
  virtual String playbackStateLabel() const { return "stopped"; }
};








// handler that owns the play and stop action
class PlayStopHandler {
 public:
  virtual ~PlayStopHandler() {}
  
  
  virtual bool playStop(String& message, bool& playing) = 0;
};

// debounces buttons, resolves taps and holds and drives menus
class ButtonService {
 public:
  
  // timing and step sizes for debounce, holds and ramps
  static constexpr uint32_t kDebounceMs = 30;
  static constexpr uint32_t kHoldMs = 600;
  static constexpr uint32_t kRampMs = 200;
  static constexpr float kVolumeStep = 0.02f;
  static constexpr uint8_t kBrightnessStep = 2;
  static constexpr uint32_t kOptimisticMs = 5000;
  // two taps of Repeat or Random within this release-to-press gap show the
  // splash instead of repeating the first action
  static constexpr uint32_t kDoubleTapGapMs = 300;
  static constexpr uint32_t kDoubleTapSplashMs = 4000;

  // wire up the services and prepare the pins
  void begin(LogService& log, ConfigStore& config, DisplayService& display,
             Registries& registries, NotificationService& notifications,
             PlaybackCommandSink& sink);

  
  // optional led service for optimistic feedback
  void setLedService(LedService* led) { led_ = led; }

  
  // optional handler that decides play and stop
  void setPlayStopHandler(PlayStopHandler* handler) { play_stop_ = handler; }
  
  
  // cancel the optimistic display when real state arrives
  void noteRealPlayback(bool playing);

  // sample inputs, fire holds and run the ramps
  void loop();

  
  
  
  
  
  
  
  
  
  
  
  // queue a synthetic button event for testing
  bool inject(const String& button, const String& event, long press_ms,
              bool has_press_ms, int repeat, long gap_ms, String& message);

  // full button state for the debug endpoint
  String debugJson();
  
  // compact button state for the status endpoint
  String statusJson();

  // runtime flags read by the web layer
  bool ledConfigureActive() const { return led_configure_; }
  bool volumeRampActive() const { return volume_ramp_active_; }
  bool ledRampActive() const { return led_ramp_active_; }
  bool optimisticPlaying() const { return optimistic_playing_; }

 private:
  static constexpr int kButtonCount = static_cast<int>(ButtonId::Count);
  static constexpr int kMaxEdges = 32;

  // per-button debounce, hold and counter state
  struct Input {
    uint8_t pin = 0;
    bool raw_pressed = false;     
    uint32_t raw_change_ms = 0;
    bool stable_pressed = false;  
    uint32_t press_start_ms = 0;
    bool hold_fired = false;
    bool led_tap_block = false;  
    uint32_t presses = 0;
    uint32_t taps = 0;
    uint32_t holds = 0;
    uint32_t suppressed = 0;
    uint32_t refused = 0;
    uint32_t last_event_ms = 0;
    const char* last_event = "none";
    // double-tap detection for Repeat and Random
    uint32_t last_tap_release_ms = 0;
    bool last_was_tap = false;
    bool double_armed = false;
  };

  // a synthetic edge waiting to fire
  struct Edge {
    bool active = false;
    ButtonId button = ButtonId::Play;
    bool pressed = false;
    uint32_t at_ms = 0;
  };

  // debounced edge handlers
  void onPress(ButtonId button, uint32_t now);
  void onRelease(ButtonId button, uint32_t now);
  void onHold(ButtonId button, uint32_t now);
  // tap actions and menu flow
  void fireTap(ButtonId button, uint32_t now);
  void tapPlay(uint32_t now);
  // volume and brightness ramps
  void startVolumeRamp(int direction, uint32_t now);
  void startBrightnessRamp(int direction, uint32_t now);
  void exitLedConfigure();
  void tickVolumeRamp(uint32_t now);
  void tickBrightnessRamp(uint32_t now);
  // queued synthetic edge helpers
  void scheduleEdge(ButtonId button, bool pressed, uint32_t at_ms);
  void clearEdges(ButtonId button);
  void processEdges(uint32_t now);
  // shared state and json helpers
  void recordEvent(Input& in, const char* event, uint32_t now);
  void appendButtonJson(String& body, bool full);
  bool menuOpen() const;
  uint32_t pinLevel(ButtonId button) const;

  // injected services
  LogService* log_ = nullptr;
  ConfigStore* config_ = nullptr;
  DisplayService* display_ = nullptr;
  Registries* registries_ = nullptr;
  NotificationService* notifications_ = nullptr;
  PlaybackCommandSink* sink_ = nullptr;
  PlayStopHandler* play_stop_ = nullptr;
  LedService* led_ = nullptr;

  // runtime state for the five buttons
  bool begun_ = false;
  Input inputs_[kButtonCount];
  Edge edges_[kMaxEdges];
  bool debug_low_[kButtonCount] = {false};

  // ramp state for volume and brightness
  
  
  bool volume_ramp_active_ = false;
  int volume_ramp_direction_ = 0;
  uint32_t volume_next_ms_ = 0;
  uint32_t volume_ramp_steps_ = 0;
  uint32_t last_volume_step_ms_ = 0;
  bool led_ramp_active_ = false;
  int led_ramp_direction_ = 0;
  uint32_t brightness_next_ms_ = 0;
  uint32_t led_ramp_steps_ = 0;
  uint32_t last_led_step_ms_ = 0;

  // menu and led configure flags
  
  
  bool repeat_press_active_ = false;
  bool led_configure_ = false;

  // optimistic playback window
  
  bool optimistic_playing_ = false;
  uint32_t optimistic_valid_until_ = 0;

  // count of synthetic edges queued
  uint32_t injected_edges_ = 0;
};

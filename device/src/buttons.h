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
  Like = 5,
  Count = 6,
};

const char* buttonName(ButtonId button);
bool buttonFromName(const String& name, ButtonId& out);





class PlaybackCommandSink {
 public:
  virtual ~PlaybackCommandSink() {}
  virtual bool hasTarget() const = 0;
  virtual String targetName() const = 0;
  virtual bool playPause(bool playing) = 0;
  virtual bool next() = 0;
  virtual bool previous() = 0;
  virtual bool volumeStep(float delta) = 0;
  
  virtual bool toggleLike() { return false; }
};




class LoggingPlaybackSink : public PlaybackCommandSink {
 public:
  LoggingPlaybackSink(LogService& log, NotificationService& notifications)
      : log_(&log), notifications_(&notifications) {}

  bool hasTarget() const override { return false; }
  String targetName() const override { return String("none"); }
  bool playPause(bool playing) override;
  bool next() override;
  bool previous() override;
  bool volumeStep(float delta) override;

 private:
  bool refuse(const char* operation);

  LogService* log_;
  NotificationService* notifications_;
};





class PlayStopHandler {
 public:
  virtual ~PlayStopHandler() {}
  
  
  virtual bool playStop(String& message, bool& playing) = 0;
};

class ButtonService {
 public:
  
  static constexpr uint32_t kDebounceMs = 30;
  static constexpr uint32_t kHoldMs = 600;
  static constexpr uint32_t kRampMs = 200;
  static constexpr float kVolumeStep = 0.02f;
  static constexpr uint8_t kBrightnessStep = 2;
  static constexpr uint32_t kOptimisticMs = 5000;

  void begin(LogService& log, ConfigStore& config, DisplayService& display,
             Registries& registries, NotificationService& notifications,
             PlaybackCommandSink& sink);

  
  void setLedService(LedService* led) { led_ = led; }

  
  void setPlayStopHandler(PlayStopHandler* handler) { play_stop_ = handler; }
  
  
  void noteRealPlayback(bool playing);

  void loop();

  
  
  
  
  
  
  
  
  
  
  
  bool inject(const String& button, const String& event, long press_ms,
              bool has_press_ms, int repeat, long gap_ms, String& message);

  String debugJson();
  
  String statusJson();

  bool ledConfigureActive() const { return led_configure_; }
  bool volumeRampActive() const { return volume_ramp_active_; }
  bool ledRampActive() const { return led_ramp_active_; }
  bool optimisticPlaying() const { return optimistic_playing_; }

 private:
  static constexpr int kButtonCount = static_cast<int>(ButtonId::Count);
  static constexpr int kMaxEdges = 32;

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
  };

  struct Edge {
    bool active = false;
    ButtonId button = ButtonId::Play;
    bool pressed = false;
    uint32_t at_ms = 0;
  };

  void onPress(ButtonId button, uint32_t now);
  void onRelease(ButtonId button, uint32_t now);
  void onHold(ButtonId button, uint32_t now);
  void fireTap(ButtonId button, uint32_t now);
  void tapPlay(uint32_t now);
  void startVolumeRamp(int direction, uint32_t now);
  void startBrightnessRamp(int direction, uint32_t now);
  void exitLedConfigure();
  void tickVolumeRamp(uint32_t now);
  void tickBrightnessRamp(uint32_t now);
  void scheduleEdge(ButtonId button, bool pressed, uint32_t at_ms);
  void clearEdges(ButtonId button);
  void processEdges(uint32_t now);
  void recordEvent(Input& in, const char* event, uint32_t now);
  void appendButtonJson(String& body, bool full);
  bool menuOpen() const;
  uint32_t pinLevel(ButtonId button) const;

  LogService* log_ = nullptr;
  ConfigStore* config_ = nullptr;
  DisplayService* display_ = nullptr;
  Registries* registries_ = nullptr;
  NotificationService* notifications_ = nullptr;
  PlaybackCommandSink* sink_ = nullptr;
  PlayStopHandler* play_stop_ = nullptr;
  LedService* led_ = nullptr;

  bool begun_ = false;
  Input inputs_[kButtonCount];
  Edge edges_[kMaxEdges];
  bool debug_low_[kButtonCount] = {false};

  
  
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

  
  
  bool repeat_press_active_ = false;
  bool led_configure_ = false;
  bool like_menu_opened_ = false;

  
  bool optimistic_playing_ = false;
  uint32_t optimistic_valid_until_ = 0;

  uint32_t injected_edges_ = 0;
};

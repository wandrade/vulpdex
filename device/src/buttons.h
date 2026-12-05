#pragma once

#include <Arduino.h>

class LogService;
class ConfigStore;
class DisplayService;
class LedService;
class Registries;
class NotificationService;

// Phase 5: six active-low buttons (plan features 78-84 plus Like).
//
// Pins: Play/Stop GPIO0, Backward GPIO1, Forward GPIO2, Random GPIO3, Repeat
// GPIO8, Like GPIO9 (the BOOT strapping pin; override with
// VULPDEX_LIKE_BUTTON_PIN). Every input is INPUT_PULLUP and a press pulls it
// low. Debounce is 30 ms. A press held 600 ms fires exactly one hold. A tap is
// press plus release before 600 ms and fires exactly one tap on release. There
// is no double-tap or tap lockout: two quick taps produce two independent tap
// actions.
//
// The service owns the button state machines, the suppression rules, the
// volume and brightness ramp ticks and the Play tap's 200 ms lockout. Menus
// remain in DisplayService: the service calls openMenu/scrollMenu/commitMenu.
// Playback is behind PlaybackCommandSink. Until Phase 7 the sink reports no
// target, so next/previous/volume refuse cleanly and notify.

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

// The playback surface Phase 5 is allowed to touch. Phase 7 replaces the
// no-op implementation with the Spotify-backed controller. playPause is
// optimistic and is accepted even with no target; transport and volume require
// a target player.
class PlaybackCommandSink {
 public:
  virtual ~PlaybackCommandSink() {}
  virtual bool hasTarget() const = 0;
  virtual String targetName() const = 0;
  virtual bool playPause(bool playing) = 0;
  virtual bool next() = 0;
  virtual bool previous() = 0;
  virtual bool volumeStep(float delta) = 0;
  // Like control is tap-only. The sink owns the track and queues the toggle.
  virtual bool toggleLike() { return false; }
};

// Sink used until Phase 7. It writes every call to the log, accepts the
// optimistic play/pause without playing audio, and refuses transport and
// volume with the play.no_target notification.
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

// Phase 8: the Play tap asks the tag handler to resolve the feature 49
// precedence (pause playing-to-source, start the present cartridge, resume the
// last session). The handler also reports when the tap must be ignored because
// no tag sensor is available.
class PlayStopHandler {
 public:
  virtual ~PlayStopHandler() {}
  // Returns false when the tap is ignored or has nothing it can do. On true,
  // `playing` is the optimistic result to display.
  virtual bool playStop(String& message, bool& playing) = 0;
};

class ButtonService {
 public:
  // Reference constants (plan 5.4 and features 78-84).
  static constexpr uint32_t kDebounceMs = 30;
  static constexpr uint32_t kHoldMs = 600;
  static constexpr uint32_t kRampMs = 200;
  static constexpr float kVolumeStep = 0.02f;
  static constexpr uint8_t kBrightnessStep = 2;
  static constexpr uint32_t kOptimisticMs = 5000;

  void begin(LogService& log, ConfigStore& config, DisplayService& display,
             Registries& registries, NotificationService& notifications,
             PlaybackCommandSink& sink);

  // Phase 6 seam: the Play tap publishes its optimistic result to the LED.
  void setLedService(LedService* led) { led_ = led; }

  // Phase 8 seam: the Play tap's precedence and optimistic state.
  void setPlayStopHandler(PlayStopHandler* handler) { play_stop_ = handler; }
  // A real polled playback state changed. The optimistic display expires at
  // once; the caller has already pushed the real state to the display.
  void noteRealPlayback(bool playing);

  void loop();

  // Debug injection. The synthetic level is merged into the raw input and
  // passes through the same 30 ms debounce as the physical pin, so the hook
  // cannot bypass debounce. Events:
  //   tap     one 120 ms press
  //   press   one press for press_ms (default 200)
  //   hold    press and hold; auto-releases after press_ms when supplied,
  //           otherwise stays down until a release event (10 s safety cap)
  //   down    alias for hold without auto-release
  //   release/up  release the synthetic press now
  // tap and press accept repeat (1-8) and gap_ms (0-5000) so one request can
  // schedule a timed sequence, e.g. two taps 150 ms apart for the Play lockout.
  bool inject(const String& button, const String& event, long press_ms,
              bool has_press_ms, int repeat, long gap_ms, String& message);

  String debugJson();
  // Compact object for /api/status.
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
    bool raw_pressed = false;     // effective raw after the debug merge
    uint32_t raw_change_ms = 0;
    bool stable_pressed = false;  // after 30 ms debounce
    uint32_t press_start_ms = 0;
    bool hold_fired = false;
    bool led_tap_block = false;  // Forward/Backward press begun in LED mode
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

  // Shared ramp state. One volume ramp and one brightness ramp exist at a
  // time, exactly like the reference's single globals.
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

  // Repeat hold owns the two side buttons. Like hold opens the user menu and
  // its release commits it.
  bool repeat_press_active_ = false;
  bool led_configure_ = false;
  bool like_menu_opened_ = false;

  // Play optimistic state.
  bool optimistic_playing_ = false;
  uint32_t optimistic_valid_until_ = 0;

  uint32_t injected_edges_ = 0;
};

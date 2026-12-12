#pragma once

#include <Arduino.h>

#include <atomic>
#include <vector>

class LogService;
class Identity;
class ConfigStore;
class NetworkService;
class SlotStore;
class Registries;
class SelectionStore;
class ReaderService;
class TagService;














// display service for the oled panel
class DisplayService {
 public:
  // screens the display can show
  enum class State : uint8_t {
    Provisioning = 0,
    Connecting = 1,
    UserMenu = 2,
    DeviceMenu = 3,
    Rejection = 4,
    Warning = 5,
    Brightness = 6,
    Volume = 7,
    LedState = 8,
    Splash = 9,
    LinkDown = 10,
    Status = 11,
    Lockout = 12,
  };
  static constexpr int kStateCount = 13;

  // state name lookup
  static const char* stateName(State state);
  static bool stateFromName(const String& name, State& out);

  // lifecycle and service wiring
  void begin(LogService& log, const Identity& identity, ConfigStore& config,
             NetworkService& network, SlotStore& slots, Registries& registries,
             SelectionStore& selections, ReaderService& reader,
             TagService& tag_service, const char* ap_password);
  void loop();

  // ask the main-loop tick to render soon; safe from any task
  void requestRefresh() {
    if (!refresh_requested_.exchange(true, std::memory_order_relaxed)) {
      refresh_request_ms_.store(millis(), std::memory_order_relaxed);
    }
  }

  
  
  
  // expose the display state as json
  String mirrorJson(bool include_framebuffer);

  
  
  // menu navigation
  bool openMenu(bool device);
  bool scrollMenu(int direction);
  bool commitMenu();
  void closeMenu();
  bool menuOpen() const;
  bool menuIsDevice() const;

  
  
  // warning banner
  void showWarning(int code, bool force = false);
  void dismissWarning();
  bool warningActive() const;

  
  
  // timed overlay screens
  void showBrightness(uint32_t duration_ms);
  void setVolumeRampActive(bool active);
  void showLedState(bool on, uint8_t brightness, uint32_t duration_ms);
  void showSplash(uint32_t duration_ms);

  
  
  // status line inputs
  void setNowPlaying(const String& text);
  // transient line-two status shown while a play/stop command is executing
  void setCommandStatus(const String& text);

  // reader lockout screen (kind 1 media, 2 user, 3 device)
  void setLockout(uint8_t kind, const String& line1, const String& line2);
  void clearLockout();

  void setPlaybackProgress(long progress_ms, long duration_ms);


  void setRandomPick(const String& text);
  void setResumeContext(const String& text);
  void setPlaybackState(const String& text);
  // 0 = off, 1 = shuffle
  void setShuffleState(uint8_t state);
  // actual playback device when it differs from the selected target
  void setActivePlaybackDevice(const String& name, bool differs);

  
  
  // link and connectivity state
  void setDebugLinkDown(bool down);
  void setSpotifyUnreachable(bool unreachable, bool token_present);
  void backdateSpotifyUnreachable(uint32_t seconds);
  bool linkDown() const;

  
  
  // debug hooks for the mirror and fixtures
  void debugActivate(State state, uint32_t duration_ms);
  void debugClearStates();
  void debugSetRejection(const String& tag, uint32_t duration_ms);
  void debugClearRejection();
  void debugSetTagMode(const String& mode, const String& uid);
  void debugSetPlaylistOverride(const String& playlist);
  void debugSetCartridgePresence(const String& mode);  
  void debugSetCartridgeSlide(int offset);             
  void debugSetCartridgeKind(int kind);                
  void debugSetTrayVisible(bool visible);              

  // one rendered menu row
  struct MenuRow {
    int row = 0;
    int y = 0;
    int index = 0;
    bool blank = true;
    bool offline = false;
    int font_px = 7;
    int badge_x = 26;
    int name_x = 26;
    String name;
  };
  // menu model shared with the mirror
  struct MenuModel {
    bool open = false;
    bool device = false;
    int count = 0;
    int selected = 0;  
    int start = 0;     
    bool dirty = false;
    MenuRow rows[5];
  };

 private:
  // snapshot of cross-task inputs, captured under the state lock
  struct RenderInputs {
    bool network_connected = false;
    bool network_ever_connected = false;
    bool network_portal_open = false;
    bool network_time_synced = false;
    bool link_down = false;
    String ssid;
    String ip;
    String reject_tag;
    uint32_t reject_until = 0;
    bool menu_open = false;
    bool menu_device = false;
    bool menu_dirty = false;
    int menu_index = -1;
    int menu_start = -1;
    MenuModel menu;
    bool cart_present = false;
    String cart_tag;
    int cart_slot = 0;
    String cart_playlist;
    String cart_name;
    bool user_valid = false;
    String user_label;
    bool device_valid = false;
    bool device_offline = false;
    String device_label;
    String now_playing;
    String command_status;
    uint8_t lockout_kind = 0;
    String lockout_line1;
    String lockout_line2;
    String active_device_name;
    bool active_device_differs = false;
    uint8_t shuffle_state = 0;
    String random_pick;
    String resume_context;
    String playback_state = "stopped";
    String tag_mode = "auto";
    String tag_override;
    String playlist_override;
    String cart_presence_mode = "auto";
    int cart_slide_override = -999;
    int cart_kind_override = -1;
    bool tray_enabled = true;
    uint8_t warning_code = 0;
    uint32_t warning_until = 0;
    uint32_t brightness_until = 0;
    bool volume_ramp = false;
    uint32_t led_state_until = 0;
    bool led_state_on = false;
    uint8_t led_state_brightness = 0;
    uint32_t splash_until = 0;
    uint32_t manual_splash_until = 0;
    bool splash_shown = false;
    uint32_t debug_reject_until = 0;
    String debug_reject_tag;
    uint32_t debug_state_until[kStateCount] = {0};
    bool debug_link_down = false;
    bool spotify_unreachable = false;
    bool spotify_token_present = false;
    uint32_t spotify_unreachable_since = 0;
    uint8_t led_brightness = 20;
    float stored_volume = 0.5f;
    bool show_cartridge_line = true;
    uint8_t repeat = 0;
    uint32_t reader_revision = 0;
    uint32_t reader_change_ms = 0;
  };

  // frame outputs published for the mirror after a render
  struct MirrorFrame {
    State state = State::Status;
    const char* state_reason = "status";
    String active_tag;
    int active_slot = 0;
    String active_playlist;
    String l1_text;
    String l1_mode;
    int l1_width = 0;
    int l1_x = 0;
    bool l1_scrollable = false;
    bool l1_offline = false;
    String l2_text;
    String l2_mode;
    int l2_x = 0;
    int l2_offset = 0;
    bool l2_split_active = false;
    int l2_split_clip = 0;
    int l2_split_icon_x = 0;
    int l2_split_name_x = 0;
    String l2_split_name;
    bool l2_split_name_clipped = false;
    String l3_user;
    int l3_user_x = 0;
    bool l3_user_clipped = false;
    String l3_device;
    int l3_device_x = 0;
    bool l3_device_right = false;
    bool l3_device_offline = false;
    bool l3_device_clipped = false;
    MenuModel menu;
    bool icon_present = false;
    bool icon_visible = false;
    int icon_oy = 0;
    float icon_t = 1.0f;
    int icon_dir = 0;
    int icon_kind = 0;
    int icon_transport = 2;
    int icon_shuffle = 0;
    int icon_repeat = 0;
    bool tray_drawn = true;
    String playback_state;
    String now_playing;
    String command_status;
    uint8_t lockout_kind = 0;
    String lockout_line1;
    String lockout_line2;
    long playback_progress_ms = 0;
    long playback_duration_ms = 0;
    uint32_t renders = 0;
    uint32_t last_refresh_ms = 0;
    uint32_t tag_visible_ms = 0;
    uint32_t interval_ms = 0;
    uint32_t ondemand_interval_ms = 0;
    uint8_t framebuffer[1024] = {0};
  };

  // scanning and state resolution
  void scanBus();
  void updateSplashTrigger();
  // capture cross-task inputs under the state lock
  void captureInputs(uint32_t now);
  // publish render outputs and the framebuffer under the state lock
  void publishFrame();
  // detect a visible change that needs an immediate frame
  bool pollChanges(uint32_t now);
  // true when a link or service change needs a frame
  bool linkSignatureChanged();
  State resolveState(const RenderInputs& inputs, const char** reason) const;
  // frame dispatch and per-screen renderers
  void render(uint32_t now);
  void renderProvisioning();
  void renderConnecting();
  void renderMenu();
  void renderRejection();
  void renderWarning();
  void renderBrightness();
  void renderVolume();
  void renderLedState();
  void renderSplash();
  void renderLinkDown();
  void renderLockout(uint32_t now);
  void renderStatus(uint32_t now);
  void renderIcons(uint32_t now, bool cartridge_present, int cartridge_kind);

  
  // text measurement and drawing
  int textWidth(const uint8_t* font, const String& text);
  int textWidth(const uint8_t* font, const char* text);
  // truncate with ".." so the result fits the given width
  String fitText(const String& text, const uint8_t* font, int max_width,
                 bool& clipped);
  void textTop(int x, int top, const uint8_t* font, const String& text);
  void textTop(int x, int top, const uint8_t* font, const char* text);
  void textTopCenter(int top, const uint8_t* font, const String& text);
  void textTopRight(int right, int top, const uint8_t* font, const String& text);
  void drawScrolledString(int top, const uint8_t* font, const String& text,
                          int x);
  void drawZz(int x, int top, int level);
  int zzWidth(int level);
  static void popUtf8(String& text);

  // menu model and icon drawing
  void buildMenuModel();
  int selectedNumber(const String& value, int max) const;
  void fillTriangle(int x0, int y0, int x1, int y1, int x2, int y2);
  void drawTransport(int x, int y, const String& state);
  void drawShuffle(int x, int y, int mode);
  void drawRepeat(int x, int y, int mode);

  
  // selection lookup
  bool activeCartridge(String& tag, int& slot, String& playlist,
                       String& name) const;
  String selectedUserLabel(bool& valid) const;
  String selectedDeviceLabel(bool& valid, bool& offline) const;
  bool selectedDeviceOffline() const;

  // wired services
  LogService* log_ = nullptr;
  const Identity* identity_ = nullptr;
  ConfigStore* config_ = nullptr;
  NetworkService* network_ = nullptr;
  SlotStore* slots_ = nullptr;
  Registries* registries_ = nullptr;
  SelectionStore* selections_ = nullptr;
  ReaderService* reader_ = nullptr;
  TagService* tag_service_ = nullptr;

  // panel discovery and refresh timing
  char ap_password_[64] = "";

  bool present_ = false;
  bool ready_ = false;
  uint8_t address_ = 0x3C;
  bool i2c_found_ = false;
  uint32_t last_refresh_ms_ = 0;
  uint32_t renders_ = 0;
  // tag-to-visible instrumentation
  uint32_t measured_rev_ = 0;
  uint32_t tag_visible_ms_ = 0;
  uint32_t last_interval_ms_ = 0;
  uint32_t last_ondemand_ms_ = 0;
  uint32_t ondemand_interval_ms_ = 0;
  // on-demand render state
  std::atomic<bool> refresh_requested_{false};
  std::atomic<uint32_t> refresh_request_ms_{0};
  RenderInputs inputs_;
  MirrorFrame mirror_;
  uint32_t last_seen_reader_rev_ = 0;
  uint32_t last_seen_slots_rev_ = 0;
  uint32_t last_seen_selections_rev_ = 0;
  uint32_t last_seen_config_rev_ = 0;
  uint32_t last_seen_registries_rev_ = 0;
  bool last_link_sig_[4] = {false, false, false, false};

  // current screen state
  State state_ = State::Status;
  const char* state_reason_ = "status";

  
  // debug state timers
  uint32_t debug_state_until_[kStateCount] = {0};

  
  // splash timing for the boot and manual Play-hold splash
  bool splash_shown_ = false;
  uint32_t splash_until_ = 0;
  uint32_t manual_splash_until_ = 0;

  
  // warning and rejection timing
  uint8_t warning_code_ = 0;
  uint32_t warning_until_ = 0;
  bool warning_seen_[2] = {false, false};
  uint32_t warning_last_ms_[2] = {0, 0};
  String debug_reject_tag_;
  uint32_t debug_reject_until_ = 0;

  
  // brightness and volume timers
  uint32_t brightness_until_ = 0;
  bool volume_ramp_ = false;

  // LED on/off confirmation timer
  uint32_t led_state_until_ = 0;
  bool led_state_on_ = false;
  uint8_t led_state_brightness_ = 0;

  
  // menu state
  bool menu_open_ = false;
  bool menu_device_ = false;
  int menu_index_ = -1;  
  int menu_start_ = -1;
  bool menu_dirty_ = false;
  MenuModel menu_model_;

  
  // status line text
  String now_playing_;
  String command_status_;
  // reader lockout screen
  uint8_t lockout_kind_ = 0;
  String lockout_line1_;
  String lockout_line2_;
  String random_pick_;
  String resume_context_;
  String playback_state_ = "stopped";
  long playback_progress_ms_ = 0;
  long playback_duration_ms_ = 0;

  
  // link and spotify health
  bool debug_link_down_ = false;
  bool spotify_unreachable_ = false;
  bool spotify_token_present_ = false;
  uint32_t spotify_unreachable_since_ = 0;

  
  // tag and playlist overrides
  String tag_mode_ = "auto";  
  String tag_override_;
  String playlist_override_;

  
  // cartridge animation
  bool cart_prev_present_ = false;
  int cart_anim_dir_ = 0;
  uint32_t cart_anim_start_ms_ = 0;
  int cart_kind_last_ = 0;
  String cart_presence_mode_ = "auto";
  int cart_slide_override_ = -999;
  int cart_kind_override_ = -1;
  bool tray_enabled_ = true;

  
  // last drawn line state
  String l1_text_;
  String l1_mode_;
  int l1_width_ = 0;
  int l1_x_ = 0;
  bool l1_scrollable_ = false;
  bool l1_offline_ = false;
  String l2_text_;
  String l2_mode_;
  int l2_x_ = 0;
  int l2_offset_ = 0;
  bool l2_split_active_ = false;
  int l2_split_clip_ = 0;
  int l2_split_icon_x_ = 0;
  int l2_split_name_x_ = 0;
  String l2_split_name_;
  bool l2_split_name_clipped_ = false;
  String l3_user_;
  int l3_user_x_ = 0;
  bool l3_user_clipped_ = false;
  String l3_device_;
  int l3_device_x_ = 0;
  bool l3_device_right_ = false;
  bool l3_device_offline_ = false;
  bool l3_device_clipped_ = false;
  String active_device_name_;
  bool active_device_differs_ = false;
  uint8_t shuffle_state_ = 0;
  String active_tag_;
  int active_slot_ = 0;
  String active_playlist_;

  
  // icon animation state
  bool icon_present_ = false;
  bool icon_visible_ = false;
  int icon_oy_ = 0;
  float icon_t_ = 1.0f;
  int icon_dir_ = 0;
  int icon_kind_ = 0;
  int icon_transport_ = 2;  
  int icon_shuffle_ = 0;
  int icon_repeat_ = 0;
  bool tray_drawn_ = true;
};

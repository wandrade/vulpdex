#pragma once

#include <Arduino.h>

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
    Splash = 8,
    LinkDown = 9,
    Status = 10,
  };
  static constexpr int kStateCount = 11;

  // state name lookup
  static const char* stateName(State state);
  static bool stateFromName(const String& name, State& out);

  // lifecycle and service wiring
  void begin(LogService& log, const Identity& identity, ConfigStore& config,
             NetworkService& network, SlotStore& slots, Registries& registries,
             SelectionStore& selections, ReaderService& reader,
             TagService& tag_service, const char* ap_password);
  void loop();

  
  
  
  // expose the display state as json
  String mirrorJson(bool include_framebuffer);

  
  
  // menu navigation
  bool openMenu(bool device);
  bool scrollMenu(int direction);
  bool commitMenu();
  void closeMenu();
  bool menuOpen() const { return menu_open_; }
  bool menuIsDevice() const { return menu_device_; }

  
  
  // warning banner
  void showWarning(int code, bool force = false);
  void dismissWarning();
  bool warningActive() const;

  
  
  // timed overlay screens
  void showBrightness(uint32_t duration_ms);
  void showVolume(uint32_t duration_ms);
  void setVolumeRampActive(bool active);
  void showSplash(uint32_t duration_ms);

  
  
  // status line inputs
  void setNowPlaying(const String& text) { now_playing_ = text; }
  
  void setLikeState(bool liked, bool known) {
    like_liked_ = liked && known;
    like_known_ = known;
  }
  
  void setPlaybackProgress(long progress_ms, long duration_ms) {
    playback_progress_ms_ = progress_ms;
    playback_duration_ms_ = duration_ms;
  }
  
  
  void setRandomPick(const String& text);
  void setResumeContext(const String& text) { resume_context_ = text; }
  void setPlaybackState(const String& text) { playback_state_ = text; }

  
  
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
    bool dash = false;
    bool offline = false;
    int font_px = 8;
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
  // scanning and state resolution
  void scanBus();
  void updateSplashTrigger();
  State resolveState(const char** reason) const;
  // frame dispatch and per-screen renderers
  void render(uint32_t now);
  void renderProvisioning();
  void renderConnecting();
  void renderMenu();
  void renderRejection();
  void renderWarning();
  void renderBrightness();
  void renderVolume();
  void renderSplash();
  void renderLinkDown();
  void renderStatus(uint32_t now);
  void renderIcons(uint32_t now, bool cartridge_present, int cartridge_kind);

  
  // text measurement and drawing
  int textWidth(const uint8_t* font, const String& text);
  int textWidth(const uint8_t* font, const char* text);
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
  void drawHaLogo(int x, int y, int size);

  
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

  // current screen state
  State state_ = State::Status;
  const char* state_reason_ = "status";

  
  // debug state timers
  uint32_t debug_state_until_[kStateCount] = {0};

  
  // splash timing
  bool splash_shown_ = false;
  uint32_t splash_until_ = 0;

  
  // warning and rejection timing
  uint8_t warning_code_ = 0;
  uint32_t warning_until_ = 0;
  bool warning_seen_[2] = {false, false};
  uint32_t warning_last_ms_[2] = {0, 0};
  String debug_reject_tag_;
  uint32_t debug_reject_until_ = 0;

  
  // brightness and volume timers
  uint32_t brightness_until_ = 0;
  uint32_t volume_until_ = 0;
  bool volume_ramp_ = false;

  
  // menu state
  bool menu_open_ = false;
  bool menu_device_ = false;
  int menu_index_ = -1;  
  int menu_start_ = -1;
  bool menu_dirty_ = false;
  MenuModel menu_model_;

  
  // status line text
  String now_playing_;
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
  String l3_user_;
  int l3_user_x_ = 0;
  bool l3_user_clipped_ = false;
  String l3_device_;
  int l3_device_x_ = 0;
  bool l3_device_right_ = false;
  bool l3_device_offline_ = false;
  bool l3_device_clipped_ = false;
  bool like_liked_ = false;
  bool like_known_ = false;
  bool l3_like_visible_ = false;
  bool l3_liked_ = false;
  int l3_like_x_ = 58;
  int l3_like_y_ = 24;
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

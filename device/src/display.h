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

// Phase 4: SSD1306 128x64 status display.
//
// One full U8g2 buffer, refreshed every 250 ms from the cooperative loop. The
// screen is chosen each tick from the eleven plan states in feature 61 order:
// provisioning, connecting, user menu, device menu, rejection, warning,
// brightness, volume, splash, link-down, status. Because the choice is made
// fresh every tick, ending a higher state restores the one below it without a
// stack or a timer callback.
//
// The service also owns the menu model (five-row window over the registries)
// so Phase 5 only has to call openMenu/scrollMenu/commitMenu. Debug hooks for
// the marked REST test endpoint drive every state and expose a JSON mirror plus
// the raw 128x64 1-bit framebuffer.
class DisplayService {
 public:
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

  static const char* stateName(State state);
  static bool stateFromName(const String& name, State& out);

  void begin(LogService& log, const Identity& identity, ConfigStore& config,
             NetworkService& network, SlotStore& slots, Registries& registries,
             SelectionStore& selections, ReaderService& reader,
             TagService& tag_service, const char* ap_password);
  void loop();

  bool present() const { return present_; }
  bool ready() const { return ready_; }
  uint8_t address() const { return address_; }
  State state() const { return state_; }
  uint32_t renders() const { return renders_; }

  // JSON mirror for GET /api/debug/display. Includes the current state, the
  // line/menu/icon model and, when include_framebuffer is true, the raw buffer
  // as lowercase hex (U8g2 page layout, 1024 bytes).
  String mirrorJson(bool include_framebuffer);

  // Menus. Phase 5 wires these to the buttons; the debug endpoint uses them
  // now. commitMenu writes the selected registry number to SelectionStore.
  bool openMenu(bool device);
  bool scrollMenu(int direction);
  bool commitMenu();
  void closeMenu();
  bool menuOpen() const { return menu_open_; }
  bool menuIsDevice() const { return menu_device_; }
  int menuIndex() const { return menu_index_; }
  bool menuDirty() const { return menu_dirty_; }

  // Warnings (feature 66). code 0 = No device selected, 1 = Device
  // unavailable. A repeated code inside 30 s is suppressed unless force is set.
  void showWarning(int code, bool force = false);
  void dismissWarning();
  bool warningActive() const;

  // Transient screens. Phase 5 calls these for the brightness hold and the
  // volume ramp; Phase 7 calls setVolumeScreen after external adoption.
  void showBrightness(uint32_t duration_ms);
  void showVolume(uint32_t duration_ms);
  void setVolumeRampActive(bool active);
  void showSplash(uint32_t duration_ms);

  // Status line 2 source (Phase 7). An empty string clears the line as soon as
  // the cartridge leaves, regardless of the stored value.
  void setNowPlaying(const String& text) { now_playing_ = text; }
  // Liked Songs state for the current track. known=false draws the outline.
  void setLikeState(bool liked, bool known) {
    like_liked_ = liked && known;
    like_known_ = known;
  }
  // Phase 7: progress is fed by the Spotify poll and mirrored for evidence.
  void setPlaybackProgress(long progress_ms, long duration_ms) {
    playback_progress_ms_ = progress_ms;
    playback_duration_ms_ = duration_ms;
  }
  // Status line 1 sources for the random and resume command cartridges
  // (Phase 8 supplies them; the debug hooks use them now).
  void setRandomPick(const String& text);
  void setResumeContext(const String& text) { resume_context_ = text; }
  void setPlaybackState(const String& text) { playback_state_ = text; }

  // Health signal (plan 1.8): WiFi down, or Spotify unreachable for 60 s while
  // a token exists. Phase 7 replaces the debug setters with the real client.
  void setDebugLinkDown(bool down);
  void setSpotifyUnreachable(bool unreachable, bool token_present);
  void backdateSpotifyUnreachable(uint32_t seconds);
  bool linkDown() const;

  // Marked debug hooks for Phase 4 evidence. They never write NVS except the
  // menu commit and never disturb the reader.
  void debugActivate(State state, uint32_t duration_ms);
  void debugClearStates();
  bool debugActive(State state) const;
  void debugSetRejection(const String& tag, uint32_t duration_ms);
  void debugClearRejection();
  void debugSetTagMode(const String& mode, const String& uid);
  void debugSetPlaylistOverride(const String& playlist);
  void debugSetCartridgePresence(const String& mode);  // auto|present|absent
  void debugSetCartridgeSlide(int offset);             // -999 disables
  void debugSetCartridgeKind(int kind);                // -1 auto
  void debugSetTrayVisible(bool visible);              // occlusion evidence

  struct MenuRow {
    int row = 0;
    int y = 0;
    int index = 0;  // 1-based registry number, 0 for a dash row
    bool dash = false;
    bool offline = false;
    int font_px = 8;
    int name_x = 26;
    String name;
  };
  struct MenuModel {
    bool open = false;
    bool device = false;
    int count = 0;
    int selected = 0;  // 1-based, 0 when the dot is hidden
    int start = 0;     // 1-based, 0 when none
    bool dirty = false;
    MenuRow rows[5];
  };

 private:
  void scanBus();
  void updateSplashTrigger();
  State resolveState(const char** reason) const;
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

  // Helpers.
  int ascentFor(const uint8_t* font);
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

  void buildMenuModel();
  int selectedNumber(const String& value, int max) const;
  void fillTriangle(int x0, int y0, int x1, int y1, int x2, int y2);
  void drawTransport(int x, int y, const String& state);
  void drawShuffle(int x, int y, int mode);
  void drawRepeat(int x, int y, int mode);
  void drawHaLogo(int x, int y, int size);

  // Status data resolution.
  bool activeCartridge(String& tag, int& slot, String& playlist,
                       String& name) const;
  String selectedUserLabel(bool& valid) const;
  String selectedDeviceLabel(bool& valid, bool& offline) const;
  bool selectedDeviceOffline() const;

  LogService* log_ = nullptr;
  const Identity* identity_ = nullptr;
  ConfigStore* config_ = nullptr;
  NetworkService* network_ = nullptr;
  SlotStore* slots_ = nullptr;
  Registries* registries_ = nullptr;
  SelectionStore* selections_ = nullptr;
  ReaderService* reader_ = nullptr;
  TagService* tag_service_ = nullptr;

  char ap_password_[64] = "";

  bool present_ = false;
  bool ready_ = false;
  uint8_t address_ = 0x3C;
  bool i2c_found_ = false;
  uint32_t last_refresh_ms_ = 0;
  uint32_t renders_ = 0;

  State state_ = State::Status;
  const char* state_reason_ = "status";

  // Debug state mask and deadlines, one per state.
  uint32_t debug_state_until_[kStateCount] = {0};

  // Splash.
  bool splash_shown_ = false;
  uint32_t splash_until_ = 0;

  // Warning and rejection.
  uint8_t warning_code_ = 0;
  uint32_t warning_until_ = 0;
  bool warning_seen_[2] = {false, false};
  uint32_t warning_last_ms_[2] = {0, 0};
  String debug_reject_tag_;
  uint32_t debug_reject_until_ = 0;

  // Brightness and volume.
  uint32_t brightness_until_ = 0;
  uint32_t volume_until_ = 0;
  bool volume_ramp_ = false;

  // Menus.
  bool menu_open_ = false;
  bool menu_device_ = false;
  int menu_index_ = -1;  // 0-based registry index, -1 when no dot
  int menu_start_ = -1;
  bool menu_dirty_ = false;
  MenuModel menu_model_;

  // Status sources.
  String now_playing_;
  String random_pick_;
  String resume_context_;
  String playback_state_ = "stopped";
  long playback_progress_ms_ = 0;
  long playback_duration_ms_ = 0;

  // Link-down signal.
  bool debug_link_down_ = false;
  bool spotify_unreachable_ = false;
  bool spotify_token_present_ = false;
  uint32_t spotify_unreachable_since_ = 0;

  // Debug tag overrides.
  String tag_mode_ = "auto";  // auto|none|uid
  String tag_override_;
  String playlist_override_;

  // Cartridge icon.
  bool cart_prev_present_ = false;
  int cart_anim_dir_ = 0;
  uint32_t cart_anim_start_ms_ = 0;
  int cart_kind_last_ = 0;
  String cart_presence_mode_ = "auto";
  int cart_slide_override_ = -999;
  int cart_kind_override_ = -1;
  bool tray_enabled_ = true;

  // Last rendered model, for the mirror.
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
  String active_tag_;
  int active_slot_ = 0;
  String active_playlist_;

  // Icon model.
  bool icon_present_ = false;
  bool icon_visible_ = false;
  int icon_oy_ = 0;
  float icon_t_ = 1.0f;
  int icon_dir_ = 0;
  int icon_kind_ = 0;
  int icon_transport_ = 2;  // 0 play, 1 pause, 2 stop
  int icon_shuffle_ = 0;
  int icon_repeat_ = 0;
  bool tray_drawn_ = true;
};

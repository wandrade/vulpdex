#include "display.h"

#include <U8g2lib.h>
#include <Wire.h>
#include <math.h>
#include <string.h>

#include "config_store.h"
#include "identity.h"
#include "crash_breadcrumb.h"
#include "log.h"
#include "state_lock.h"
#include "mdi_icons.h"
#include "network.h"
#include "reader.h"
#include "registries.h"
#include "selections.h"
#include "slots.h"
#include "tag_service.h"
#include "version.h"

namespace {

// panel size and animation timing
constexpr uint8_t kDisplayAddress = 0x3C;
constexpr int kWidth = 128;
constexpr int kHeight = 64;
constexpr uint32_t kRefreshMs = 250;
// on-demand renders coalesce to about one frame per 35 ms
constexpr uint32_t kCoalesceMs = 35;
constexpr int kDividerY = 41;
constexpr int kIconY = 44;
constexpr int kCartridgeX = 6;
constexpr uint32_t kSlideMs = 300;
constexpr int kSlidePx = 20;






// font handles for the different rows
const uint8_t* const kFont10 = u8g2_font_6x10_tf;
const uint8_t* const kFont9 = u8g2_font_5x8_tf;
const uint8_t* const kFont8 = u8g2_font_5x8_tf;
const uint8_t* const kFont12 = u8g2_font_6x12_tf;
const uint8_t* const kFont7 = u8g2_font_5x7_tf;
const uint8_t* const kFont13 = u8g2_font_7x13_tf;
const uint8_t* const kFont15B = u8g2_font_9x15B_tf;

U8G2_SSD1306_128X64_NONAME_F_HW_I2C g_display(U8G2_R0, U8X8_PIN_NONE);

// read one bit from a packed icon
bool mdiPixel(const uint8_t* icon, int x, int y) {
  const uint8_t value =
      pgm_read_byte(icon + y * kMdiIconStride + (x >> 3));
  return (value & (0x80 >> (x & 7))) != 0;
}

// draw a full size icon
void drawMdiIconAt(int x, int y, const uint8_t* icon) {
  for (uint8_t row = 0; row < kMdiIconHeight; ++row) {
    for (uint8_t col = 0; col < kMdiIconWidth; ++col) {
      if (mdiPixel(icon, col, row)) {
        g_display.drawPixel(x + col, y + row);
      }
    }
  }
}

// check whether a deadline is still pending
bool deadlineActive(uint32_t now, uint32_t until) {
  return until != 0 && static_cast<int32_t>(now - until) < 0;
}

// find the next utf8 glyph boundary
size_t utf8Next(const String& text, size_t index) {
  if (index >= text.length()) {
    return text.length();
  }
  size_t i = index + 1;
  while (i < text.length() &&
         (static_cast<uint8_t>(text[i]) & 0xC0) == 0x80) {
    ++i;
  }
  return i;
}

String twoDigit(int value) {
  char buffer[4];
  snprintf(buffer, sizeof(buffer), "%02d", value);
  return String(buffer);
}

// append a json-escaped string
void appendEscaped(String& out, const String& value) {
  for (size_t i = 0; i < value.length(); ++i) {
    char c = value[i];
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        out += c;
        break;
    }
  }
}

// state names used by logs and the mirror
const char* kStateNames[] = {
    "provisioning", "connecting", "user_menu",   "device_menu",
    "rejection",    "warning",    "brightness",  "volume",
    "led_state",    "splash",     "link_down",   "status",
    "lockout",
};

}  

// look up the name for a state
const char* DisplayService::stateName(State state) {
  const int index = static_cast<int>(state);
  if (index < 0 || index >= kStateCount) {
    return "status";
  }
  return kStateNames[index];
}

// parse a state name
bool DisplayService::stateFromName(const String& name, State& out) {
  for (int i = 0; i < kStateCount; ++i) {
    if (name == kStateNames[i]) {
      out = static_cast<State>(i);
      return true;
    }
  }
  return false;
}

// connect the services and start the panel
void DisplayService::begin(LogService& log, const Identity& identity,
                           ConfigStore& config, NetworkService& network,
                           SlotStore& slots, Registries& registries,
                           SelectionStore& selections, ReaderService& reader,
                           TagService& tag_service, const char* ap_password) {
  log_ = &log;
  identity_ = &identity;
  config_ = &config;
  network_ = &network;
  slots_ = &slots;
  registries_ = &registries;
  selections_ = &selections;
  reader_ = &reader;
  tag_service_ = &tag_service;
  snprintf(ap_password_, sizeof(ap_password_), "%s",
           ap_password != nullptr ? ap_password : "");

  log.info("DISP", "I2C SDA=GPIO4 SCL=GPIO5 400 kHz, SSD1306 0x%02X",
           kDisplayAddress);

  // open the i2c bus
  if (!Wire.begin(4, 5, 400000)) {
    log.error("DISP", "Wire.begin(4,5,400000) failed");
  }
  Wire.setClock(400000);

  // probe the bus for the panel
  scanBus();

  // bring up the display when found
  if (i2c_found_) {
    g_display.setI2CAddress(kDisplayAddress << 1);
    g_display.setBusClock(400000);
    g_display.begin();
    g_display.setFont(kFont10);
    g_display.clearBuffer();
    g_display.sendBuffer();
    present_ = true;
    ready_ = true;
    log.info("DISP", "SSD1306 ready, full 128x64 buffer, refresh %lu ms",
             static_cast<unsigned long>(kRefreshMs));
  } else {
    present_ = false;
    ready_ = false;
    log.error("DISP",
              "SSD1306 not found at 0x%02X; display stays off, geometry mirror "
              "still renders to the buffer",
              kDisplayAddress);
  }

  // start the refresh clock
  last_refresh_ms_ = millis();
}

// scan the i2c bus
void DisplayService::scanBus() {
  String found;
  // probe each address
  for (uint8_t address = 1; address < 127; ++address) {
    Wire.beginTransmission(address);
    if (Wire.endTransmission() == 0) {
      char item[8];
      snprintf(item, sizeof(item), "0x%02X", address);
      if (found.length() > 0) {
        found += ", ";
      }
      found += item;
      if (address == kDisplayAddress) {
        i2c_found_ = true;
      }
    }
  }
  if (found.length() == 0) {
    log_->warn("DISP", "I2C scan: no devices responded");
  } else {
    log_->info("DISP", "I2C scan: %s", found.c_str());
  }
}

// periodic display update
void DisplayService::loop() {
  const uint32_t now = millis();
  // never allocate a frame when the heap is critical; keep the last frame
  if (ESP.getFreeHeap() < 8192 || ESP.getMaxAllocHeap() < 2048) {
    return;
  }
  uint32_t rev_at_capture = 0;
  uint32_t publish_ms = 0;
  bool requested = false;
  {
    // decide under the lock, but do not draw here
    StateGuard guard(__FILE__, __LINE__);
    updateSplashTrigger();
    requested =
        refresh_requested_.exchange(false, std::memory_order_relaxed);
    const bool periodic = (now - last_refresh_ms_) >= kRefreshMs;
    const bool changed = pollChanges(now);
    if (!requested && !periodic && !changed) {
      return;
    }
    // coalesce on-demand requests to about one frame per 35 ms
    if (!periodic && (now - last_refresh_ms_) < kCoalesceMs) {
      refresh_requested_.store(true, std::memory_order_relaxed);
      return;
    }
    last_interval_ms_ = last_refresh_ms_ == 0 ? 0 : now - last_refresh_ms_;
    if (requested || changed) {
      ondemand_interval_ms_ =
          last_ondemand_ms_ == 0 ? 0 : now - last_ondemand_ms_;
      last_ondemand_ms_ = now;
    }
    last_refresh_ms_ = now;
    // snapshot everything the frame needs while the lock is held
    captureInputs(now);
    rev_at_capture = inputs_.reader_revision;
    publish_ms = inputs_.reader_change_ms;
  }
  // draw from the snapshot outside the state lock
  render(now);
  ++renders_;
  // publish the mirror fields and framebuffer under a short lock
  {
    StateGuard guard(__FILE__, __LINE__);
    publishFrame();
  }
  // flush the completed buffer outside the lock
  if (ready_) {
    g_display.sendBuffer();
  }
  // temporary timing: how long a requested change took to reach the panel
  if (requested && refresh_request_ms_.load(std::memory_order_relaxed) != 0) {
    const uint32_t frame_ms =
        millis() - refresh_request_ms_.load(std::memory_order_relaxed);
    refresh_request_ms_.store(0, std::memory_order_relaxed);
    log_->info("DISP", "frame %lu ms",
               static_cast<unsigned long>(frame_ms));
  }
  // record how long the tag change took to become visible
  if (rev_at_capture != measured_rev_) {
    const uint32_t age = millis() - publish_ms;
    StateGuard guard(__FILE__, __LINE__);
    measured_rev_ = rev_at_capture;
    if (publish_ms != 0 && age <= 5000) {
      tag_visible_ms_ = age;
      mirror_.tag_visible_ms = age;
    }
  }
}

// detect a revision or link change that needs an immediate frame
bool DisplayService::pollChanges(uint32_t now) {
  (void)now;
  if (reader_->revision() != last_seen_reader_rev_) {
    return true;
  }
  if (slots_->revision() != last_seen_slots_rev_) {
    return true;
  }
  if (selections_->revision() != last_seen_selections_rev_) {
    return true;
  }
  if (config_->revision() != last_seen_config_rev_) {
    return true;
  }
  if (registries_->revision() != last_seen_registries_rev_) {
    return true;
  }
  return linkSignatureChanged();
}

// compare the link flags without consuming the change
bool DisplayService::linkSignatureChanged() {
  const bool sig[4] = {network_->connected(), network_->everConnected(),
                       network_->portalOpen(), linkDown()};
  for (int i = 0; i < 4; ++i) {
    if (sig[i] != last_link_sig_[i]) {
      return true;
    }
  }
  return false;
}

// snapshot cross-task inputs while the state lock is held
void DisplayService::captureInputs(uint32_t now) {
  (void)now;
  RenderInputs& in = inputs_;
  in.network_connected = network_->connected();
  in.network_ever_connected = network_->everConnected();
  in.network_portal_open = network_->portalOpen();
  in.network_time_synced = network_->timeSynced();
  in.link_down = linkDown();
  in.ssid = network_->ssid();
  in.ip = network_->ip();
  in.reject_tag = tag_service_->rejectTag();
  in.reject_until = tag_service_->rejectUntil();

  in.menu_open = menu_open_;
  in.menu_device = menu_device_;
  in.menu_dirty = menu_dirty_;
  in.menu_index = menu_index_;
  in.menu_start = menu_start_;
  buildMenuModel();
  in.menu = menu_model_;

  String tag;
  int slot = 0;
  String playlist;
  String name;
  in.cart_present = activeCartridge(tag, slot, playlist, name);
  in.cart_tag = tag;
  in.cart_slot = slot;
  in.cart_playlist = playlist;
  in.cart_name = name;

  bool valid = false;
  bool offline = false;
  in.user_label = selectedUserLabel(valid);
  in.user_valid = valid;
  in.device_label = selectedDeviceLabel(valid, offline);
  in.device_valid = valid;
  in.device_offline = offline;

  in.now_playing = now_playing_;
  in.command_status = command_status_;
  in.lockout_kind = lockout_kind_;
  in.lockout_line1 = lockout_line1_;
  in.lockout_line2 = lockout_line2_;
  in.active_device_name = active_device_name_;
  in.active_device_differs = active_device_differs_;
  in.shuffle_state = shuffle_state_;
  in.random_pick = random_pick_;
  in.resume_context = resume_context_;
  in.playback_state = playback_state_;
  in.tag_mode = tag_mode_;
  in.tag_override = tag_override_;
  in.playlist_override = playlist_override_;
  in.cart_presence_mode = cart_presence_mode_;
  in.cart_slide_override = cart_slide_override_;
  in.cart_kind_override = cart_kind_override_;
  in.tray_enabled = tray_enabled_;

  in.warning_code = warning_code_;
  in.warning_until = warning_until_;
  in.brightness_until = brightness_until_;
  in.volume_ramp = volume_ramp_;
  in.led_state_until = led_state_until_;
  in.led_state_on = led_state_on_;
  in.led_state_brightness = led_state_brightness_;
  in.splash_until = splash_until_;
  in.manual_splash_until = manual_splash_until_;
  in.splash_shown = splash_shown_;
  in.debug_reject_until = debug_reject_until_;
  in.debug_reject_tag = debug_reject_tag_;
  for (int i = 0; i < kStateCount; ++i) {
    in.debug_state_until[i] = debug_state_until_[i];
  }
  in.debug_link_down = debug_link_down_;
  in.spotify_unreachable = spotify_unreachable_;
  in.spotify_token_present = spotify_token_present_;
  in.spotify_unreachable_since = spotify_unreachable_since_;

  const DeviceConfig cfg = config_->config();
  in.led_brightness = cfg.led_brightness;
  in.stored_volume = cfg.storedVolumeLevel();
  in.show_cartridge_line = cfg.show_cartridge_line;
  in.repeat = cfg.repeat;

  in.reader_revision = reader_->revision();
  in.reader_change_ms = reader_->lastChangeMs();

  // mark every observed change as consumed by this frame
  last_seen_reader_rev_ = reader_->revision();
  last_seen_slots_rev_ = slots_->revision();
  last_seen_selections_rev_ = selections_->revision();
  last_seen_config_rev_ = config_->revision();
  last_seen_registries_rev_ = registries_->revision();
  last_link_sig_[0] = in.network_connected;
  last_link_sig_[1] = in.network_ever_connected;
  last_link_sig_[2] = in.network_portal_open;
  last_link_sig_[3] = in.link_down;
}

// publish render outputs and the framebuffer for the mirror
void DisplayService::publishFrame() {
  MirrorFrame& out = mirror_;
  out.state = state_;
  out.state_reason = state_reason_;
  out.active_tag = active_tag_;
  out.active_slot = active_slot_;
  out.active_playlist = active_playlist_;
  out.l1_text = l1_text_;
  out.l1_mode = l1_mode_;
  out.l1_width = l1_width_;
  out.l1_x = l1_x_;
  out.l1_scrollable = l1_scrollable_;
  out.l1_offline = l1_offline_;
  out.l2_text = l2_text_;
  out.l2_mode = l2_mode_;
  out.l2_x = l2_x_;
  out.l2_offset = l2_offset_;
  out.l2_split_active = l2_split_active_;
  out.l2_split_clip = l2_split_clip_;
  out.l2_split_icon_x = l2_split_icon_x_;
  out.l2_split_name_x = l2_split_name_x_;
  out.l2_split_name = l2_split_name_;
  out.l2_split_name_clipped = l2_split_name_clipped_;
  out.l3_user = l3_user_;
  out.l3_user_x = l3_user_x_;
  out.l3_user_clipped = l3_user_clipped_;
  out.l3_device = l3_device_;
  out.l3_device_x = l3_device_x_;
  out.l3_device_right = l3_device_right_;
  out.l3_device_offline = l3_device_offline_;
  out.l3_device_clipped = l3_device_clipped_;
  out.menu = menu_model_;
  out.icon_present = icon_present_;
  out.icon_visible = icon_visible_;
  out.icon_oy = icon_oy_;
  out.icon_t = icon_t_;
  out.icon_dir = icon_dir_;
  out.icon_kind = icon_kind_;
  out.icon_transport = icon_transport_;
  out.icon_shuffle = icon_shuffle_;
  out.icon_repeat = icon_repeat_;
  out.tray_drawn = tray_drawn_;
  out.playback_state = playback_state_;
  out.now_playing = now_playing_;
  out.command_status = command_status_;
  out.lockout_kind = lockout_kind_;
  out.lockout_line1 = lockout_line1_;
  out.lockout_line2 = lockout_line2_;
  out.playback_progress_ms = playback_progress_ms_;
  out.playback_duration_ms = playback_duration_ms_;
  out.renders = renders_;
  out.last_refresh_ms = last_refresh_ms_;
  out.interval_ms = last_interval_ms_;
  out.ondemand_interval_ms = ondemand_interval_ms_;
  const uint8_t* buffer = g_display.getBufferPtr();
  if (buffer != nullptr) {
    memcpy(out.framebuffer, buffer, sizeof(out.framebuffer));
  }
}

// show the splash once the network is ready
void DisplayService::updateSplashTrigger() {
  if (splash_shown_) {
    return;
  }
  if (!network_->connected() || !network_->timeSynced()) {
    return;
  }
  // hold the splash for a few seconds
  splash_shown_ = true;
  splash_until_ = millis() + 4000;
  requestRefresh();
  log_->info("DISP",
             "splash 4000 ms after first join and NTP sync (uptime %lu ms)",
             static_cast<unsigned long>(millis()));
}

// choose which screen has priority from the captured inputs
DisplayService::State DisplayService::resolveState(const RenderInputs& in,
                                                   const char** reason) const {
  const uint32_t now = millis();
  // collect the active states
  bool active[kStateCount] = {false};

  active[static_cast<int>(State::Provisioning)] = in.network_portal_open;
  active[static_cast<int>(State::Connecting)] =
      !in.network_connected && !in.network_ever_connected;
  active[static_cast<int>(State::UserMenu)] = in.menu_open && !in.menu_device;
  active[static_cast<int>(State::DeviceMenu)] = in.menu_open && in.menu_device;

  // merge real and debug rejection deadlines
  uint32_t reject_until = in.reject_until;
  if (static_cast<int32_t>(in.debug_reject_until - reject_until) > 0) {
    reject_until = in.debug_reject_until;
  }
  // service and timer driven states
  active[static_cast<int>(State::Rejection)] = deadlineActive(now, reject_until);
  active[static_cast<int>(State::Warning)] = deadlineActive(now, in.warning_until);
  active[static_cast<int>(State::Brightness)] =
      deadlineActive(now, in.brightness_until);
  active[static_cast<int>(State::Volume)] = in.volume_ramp;
  active[static_cast<int>(State::LedState)] =
      deadlineActive(now, in.led_state_until);
  active[static_cast<int>(State::Splash)] = deadlineActive(now, in.splash_until);
  active[static_cast<int>(State::LinkDown)] = in.link_down;
  active[static_cast<int>(State::Status)] = true;
  active[static_cast<int>(State::Lockout)] = in.lockout_kind != 0;

  // debug overrides force states on
  for (int i = 0; i < kStateCount; ++i) {
    if (deadlineActive(now, in.debug_state_until[i])) {
      active[i] = true;
    }
  }

  // the lockout screen outranks menus, warnings and every timed overlay, but
  // never hides provisioning or the initial connection screen
  if (active[static_cast<int>(State::Lockout)] &&
      !active[static_cast<int>(State::Provisioning)] &&
      !active[static_cast<int>(State::Connecting)]) {
    if (reason != nullptr) {
      *reason = "lockout";
    }
    return State::Lockout;
  }

  // a manual Random+Repeat splash outranks menus and other timed screens
  if (deadlineActive(now, in.manual_splash_until)) {
    if (reason != nullptr) {
      *reason = "splash";
    }
    return State::Splash;
  }

  for (int i = 0; i < kStateCount; ++i) {
    // return the first active state
    if (active[i]) {
      if (reason != nullptr) {
        *reason = kStateNames[i];
      }
      return static_cast<State>(i);
    }
  }
  if (reason != nullptr) {
    *reason = "status";
  }
  return State::Status;
}

bool DisplayService::linkDown() const {
  StateGuard guard(__FILE__, __LINE__);
  // wifi dropped after a connection
  if (!network_->connected() && network_->everConnected()) {
    return true;
  }
  // debug override
  if (debug_link_down_) {
    return true;
  }
  // a Spotify outage never maps to the link-down screen; the status screen
  // stays visible and the Wi-Fi/link state is the only spinner trigger
  return false;
}

void DisplayService::setDebugLinkDown(bool down) {
  StateGuard guard(__FILE__, __LINE__);
  debug_link_down_ = down;
  requestRefresh();
  log_->debug("DISP", "debug link-down %s", down ? "on" : "off");
}

// track spotify reachability with a timer
void DisplayService::setSpotifyUnreachable(bool unreachable,
                                           bool token_present) {
  StateGuard guard(__FILE__, __LINE__);
  if (unreachable && (!spotify_unreachable_ || token_present != spotify_token_present_)) {
    spotify_unreachable_since_ = millis();
  }
  spotify_unreachable_ = unreachable;
  spotify_token_present_ = token_present;
  if (!unreachable) {
    spotify_unreachable_since_ = 0;
  }
  requestRefresh();
  log_->debug("DISP", "debug spotify unreachable=%s token=%s",
             unreachable ? "yes" : "no", token_present ? "yes" : "no");
}

// fake an older spotify outage
void DisplayService::backdateSpotifyUnreachable(uint32_t seconds) {
  StateGuard guard(__FILE__, __LINE__);
  if (!spotify_unreachable_) {
    return;
  }
  // push the start past the link down threshold
  spotify_unreachable_since_ = millis() - (60000UL + seconds * 1000UL);
  requestRefresh();
  log_->debug("DISP", "debug spotify unreachable backdated %lu s",
             static_cast<unsigned long>(seconds));
}

// force timed debug states
void DisplayService::debugActivate(State state, uint32_t duration_ms) {
  StateGuard guard(__FILE__, __LINE__);
  const int index = static_cast<int>(state);
  // ignore unknown states
  if (index < 0 || index >= kStateCount) {
    return;
  }
  // keep debug states from expiring at once
  if (duration_ms == 0) {
    duration_ms = 1;
  }
  debug_state_until_[index] = millis() + duration_ms;
  requestRefresh();
  log_->debug("DISP", "debug activate %s for %lu ms", stateName(state),
             static_cast<unsigned long>(duration_ms));
}

// clear every debug state
void DisplayService::debugClearStates() {
  StateGuard guard(__FILE__, __LINE__);
  for (int i = 0; i < kStateCount; ++i) {
    debug_state_until_[i] = 0;
  }
  requestRefresh();
  log_->debug("DISP", "debug states cleared");
}

void DisplayService::debugSetRejection(const String& tag, uint32_t duration_ms) {
  StateGuard guard(__FILE__, __LINE__);
  debug_reject_tag_ = tag;
  debug_reject_until_ = millis() + (duration_ms == 0 ? 3000 : duration_ms);
  requestRefresh();
  log_->debug("DISP", "debug rejection '%s' for %lu ms", tag.c_str(),
             static_cast<unsigned long>(duration_ms));
}

void DisplayService::debugClearRejection() {
  StateGuard guard(__FILE__, __LINE__);
  debug_reject_tag_ = "";
  debug_reject_until_ = 0;
  requestRefresh();
}

void DisplayService::debugSetTagMode(const String& mode, const String& uid) {
  StateGuard guard(__FILE__, __LINE__);
  tag_mode_ = mode;
  tag_override_ = uid;
  requestRefresh();
  log_->debug("DISP", "debug tag mode '%s' uid '%s'", mode.c_str(),
             uid.c_str());
}

void DisplayService::debugSetPlaylistOverride(const String& playlist) {
  StateGuard guard(__FILE__, __LINE__);
  playlist_override_ = playlist;
  requestRefresh();
}

void DisplayService::debugSetCartridgePresence(const String& mode) {
  StateGuard guard(__FILE__, __LINE__);
  cart_presence_mode_ = mode;
  requestRefresh();
  log_->debug("DISP", "debug cartridge presence '%s'", mode.c_str());
}

void DisplayService::debugSetCartridgeSlide(int offset) {
  StateGuard guard(__FILE__, __LINE__);
  cart_slide_override_ = offset;
  requestRefresh();
}

void DisplayService::debugSetCartridgeKind(int kind) {
  StateGuard guard(__FILE__, __LINE__);
  cart_kind_override_ = kind;
  requestRefresh();
}

void DisplayService::debugSetTrayVisible(bool visible) {
  StateGuard guard(__FILE__, __LINE__);
  tray_enabled_ = visible;
  requestRefresh();
  log_->debug("DISP", "debug tray %s", visible ? "on" : "off");
}

// store the random pick for the status line
void DisplayService::setRandomPick(const String& text) {
  StateGuard guard(__FILE__, __LINE__);
  random_pick_ = text;
  requestRefresh();
}

// status line setters shared with playback and the tag tasks
void DisplayService::setNowPlaying(const String& text) {
  StateGuard guard(__FILE__, __LINE__);
  now_playing_ = text;
  requestRefresh();
}

void DisplayService::setCommandStatus(const String& text) {
  StateGuard guard(__FILE__, __LINE__);
  if (command_status_ == text) {
    return;
  }
  command_status_ = text;
  requestRefresh();
}

// full-screen reader lockout; both text parts are fixed for this entry
void DisplayService::setLockout(uint8_t kind, const String& line1,
                                const String& line2) {
  StateGuard guard(__FILE__, __LINE__);
  if (lockout_kind_ == kind && lockout_line1_ == line1 &&
      lockout_line2_ == line2) {
    return;
  }
  lockout_kind_ = kind;
  lockout_line1_ = line1;
  lockout_line2_ = line2;
  requestRefresh();
  log_->debug("DISP", "lockout kind %u: %s / %s", static_cast<unsigned>(kind),
              line1.c_str(), line2.c_str());
}

void DisplayService::clearLockout() {
  StateGuard guard(__FILE__, __LINE__);
  if (lockout_kind_ == 0 && lockout_line1_.length() == 0 &&
      lockout_line2_.length() == 0) {
    return;
  }
  lockout_kind_ = 0;
  lockout_line1_ = "";
  lockout_line2_ = "";
  requestRefresh();
  log_->debug("DISP", "lockout cleared");
}

void DisplayService::setPlaybackProgress(long progress_ms, long duration_ms) {
  StateGuard guard(__FILE__, __LINE__);
  playback_progress_ms_ = progress_ms;
  playback_duration_ms_ = duration_ms;
  requestRefresh();
}

void DisplayService::setResumeContext(const String& text) {
  StateGuard guard(__FILE__, __LINE__);
  resume_context_ = text;
  requestRefresh();
}

void DisplayService::setPlaybackState(const String& text) {
  StateGuard guard(__FILE__, __LINE__);
  playback_state_ = text;
  requestRefresh();
}

void DisplayService::setShuffleState(uint8_t state) {
  StateGuard guard(__FILE__, __LINE__);
  if (shuffle_state_ == state) {
    return;
  }
  shuffle_state_ = state;
  requestRefresh();
}

void DisplayService::setActivePlaybackDevice(const String& name, bool differs) {
  StateGuard guard(__FILE__, __LINE__);
  if (active_device_name_ == name && active_device_differs_ == differs) {
    return;
  }
  active_device_name_ = name;
  active_device_differs_ = differs;
  requestRefresh();
}

// menu getters read by the button and debug paths
bool DisplayService::menuOpen() const {
  StateGuard guard(__FILE__, __LINE__);
  return menu_open_;
}

bool DisplayService::menuIsDevice() const {
  StateGuard guard(__FILE__, __LINE__);
  return menu_device_;
}

void DisplayService::showWarning(int code, bool force) {
  StateGuard guard(__FILE__, __LINE__);
  // ignore unknown warning codes
  if (code < 0 || code > 1) {
    return;
  }
  const uint32_t now = millis();
  // rate limit repeats unless forced
  if (!force && warning_seen_[code] &&
      now - warning_last_ms_[code] < 30000UL) {
    log_->debug("DISP", "warning %d suppressed (%lu ms since last)", code,
               static_cast<unsigned long>(now - warning_last_ms_[code]));
    return;
  }
  // arm the warning timer
  warning_code_ = static_cast<uint8_t>(code);
  warning_until_ = now + 4000;
  warning_seen_[code] = true;
  warning_last_ms_[code] = now;
  requestRefresh();
  log_->debug("DISP", "warning %d '%s' for 4000 ms", code,
             code == 0 ? "No device selected" : "Device unavailable");
}

void DisplayService::dismissWarning() {
  StateGuard guard(__FILE__, __LINE__);
  warning_until_ = 0;
  requestRefresh();
  log_->debug("DISP", "warning dismissed");
}

bool DisplayService::warningActive() const {
  StateGuard guard(__FILE__, __LINE__);
  return deadlineActive(millis(), warning_until_);
}

void DisplayService::showBrightness(uint32_t duration_ms) {
  StateGuard guard(__FILE__, __LINE__);
  brightness_until_ = millis() + duration_ms;
  requestRefresh();
}

// show the LED on/off confirmation for a short time
void DisplayService::showLedState(bool on, uint8_t brightness,
                                  uint32_t duration_ms) {
  StateGuard guard(__FILE__, __LINE__);
  led_state_on_ = on;
  led_state_brightness_ = brightness > 100 ? 100 : brightness;
  led_state_until_ = millis() + duration_ms;
  requestRefresh();
  log_->debug("DISP", "LED state screen %s %u%% for %lu ms",
              on ? "on" : "off",
              static_cast<unsigned>(led_state_brightness_),
              static_cast<unsigned long>(duration_ms));
}

// track manual volume ramping
void DisplayService::setVolumeRampActive(bool active) {
  StateGuard guard(__FILE__, __LINE__);
  volume_ramp_ = active;
  requestRefresh();
}

// show the splash, optionally above the normal screens while a button is held
void DisplayService::showSplash(uint32_t duration_ms) {
  StateGuard guard(__FILE__, __LINE__);
  splash_until_ = millis() + duration_ms;
  // a manual splash (Play hold) outranks menus; the boot splash does not set
  // this field and keeps the normal priority
  manual_splash_until_ = splash_until_;
  requestRefresh();
}





int DisplayService::selectedNumber(const String& value, int max) const {
  int number = 0;
  bool canonical = false;
  if (!SelectionStore::parseNumber(value, max, number, canonical)) {
    return -1;
  }
  return number;
}

bool DisplayService::openMenu(bool device) {
  StateGuard guard(__FILE__, __LINE__);
  menu_device_ = device;
  const int count = device ? Registries::kDeviceCount : Registries::kUserCount;
  int first = -1;
  int selected = -1;
  const String selection = device ? selections_->device() : selections_->user();
  const int number = selectedNumber(selection, count);
  if (number > 0) {
    selected = number - 1;
  }
  // find the first populated entry and whether the saved selection is usable
  bool selected_populated = false;
  for (int i = 0; i < count; ++i) {
    const bool used = device ? registries_->deviceAt(i).used()
                             : registries_->userAt(i).used();
    if (!used) {
      continue;
    }
    if (first < 0) {
      first = i;
    }
    if (i == selected) {
      selected_populated = true;
    }
  }
  if (first < 0) {
    menu_open_ = false;
    menu_index_ = -1;
    log_->debug("MENU", "%s no entries, not opened", device ? "device" : "user");
    return false;
  }

  // center the saved selection when it is populated, otherwise center the first
  // populated entry; a menu opened without moving stays clean
  menu_index_ = selected_populated ? selected : first;
  menu_start_ = menu_index_;
  menu_dirty_ = false;
  menu_open_ = true;
  requestRefresh();
  log_->debug("MENU", "%s open start=%d", device ? "device" : "user",
             menu_index_ >= 0 ? menu_index_ + 1 : 0);
  return true;
}

// move one populated entry, without wrapping at either end
bool DisplayService::scrollMenu(int direction) {
  StateGuard guard(__FILE__, __LINE__);
  if (!menu_open_ || direction == 0) {
    return false;
  }
  const int count = menu_device_ ? Registries::kDeviceCount
                                 : Registries::kUserCount;
  const int step = direction > 0 ? 1 : -1;
  const auto used = [&](int index) {
    return menu_device_ ? registries_->deviceAt(index).used()
                        : registries_->userAt(index).used();
  };

  // no current selection: pick the first populated entry in this direction
  if (menu_index_ < 0) {
    const int start = step > 0 ? 0 : count - 1;
    for (int i = start; i >= 0 && i < count; i += step) {
      if (!used(i)) {
        continue;
      }
      menu_index_ = i;
      menu_dirty_ = menu_index_ != menu_start_;
      requestRefresh();
      log_->debug("MENU", "%s move %d", menu_device_ ? "device" : "user", i + 1);
      return true;
    }
    return false;
  }

  // step to the next populated entry only; do not wrap
  for (int i = menu_index_ + step; i >= 0 && i < count; i += step) {
    if (!used(i)) {
      continue;
    }
    menu_index_ = i;
    menu_dirty_ = menu_index_ != menu_start_;
    requestRefresh();
    log_->debug("MENU", "%s move %d", menu_device_ ? "device" : "user", i + 1);
    return true;
  }
  return false;
}

bool DisplayService::commitMenu() {
  StateGuard guard(__FILE__, __LINE__);
  if (!menu_open_) {
    return false;
  }
  // close the menu before committing
  const bool device = menu_device_;
  const int index = menu_index_;
  const bool dirty = menu_dirty_;
  menu_open_ = false;
  menu_dirty_ = false;
  requestRefresh();
  const int count = device ? Registries::kDeviceCount : Registries::kUserCount;
  // ignore unchanged or invalid selections
  if (!dirty || index < 0 || index >= count) {
    log_->debug("MENU", "%s no commit", device ? "device" : "user");
    return false;
  }
  // skip empty entries
  const bool used = device ? registries_->deviceAt(index).used()
                           : registries_->userAt(index).used();
  if (!used) {
    log_->debug("MENU", "%s no commit (empty entry)", device ? "device" : "user");
    return false;
  }
  const String value = twoDigit(index + 1);
  if (device) {
    selections_->setDevice(value, nullptr, "menu");
  } else {
    selections_->setUser(value, nullptr, "menu");
  }
  log_->debug("MENU", "%s commit %d", device ? "device" : "user", index + 1);
  return true;
}

// close the menu without committing
void DisplayService::closeMenu() {
  StateGuard guard(__FILE__, __LINE__);
  if (menu_open_) {
    log_->debug("MENU", "%s closed", menu_device_ ? "device" : "user");
  }
  menu_open_ = false;
  menu_dirty_ = false;
  requestRefresh();
}

// build the visible menu rows: the selected entry always sits in row 2
void DisplayService::buildMenuModel() {
  menu_model_ = MenuModel();
  menu_model_.open = menu_open_;
  menu_model_.device = menu_device_;
  menu_model_.dirty = menu_dirty_;
  menu_model_.selected = 0;
  menu_model_.start = menu_start_ >= 0 ? menu_start_ + 1 : 0;

  // fixed row geometry: contrasting fonts and non-overlapping tops
  const int row_y[5] = {1, 10, 24, 41, 56};
  const int row_font_px[5] = {7, 13, 15, 13, 7};
  const uint8_t* row_fonts[5] = {kFont7, kFont13, kFont15B, kFont13, kFont7};
  for (int row = 0; row < 5; ++row) {
    MenuRow& out = menu_model_.rows[row];
    out.row = row;
    out.y = row_y[row];
    out.font_px = row_font_px[row];
    out.blank = true;
    out.index = 0;
    out.badge_x = 26;
    out.name_x = 26;
  }
  if (!menu_open_) {
    return;
  }

  const int count = menu_device_ ? Registries::kDeviceCount
                                 : Registries::kUserCount;
  std::vector<int> populated;
  populated.reserve(count);
  for (int i = 0; i < count; ++i) {
    const bool used = menu_device_ ? registries_->deviceAt(i).used()
                                   : registries_->userAt(i).used();
    if (used) {
      populated.push_back(i);
    }
  }
  menu_model_.count = static_cast<int>(populated.size());
  if (populated.empty()) {
    return;
  }

  // locate the selected entry in the populated list
  int position = -1;
  for (size_t k = 0; k < populated.size(); ++k) {
    if (populated[k] == menu_index_) {
      position = static_cast<int>(k);
      break;
    }
  }
  // the open path always selects a populated entry; fall back to the first
  // entry for display if the state was changed externally
  if (position < 0) {
    position = 0;
  }
  menu_model_.selected = populated[position] + 1;

  // row 2 is the fixed center; rows above and below follow the list order and
  // stay blank past either end
  int row_index[5] = {-1, -1, -1, -1, -1};
  row_index[2] = populated[position];
  if (position >= 1) {
    row_index[1] = populated[position - 1];
  }
  if (position >= 2) {
    row_index[0] = populated[position - 2];
  }
  if (position + 1 < static_cast<int>(populated.size())) {
    row_index[3] = populated[position + 1];
  }
  if (position + 2 < static_cast<int>(populated.size())) {
    row_index[4] = populated[position + 2];
  }

  // fill only the populated rows; empty rows stay completely blank
  for (int row = 0; row < 5; ++row) {
    const int index = row_index[row];
    if (index < 0) {
      continue;
    }
    MenuRow& out = menu_model_.rows[row];
    out.blank = false;
    out.index = index + 1;
    out.offline =
        menu_device_ && registries_->deviceAt(index).last_seen_day != 0;
    if (menu_device_) {
      out.name = registries_->deviceAt(index).displayName();
    } else {
      const UserRecord& user = registries_->userAt(index);
      out.name = user.label[0] != '\0' ? user.label : user.account;
    }
    // measure the selector with this row's font so larger digits never clip
    // or collide with the badge or name
    const int selector_end =
        10 + textWidth(row_fonts[row], twoDigit(out.index));
    out.badge_x = selector_end + 2;
    const int level = row == 2 ? 0 : 1;
    out.name_x = out.badge_x + (out.offline ? zzWidth(level) + 2 : 0);
  }
}





// measure text in a font
int DisplayService::textWidth(const uint8_t* font, const String& text) {
  g_display.setFont(font);
  return static_cast<int>(g_display.getUTF8Width(text.c_str()));
}

int DisplayService::textWidth(const uint8_t* font, const char* text) {
  g_display.setFont(font);
  return static_cast<int>(g_display.getUTF8Width(text));
}

String DisplayService::fitText(const String& text, const uint8_t* font,
                               int max_width, bool& clipped) {
  clipped = false;
  if (textWidth(font, text) <= max_width) {
    return text;
  }
  String shown = text;
  while (shown.length() > 0) {
    String candidate = shown;
    candidate += "..";
    if (textWidth(font, candidate) <= max_width) {
      clipped = true;
      return candidate;
    }
    popUtf8(shown);
  }
  clipped = true;
  return String();
}

// draw text from its top edge
void DisplayService::textTop(int x, int top, const uint8_t* font,
                             const String& text) {
  if (text.length() == 0 || x >= kWidth) {
    return;
  }
  g_display.setFont(font);
  g_display.drawUTF8(static_cast<u8g2_uint_t>(x),
                     static_cast<u8g2_uint_t>(top + g_display.getAscent()),
                     text.c_str());
}

void DisplayService::textTop(int x, int top, const uint8_t* font,
                             const char* text) {
  if (text == nullptr || text[0] == '\0' || x >= kWidth) {
    return;
  }
  g_display.setFont(font);
  g_display.drawUTF8(static_cast<u8g2_uint_t>(x),
                     static_cast<u8g2_uint_t>(top + g_display.getAscent()),
                     text);
}

// draw centered text
void DisplayService::textTopCenter(int top, const uint8_t* font,
                                   const String& text) {
  const int width = textWidth(font, text);
  int x = (kWidth - width) / 2;
  if (x < 0) {
    x = 0;
  }
  textTop(x, top, font, text);
}

// draw right aligned text
void DisplayService::textTopRight(int right, int top, const uint8_t* font,
                                  const String& text) {
  const int width = textWidth(font, text);
  textTop(right - width, top, font, text);
}

// drop the last utf8 character
void DisplayService::popUtf8(String& text) {
  if (text.length() == 0) {
    return;
  }
  int i = static_cast<int>(text.length()) - 1;
  while (i > 0 && (static_cast<uint8_t>(text[i]) & 0xC0) == 0x80) {
    --i;
  }
  text.remove(i);
}

// measure the offline zz marker
int DisplayService::zzWidth(int level) {
  const uint8_t* z_font = level == 0 ? kFont10 : kFont9;
  const uint8_t* zz_font = level == 0 ? kFont9 : kFont8;
  return textWidth(z_font, "Z") + 1 + textWidth(zz_font, "z") + 3;
}

// draw the offline zz marker
void DisplayService::drawZz(int x, int top, int level) {
  const uint8_t* z_font = level == 0 ? kFont10 : kFont9;
  const uint8_t* zz_font = level == 0 ? kFont9 : kFont8;
  const int z_width = textWidth(z_font, "Z");
  drawScrolledString(top, z_font, "Z", x);
  drawScrolledString(top + 1, zz_font, "z", x + z_width + 1);
}





// draw text that scrolls horizontally
void DisplayService::drawScrolledString(int top, const uint8_t* font,
                                        const String& text, int x) {
  if (text.length() == 0 || x >= kWidth) {
    return;
  }
  g_display.setFont(font);
  // skip glyphs that scrolled off the left edge
  size_t index = 0;
  int pen = 0;
  while (index < text.length()) {
    const size_t next = utf8Next(text, index);
    const String glyph = text.substring(index, next);
    const int width = textWidth(font, glyph);
    if (x + pen + width > 0) {
      break;
    }
    pen += width;
    index = next;
  }
  // nothing left to draw
  if (index >= text.length()) {
    return;
  }

  // draw the visible remainder in one pass
  int draw_x = x + pen;
  g_display.setFont(font);
  const int baseline = top + static_cast<int>(g_display.getAscent());
  if (draw_x >= 0) {
    g_display.drawUTF8(static_cast<u8g2_uint_t>(draw_x),
                       static_cast<u8g2_uint_t>(baseline),
                       text.substring(index).c_str());
    return;
  }

  // handle a glyph split across the left edge
  const size_t next = utf8Next(text, index);
  const String glyph = text.substring(index, next);
  const int glyph_width = textWidth(font, glyph);
  const int glyph_top = top;
  const int glyph_height =
      static_cast<int>(g_display.getAscent()) -
      static_cast<int>(g_display.getDescent());
  // bail out on glyphs too large to shift
  if (glyph_width <= 0 || glyph_width > 32 || glyph_height <= 0 ||
      glyph_height > 32) {
    if (draw_x + glyph_width > 0) {
      g_display.drawUTF8(
          static_cast<u8g2_uint_t>(draw_x + glyph_width),
          static_cast<u8g2_uint_t>(baseline), text.substring(next).c_str());
    }
    return;
  }

  
  
  // capture and redraw the partial glyph
  g_display.setFont(font);
  g_display.drawUTF8(0, static_cast<u8g2_uint_t>(baseline), glyph.c_str());
  uint8_t bits[32][32];
  uint8_t* buffer = g_display.getBufferPtr();
  // copy the glyph pixels into a scratch buffer
  for (int row = 0; row < glyph_height; ++row) {
    for (int col = 0; col < glyph_width; ++col) {
      const int py = glyph_top + row;
      const int px = col;
      const int index_byte = (py >> 3) * kWidth + px;
      const uint8_t mask = static_cast<uint8_t>(1U << (py & 7));
      if (px >= 0 && px < kWidth && py >= 0 && py < kHeight) {
        bits[row][col] = (buffer[index_byte] & mask) ? 1 : 0;
      } else {
        bits[row][col] = 0;
      }
    }
  }
  for (int row = 0; row < glyph_height; ++row) {
    for (int col = 0; col < glyph_width; ++col) {
      const int py = glyph_top + row;
      const int px = col;
      if (px < 0 || px >= kWidth || py < 0 || py >= kHeight) {
        continue;
      }
      const int index_byte = (py >> 3) * kWidth + px;
      const uint8_t mask = static_cast<uint8_t>(1U << (py & 7));
      if (bits[row][col]) {
        buffer[index_byte] |= mask;
      } else {
        buffer[index_byte] &= static_cast<uint8_t>(~mask);
      }
    }
  }
  // draw the glyph at its shifted position
  for (int row = 0; row < glyph_height; ++row) {
    for (int col = 0; col < glyph_width; ++col) {
      if (!bits[row][col]) {
        continue;
      }
      const int px = draw_x + col;
      const int py = glyph_top + row;
      if (px < 0 || px >= kWidth || py < 0 || py >= kHeight) {
        continue;
      }
      const int index_byte = (py >> 3) * kWidth + px;
      buffer[index_byte] |= static_cast<uint8_t>(1U << (py & 7));
    }
  }
  // draw the rest of the string
  if (next < text.length()) {
    g_display.drawUTF8(
        static_cast<u8g2_uint_t>(draw_x + glyph_width),
        static_cast<u8g2_uint_t>(baseline), text.substring(next).c_str());
  }
}





// render one frame
void DisplayService::render(uint32_t now) {
  // resolve which screen to show from the captured snapshot
  const char* reason = "status";
  const State next = resolveState(inputs_, &reason);
  if (next != state_) {
    log_->info("DISP", "state %s -> %s", stateName(state_), stateName(next));
    state_ = next;
  }
  state_reason_ = reason;

  // reset the mirror text state
  l1_text_ = "";
  l1_mode_ = "";
  l1_width_ = 0;
  l1_x_ = 0;
  l1_scrollable_ = false;
  l1_offline_ = false;
  l2_text_ = "";
  l2_mode_ = "";
  l2_x_ = 0;
  l2_offset_ = 0;
  l3_user_ = "";
  l3_user_x_ = 0;
  l3_user_clipped_ = false;
  l3_device_ = "";
  l3_device_x_ = 0;
  l3_device_right_ = false;
  l3_device_offline_ = false;
  l3_device_clipped_ = false;

  g_display.clearBuffer();
  g_display.setDrawColor(1);
  g_display.setMaxClipWindow();

  switch (state_) {
    case State::Provisioning:
      renderProvisioning();
      break;
    case State::Connecting:
      renderConnecting();
      break;
    case State::UserMenu:
    case State::DeviceMenu:
      renderMenu();
      break;
    case State::Rejection:
      renderRejection();
      break;
    case State::Warning:
      renderWarning();
      break;
    case State::Brightness:
      renderBrightness();
      break;
    case State::Volume:
      renderVolume();
      break;
    case State::LedState:
      renderLedState();
      break;
    case State::Splash:
      renderSplash();
      break;
    case State::LinkDown:
      renderLinkDown();
      break;
    case State::Lockout:
      renderLockout(now);
      break;
    case State::Status:
    default:
      renderStatus(now);
      break;
  }

  // finish the frame; loop() flushes it outside the state lock
  g_display.setMaxClipWindow();
  g_display.setDrawColor(1);
}

// wifi setup credentials for the user
void DisplayService::renderProvisioning() {
  const String device = identity_->apSsid();
  textTop(0, 0, kFont10, "Wi-Fi setup");
  g_display.drawLine(0, 13, 127, 13);
  textTop(0, 16, kFont8, "SSID");
  textTop(0, 25, kFont8, device);
  textTop(0, 37, kFont8, "PASS");
  textTop(0, 46, kFont8, ap_password_);
  textTop(0, 56, kFont8, "192.168.4.1");
}

// connecting progress and ssid
void DisplayService::renderConnecting() {
  textTop(0, 0, kFont10, "Connecting...");
  g_display.drawLine(0, 13, 127, 13);
  textTop(0, 16, kFont8, "SSID");
  String ssid = inputs_.ssid;
  if (ssid.length() == 0) {
    ssid = "(none)";
  }
  textTop(0, 25, kFont8, ssid);
  textTop(0, 42, kFont8, "Please wait");
}

// scrolled menu of entries with the selected row fixed in the center
void DisplayService::renderMenu() {
  const MenuModel& model = inputs_.menu;
  // contrasting fonts: small outside, medium next to center, bold center
  const uint8_t* row_fonts[5] = {kFont7, kFont13, kFont15B, kFont13, kFont7};
  const bool has_selection = model.selected > 0;
  for (int row = 0; row < 5; ++row) {
    const MenuRow& item = model.rows[row];
    // blank slots draw nothing at all
    if (item.blank) {
      continue;
    }
    const uint8_t* font = row_fonts[row];
    textTop(10, item.y, font, twoDigit(item.index));
    if (item.offline) {
      drawZz(item.badge_x, item.y, row == 2 ? 0 : 1);
    }
    if (item.name.length() > 0) {
      textTop(item.name_x, item.y, font, item.name);
    }
    // mark the selected row in the fixed center slot
    if (row == 2 && has_selection) {
      g_display.drawDisc(4, item.y + 7, 2);
    }
  }
}

// rejected tag and the reason
void DisplayService::renderRejection() {
  String tag = inputs_.reject_tag;
  if (static_cast<int32_t>(inputs_.debug_reject_until - inputs_.reject_until) >
      0) {
    tag = inputs_.debug_reject_tag;
  }
  textTopCenter(20, kFont10, "No free slot");
  textTopCenter(38, kFont8, tag);
}

// framed warning message
void DisplayService::renderWarning() {
  g_display.drawFrame(0, 0, 128, 64);
  const char* message =
      inputs_.warning_code == 0 ? "No device selected" : "Device unavailable";
  textTopCenter(26, kFont10, message);
}

// brightness bar with percent
void DisplayService::renderBrightness() {
  const String title = String(identity_->deviceName()) + ".local";
  // host name header
  textTopCenter(0, kFont10, title);
  g_display.drawLine(0, 13, 127, 13);
  textTopCenter(18, kFont10, "Brightness");
  g_display.drawFrame(8, 34, 112, 14);
  float level = static_cast<float>(inputs_.led_brightness) / 100.0f;
  if (level < 0.0f) {
    level = 0.0f;
  }
  if (level > 1.0f) {
    level = 1.0f;
  }
  const int fill = static_cast<int>(level * 108.0f + 0.5f);
  if (fill > 0) {
    g_display.drawBox(10, 36, fill, 10);
  }
  // percent label
  char percent[8];
  snprintf(percent, sizeof(percent), "%d%%",
           static_cast<int>(inputs_.led_brightness + 0.5f));
  textTopCenter(51, kFont10, percent);
}

// volume bar with percent
void DisplayService::renderVolume() {
  const String title = String(identity_->deviceName()) + ".local";
  textTopCenter(0, kFont10, title);
  g_display.drawLine(0, 13, 127, 13);
  textTopCenter(18, kFont10, "Volume");
  g_display.drawFrame(8, 34, 112, 14);
  // sanitize the stored level
  float level = inputs_.stored_volume;
  if (isnan(level)) {
    level = 0.5f;
  }
  if (level < 0.0f) {
    level = 0.0f;
  }
  if (level > 1.0f) {
    level = 1.0f;
  }
  // size the bar fill
  const int fill = static_cast<int>(level * 108.0f + 0.5f);
  if (fill > 0) {
    g_display.drawBox(10, 36, fill, 10);
  }
  // percent label
  char percent[8];
  snprintf(percent, sizeof(percent), "%d%%",
           static_cast<int>(level * 100.0f + 0.5f));
  textTopCenter(51, kFont10, percent);
}

// LED on/off confirmation with the configured brightness
void DisplayService::renderLedState() {
  const String title = String(identity_->deviceName()) + ".local";
  textTopCenter(0, kFont10, title);
  g_display.drawLine(0, 13, 127, 13);
  textTopCenter(18, kFont12, "LEDs");
  char state[16];
  if (inputs_.led_state_on) {
    snprintf(state, sizeof(state), "On %u%%",
             static_cast<unsigned>(inputs_.led_state_brightness));
  } else {
    snprintf(state, sizeof(state), "Off");
  }
  textTopCenter(40, kFont10, state);
}

// host, ip and version at boot
void DisplayService::renderSplash() {
  const String host = String(identity_->deviceName()) + ".local";
  const String url = String("http://") + inputs_.ip + "/";
  // keep the three lines centred and never clip the url
  const uint8_t* url_font = textWidth(kFont10, url) > kWidth ? kFont8 : kFont10;
  textTopCenter(18, kFont10, host);
  textTopCenter(34, url_font, url);
  textTopCenter(50, kFont8, String("v") + JUKIFY_VERSION);
}

// animated connection lost notice: spinner only, no logo or caption
void DisplayService::renderLinkDown() {
  const int cx = 64;
  const int cy = 32;
  const int radius = 16;
  constexpr int kPositions = 16;
  // 16 positions at 62.5 ms each keeps one revolution at about one second
  const int phase =
      static_cast<int>((millis() * kPositions / 1000UL) % kPositions);
  for (int k = 0; k < kPositions; ++k) {
    const int index = (phase - k + kPositions) % kPositions;
    // longer trail scaled for 16 steps: one head, three shoulders, tail
    const int dot = (k == 0) ? 3 : (k <= 3 ? 2 : 1);
    const float angle =
        static_cast<float>(index) * 0.3926991f;  // 2*pi/16
    const int x = cx + static_cast<int>(lroundf(radius * cosf(angle)));
    const int y = cy + static_cast<int>(lroundf(radius * sinf(angle)));
    g_display.drawDisc(x, y, dot);
  }
}

bool DisplayService::activeCartridge(String& tag, int& slot, String& playlist,
                                     String& name) const {
  tag = "";
  slot = 0;
  playlist = "";
  name = "";
  bool present = false;
  if (tag_mode_ == "none") {
    present = false;
  } else if (tag_mode_ == "uid") {
    tag = tag_override_;
    present = tag.length() > 0;
  } else {
    tag = reader_->tag1();
    present = tag.length() > 0;
  }
  if (!present) {
    return false;
  }
  // look up the slot for this tag
  int index = -1;
  if (slots_->findByUid(tag, index)) {
    slot = index + 1;
    name = slots_->at(index).name;
    playlist = slots_->at(index).playlist;
  }
  if (playlist_override_.length() > 0) {
    playlist = playlist_override_;
  }
  return true;
}

String DisplayService::selectedUserLabel(bool& valid) const {
  valid = false;
  const int number = selectedNumber(selections_->user(), Registries::kUserCount);
  if (number < 1) {
    return "";
  }
  // ignore empty user entries
  const UserRecord& user = registries_->userAt(number - 1);
  if (!user.used()) {
    return "";
  }
  valid = true;
  if (user.label[0] != '\0') {
    return String(user.label);
  }
  return String(user.account);
}

String DisplayService::selectedDeviceLabel(bool& valid, bool& offline) const {
  valid = false;
  offline = false;
  const int number = selectedNumber(selections_->device(),
                                    Registries::kDeviceCount);
  if (number < 1) {
    return "";
  }
  // ignore empty device entries
  const DeviceRecord& device = registries_->deviceAt(number - 1);
  if (!device.used()) {
    return "";
  }
  valid = true;
  offline = device.last_seen_day != 0;
  return String(device.displayName());
}

bool DisplayService::selectedDeviceOffline() const {
  bool valid = false;
  bool offline = false;
  selectedDeviceLabel(valid, offline);
  return valid && offline;
}

// draw the status screen
// full-screen reader lockout: category illustration on the top half and one
// fixed message on the bottom half
void DisplayService::renderLockout(uint32_t now) {
  const uint8_t kind = inputs_.lockout_kind;
  // small shake bounded to one pixel and a shorter top illustration so the
  // two text lines keep the full lower half at the normal font size
  const int step = static_cast<int>((now / 90UL) % 4UL);
  const int shake = step == 1 ? 1 : 0;
  const int dx = ((now / 360UL) % 2UL) == 0 ? shake : -shake;

  g_display.setClipWindow(0, 0, 127, 29);
  if (kind == 1) {
    // two CDs colliding: outer disc plus the center hole
    const int cy = 16;
    const int radius = 11;
    const int left_cx = 52 + dx;
    const int right_cx = 76 - dx;
    g_display.drawCircle(left_cx, cy, radius);
    g_display.drawCircle(right_cx, cy, radius);
    g_display.drawCircle(left_cx, cy, 3);
    g_display.drawCircle(right_cx, cy, 3);
    // small shine marks keep the shapes reading as discs, not boxes
    g_display.drawLine(left_cx - 5, cy - 4, left_cx - 2, cy - 7);
    g_display.drawLine(right_cx + 5, cy - 4, right_cx + 2, cy - 7);
    if ((now / 120UL) % 2UL == 0) {
      g_display.drawLine(62, 12, 66, 19);
      g_display.drawLine(66, 12, 62, 19);
    }
  } else if (kind == 2) {
    // two DJs tugging one tag
    const int tag_x = 59 + dx;
    g_display.drawFrame(tag_x, 7, 10, 11);
    g_display.drawBox(tag_x + 2, 10, 6, 1);
    // left DJ
    g_display.drawDisc(28 - dx, 9, 3);
    g_display.drawLine(28 - dx, 12, 28 - dx, 24);
    g_display.drawLine(28 - dx, 15, tag_x, 11);
    g_display.drawLine(28 - dx, 18, tag_x + 2, 15);
    g_display.drawLine(28 - dx, 24, 25 - dx, 28);
    g_display.drawLine(28 - dx, 24, 31 - dx, 28);
    // right DJ
    g_display.drawDisc(100 + dx, 9, 3);
    g_display.drawLine(100 + dx, 12, 100 + dx, 24);
    g_display.drawLine(100 + dx, 15, tag_x + 10, 11);
    g_display.drawLine(100 + dx, 18, tag_x + 8, 15);
    g_display.drawLine(100 + dx, 24, 97 + dx, 28);
    g_display.drawLine(100 + dx, 24, 103 + dx, 28);
  } else {
    // two volume-high style speakers facing each other: cabinet, horn and
    // sound-wave arcs. Each emits a music note that travels to the center,
    // collides and sparks, then repeats.
    const uint32_t cycle = now % 1200UL;
    const bool spark = cycle >= 900UL;
    // left speaker, facing right
    g_display.drawBox(7 - dx, 13, 4, 6);
    g_display.drawLine(11 - dx, 13, 17 - dx, 10);
    g_display.drawLine(17 - dx, 10, 17 - dx, 22);
    g_display.drawLine(17 - dx, 22, 11 - dx, 19);
    g_display.drawLine(11 - dx, 19, 11 - dx, 13);
    g_display.drawLine(19 - dx, 12, 21 - dx, 14);
    g_display.drawLine(21 - dx, 14, 21 - dx, 18);
    g_display.drawLine(21 - dx, 18, 19 - dx, 20);
    g_display.drawLine(22 - dx, 10, 24 - dx, 13);
    g_display.drawLine(24 - dx, 13, 24 - dx, 19);
    g_display.drawLine(24 - dx, 19, 22 - dx, 22);
    // right speaker, facing left
    g_display.drawBox(117 + dx, 13, 4, 6);
    g_display.drawLine(117 + dx, 13, 111 + dx, 10);
    g_display.drawLine(111 + dx, 10, 111 + dx, 22);
    g_display.drawLine(111 + dx, 22, 117 + dx, 19);
    g_display.drawLine(117 + dx, 19, 117 + dx, 13);
    g_display.drawLine(109 + dx, 12, 107 + dx, 14);
    g_display.drawLine(107 + dx, 14, 107 + dx, 18);
    g_display.drawLine(107 + dx, 18, 109 + dx, 20);
    g_display.drawLine(106 + dx, 10, 104 + dx, 13);
    g_display.drawLine(104 + dx, 13, 104 + dx, 19);
    g_display.drawLine(104 + dx, 19, 106 + dx, 22);
    if (!spark) {
      const int travel = static_cast<int>((cycle * 38UL) / 900UL);
      const int left_note_x = 26 + travel;
      const int right_note_x = 102 - travel;
      g_display.drawDisc(left_note_x, 14, 2);
      g_display.drawLine(left_note_x + 2, 14, left_note_x + 2, 8);
      g_display.drawDisc(right_note_x, 18, 2);
      g_display.drawLine(right_note_x + 2, 18, right_note_x + 2, 12);
    } else {
      // the two notes meet at the center and spark
      g_display.drawLine(59, 11, 69, 21);
      g_display.drawLine(69, 11, 59, 21);
      g_display.drawDisc(64, 16, 2);
    }
  }
  g_display.setMaxClipWindow();

  // bottom half: explicit pair. Line one always fits and never marquees.
  // Line two carries the remedy and may marquee when it is still too wide.
  const String& line1 = inputs_.lockout_line1;
  const String& line2 = inputs_.lockout_line2;
  l2_text_ = line1.length() > 0 ? line1 + " " + line2 : line2;
  l2_mode_ = "pair_fit";
  if (line1.length() > 0) {
    const int width = textWidth(kFont10, line1);
    int x = (128 - width) / 2;
    if (x < 0) {
      x = 0;
    }
    g_display.setClipWindow(0, 33, 127, 45);
    textTop(x, 33, kFont10, line1);
    g_display.setMaxClipWindow();
  }
  if (line2.length() > 0) {
    const int width = textWidth(kFont10, line2);
    g_display.setClipWindow(0, 46, 127, 63);
    if (width <= 128) {
      const int x = (128 - width) / 2;
      textTop(x, 46, kFont10, line2);
    } else {
      l2_mode_ = "pair_marquee";
      const uint32_t span = 128UL + static_cast<uint32_t>(width);
      const uint32_t offset = (now / 50UL) % span;
      drawScrolledString(46, kFont10, line2, 128 - static_cast<int>(offset));
    }
    g_display.setMaxClipWindow();
  }
}

void DisplayService::renderStatus(uint32_t now) {
  CrashBreadcrumb::Guard crumb("display_status", "main");
  // use the captured cartridge and selection snapshot
  const String& tag = inputs_.cart_tag;
  const int slot = inputs_.cart_slot;
  const String& playlist = inputs_.cart_playlist;
  const String& raw_name = inputs_.cart_name;
  const bool present = inputs_.cart_present;
  active_tag_ = tag;
  active_slot_ = slot;
  active_playlist_ = playlist;

  const bool user_valid = inputs_.user_valid;
  const bool device_valid = inputs_.device_valid;
  const bool device_offline = inputs_.device_offline;
  const String& user_label = inputs_.user_label;
  const String& device_label = inputs_.device_label;

  // default line one
  const String name =
      present ? (raw_name.length() == 0 ? String("Unconfigured") : raw_name)
              : String("Insert cartridge");

  String line1 = name;
  bool scrollable = false;
  bool line1_offline = false;
  // rewrite line one for the active playlist
  if (present && playlist.startsWith("user:") && user_valid &&
      user_label.length() > 0) {
    line1 = "User: " + user_label;
    scrollable = true;
  } else if (present && playlist.startsWith("device:") && device_valid &&
             device_label.length() > 0) {
    line1 = "Device: " + device_label;
    scrollable = true;
    line1_offline = device_offline;
  } else if (present && playlist == "random") {
    const String& random_pick = inputs_.random_pick;
    if (random_pick.length() > 0) {
      line1 = "Random: " + random_pick;
      scrollable = true;
    }
  } else if (present && playlist == "resume" &&
             inputs_.resume_context.length() > 0) {
    const String combined = "Resume: " + inputs_.resume_context;
    line1 = textWidth(kFont10, combined) > 128 ? inputs_.resume_context
                                               : combined;
    scrollable = true;
  }

  l1_text_ = inputs_.show_cartridge_line ? line1 : "";
  l1_scrollable_ = inputs_.show_cartridge_line ? scrollable : false;
  l1_offline_ = inputs_.show_cartridge_line ? line1_offline : false;

  // draw line one, or leave it black when the setting is off
  if (inputs_.show_cartridge_line) {
  g_display.setClipWindow(0, 0, 127, 12);
  // offline devices get a marker and marquee
  if (line1_offline) {
    const int prefix_width = textWidth(kFont10, "Device: ");
    const int marker_width = zzWidth(0);
    const int label_width = textWidth(kFont10, device_label);
    const int total = prefix_width + marker_width + label_width;
    l1_width_ = total;
    int x = 0;
    if (total <= 128) {
      x = (128 - total) / 2;
      l1_mode_ = "device_offline";
    } else {
      x = 128 - static_cast<int>((now / 40UL) % static_cast<uint32_t>(128 + total));
      l1_mode_ = "marquee";
    }
    l1_x_ = x;
    drawScrolledString(0, kFont10, "Device: ", x);
    drawZz(x + prefix_width, 0, 0);
    drawScrolledString(0, kFont10, device_label, x + prefix_width + marker_width);
  } else {
    // fit or marquee plain line one
    const int width = textWidth(kFont10, line1);
    l1_width_ = width;
    if (width > 128 && scrollable) {
      const uint32_t travel = 128UL + static_cast<uint32_t>(width);
      const int x = 128 - static_cast<int>((now / 40UL) % travel);
      l1_x_ = x;
      l1_mode_ = "marquee";
      drawScrolledString(0, kFont10, line1, x);
    } else {
      String shown = line1;
      while (true) {
        String candidate = shown;
        if (shown.length() < line1.length()) {
          candidate += "..";
        }
        if (textWidth(kFont10, candidate) <= 128 || shown.length() == 0) {
          shown = candidate;
          break;
        }
        popUtf8(shown);
      }
      const int shown_width = textWidth(kFont10, shown);
      l1_x_ = (128 - shown_width) / 2;
      l1_mode_ = shown.length() < line1.length() ? "truncate" : "fit";
      l1_text_ = shown;
      l1_width_ = shown_width;
      textTopCenter(0, kFont10, shown);
    }
  }
  g_display.setMaxClipWindow();
  }

  // in the two-device state the song occupies only the upper half of the band
  // only when the playing device differs from the selected target does line
  // two split into a left song half and a right playing-device half
  const bool two_device = inputs_.active_device_differs &&
                          inputs_.active_device_name.length() > 0;
  l2_split_active_ = false;
  l2_split_clip_ = 0;
  l2_split_icon_x_ = 0;
  l2_split_name_x_ = 0;
  l2_split_name_ = "";
  l2_split_name_clipped_ = false;

  // a play/stop command shows its status instead of the song while executing
  const String status_line = inputs_.command_status;
  if (status_line.length() > 0) {
    l2_text_ = status_line;
    const int width = textWidth(kFont10, status_line);
    g_display.setClipWindow(0, 13, 127, 38);
    if (width <= 128) {
      l2_mode_ = "fit";
      l2_x_ = (128 - width) / 2;
      l2_offset_ = 0;
      textTopCenter(13, kFont10, status_line);
    } else {
      const uint32_t span = 128UL + static_cast<uint32_t>(width);
      const uint32_t offset = (now / 50UL) % span;
      const int x = 128 - static_cast<int>(offset);
      l2_mode_ = "marquee";
      l2_x_ = x;
      l2_offset_ = static_cast<int>(offset);
      drawScrolledString(13, kFont10, status_line, x);
    }
    g_display.setMaxClipWindow();
  } else if (inputs_.now_playing.length() > 0) {
    const String song = inputs_.now_playing;
    l2_text_ = song;
    const int song_limit = two_device ? 64 : 128;
    const int width = textWidth(kFont10, song);
    g_display.setClipWindow(0, 13, two_device ? 63 : 127, 38);
    // center short titles within the available half
    if (width <= song_limit) {
      l2_mode_ = "fit";
      l2_x_ = (song_limit - width) / 2;
      l2_offset_ = 0;
      textTop(l2_x_, 13, kFont10, song);
    } else {
      // marquee long titles, confined to the available half
      const uint32_t span = static_cast<uint32_t>(song_limit) +
                            static_cast<uint32_t>(width);
      const uint32_t offset = (now / 50UL) % span;
      const int x = song_limit - static_cast<int>(offset);
      l2_mode_ = "marquee";
      l2_x_ = x;
      l2_offset_ = static_cast<int>(offset);
      drawScrolledString(13, kFont10, song, x);
    }
    g_display.setMaxClipWindow();
    if (two_device) {
      // right half follows the line-three selected-device label: kFont10,
      // right aligned when the icon+gap+name block fits, otherwise the icon
      // stays at the left of the half and the name is clipped on the right
      l2_split_active_ = true;
      l2_split_clip_ = 64;
      constexpr int kIconWidth = 6;
      constexpr int kIconGap = 2;
      const int name_width = textWidth(kFont10, inputs_.active_device_name);
      const int block = kIconWidth + kIconGap + name_width;
      l2_split_name_ = inputs_.active_device_name;
      g_display.setClipWindow(64, 13, 127, 38);
      if (block <= 64) {
        const int x = 128 - block;
        l2_split_icon_x_ = x;
        l2_split_name_x_ = x + kIconWidth + kIconGap;
        l2_split_name_clipped_ = false;
        g_display.drawTriangle(x, 14, x, 21, x + kIconWidth, 17);
        textTop(l2_split_name_x_, 13, kFont10, inputs_.active_device_name);
      } else {
        l2_split_icon_x_ = 64;
        l2_split_name_x_ = 64 + kIconWidth + kIconGap;
        l2_split_name_clipped_ = true;
        g_display.drawTriangle(64, 14, 64, 21, 64 + kIconWidth, 17);
        textTop(l2_split_name_x_, 13, kFont10, inputs_.active_device_name);
      }
      g_display.setMaxClipWindow();
    }
  }

  // line three stays the normal user / selected-device line
  l3_user_ = user_label;
  l3_device_ = device_label;
  g_display.setClipWindow(0, 26, 56, 38);
  // user label on the left
  if (user_label.length() > 0) {
    l3_user_x_ = 0;
    l3_user_clipped_ = textWidth(kFont10, user_label) > 56;
    textTop(0, 26, kFont10, user_label);
  }
  g_display.setMaxClipWindow();

  g_display.setClipWindow(72, 26, 127, 38);
  // device label on the right
  if (device_label.length() > 0) {
    const int device_width = textWidth(kFont10, device_label);
    l3_device_offline_ = device_offline;
    if (device_offline) {
      const int marker_width = zzWidth(0);
      const int block = marker_width + device_width;
      if (block <= 56) {
        const int x = 127 - block;
        l3_device_x_ = x;
        l3_device_right_ = true;
        l3_device_clipped_ = false;
        drawZz(x, 26, 0);
        textTop(x + marker_width, 26, kFont10, device_label);
      } else {
        l3_device_x_ = 72;
        l3_device_right_ = false;
        l3_device_clipped_ = true;
        drawZz(72, 26, 0);
        textTop(72 + marker_width, 26, kFont10, device_label);
      }
    } else if (device_width <= 56) {
      const int x = 127 - device_width;
      l3_device_x_ = x;
      l3_device_right_ = true;
      l3_device_clipped_ = false;
      textTop(x, 26, kFont10, device_label);
    } else {
      l3_device_x_ = 72;
      l3_device_right_ = false;
      l3_device_clipped_ = true;
      textTop(72, 26, kFont10, device_label);
    }
  }
  g_display.setMaxClipWindow();

  // divider above the icon bar
  g_display.drawLine(0, kDividerY, 127, kDividerY);

  int kind = 0;
  if (present) {
    if (inputs_.cart_kind_override >= 0) {
      kind = inputs_.cart_kind_override;
    } else if (playlist.startsWith("user:")) {
      kind = 1;
    } else if (playlist.startsWith("device:")) {
      kind = 2;
    } else if (playlist == "random") {
      kind = 3;
    } else if (playlist == "resume") {
      kind = 4;
    } else if (playlist.length() == 0 || playlist == "unknown" ||
               playlist == "unavailable" || playlist == "none") {
      kind = 5;
    }
    cart_kind_last_ = kind;
  }
  kind = cart_kind_last_;
  renderIcons(now, present, kind);
}

// draw the cartridge and mode icons
void DisplayService::renderIcons(uint32_t now, bool cartridge_present,
                                 int cartridge_kind) {
  bool present = cartridge_present;
  if (inputs_.cart_presence_mode == "present") {
    present = true;
  } else if (inputs_.cart_presence_mode == "absent") {
    present = false;
  }
  icon_present_ = present;

  if (present != cart_prev_present_) {
    cart_prev_present_ = present;
    cart_anim_dir_ = present ? 1 : -1;
    cart_anim_start_ms_ = now;
    log_->debug("DISP", "cartridge %s animation start",
               present ? "insert" : "remove");
  }

  float t = 1.0f;
  int oy = 0;
  bool draw = false;
  // manual slide override for debugging
  if (inputs_.cart_slide_override != -999) {
    oy = inputs_.cart_slide_override;
    t = (static_cast<float>(oy) + 20.0f) / 20.0f;
    if (t < 0.0f) {
      t = 0.0f;
    }
    if (t > 1.0f) {
      t = 1.0f;
    }
    draw = present || oy > -kSlidePx;
    icon_dir_ = present ? 1 : -1;
  } else if (cart_anim_dir_ != 0) {
    // animate insertion and removal
    const int direction = cart_anim_dir_;
    const uint32_t elapsed = now - cart_anim_start_ms_;
    t = elapsed >= kSlideMs ? 1.0f
                            : static_cast<float>(elapsed) /
                                  static_cast<float>(kSlideMs);
    if (present) {
      draw = true;
      if (direction == 1) {
        oy = -kSlidePx + static_cast<int>(kSlidePx * t);
      }
    } else if (direction == -1) {
      draw = true;
      oy = -static_cast<int>(kSlidePx * t);
    }
    if (t >= 1.0f) {
      cart_anim_dir_ = 0;
    }
    icon_dir_ = direction;
  } else if (present) {
    // steady state
    draw = true;
    oy = 0;
  } else {
    
    oy = -kSlidePx;
  }

  // clamp the icon state for the mirror
  const bool visible = draw && oy > -kSlidePx;
  icon_visible_ = visible;
  icon_oy_ = oy;
  icon_t_ = t;
  icon_dir_ = present ? 1 : -1;
  icon_kind_ = cartridge_kind;

  const int px = kCartridgeX;
  const int py = kIconY;
  // clip to the cartridge area
  g_display.setClipWindow(px, py, px + 19, py + 19);

  
  
  // draw the tray
  tray_drawn_ = inputs_.tray_enabled;
  if (inputs_.tray_enabled) {
    g_display.drawLine(px + 4, py + 6, px + 4, py + 15);
    g_display.drawLine(px + 4, py + 15, px + 15, py + 15);
    g_display.drawLine(px + 15, py + 15, px + 15, py + 6);
    g_display.drawLine(px + 4, py + 6, px + 7, py + 4);
    g_display.drawLine(px + 15, py + 6, px + 12, py + 4);
    g_display.setDrawColor(0);
    g_display.drawBox(px + 7, py + 4, 6, 1);
    g_display.setDrawColor(1);
    g_display.drawBox(px + 8, py + 10, 4, 1);
  }

  // draw the cartridge body
  if (visible) {
    const int bx = px;
    const int by = py + oy;
    const int cx = bx + 10;
    const int cy = by + 9;

    g_display.drawBox(bx + 2, by + 4, 16, 13);
    g_display.drawBox(bx + 4, by + 2, 12, 2);
    g_display.drawDisc(bx + 4, by + 4, 2);
    g_display.drawDisc(bx + 15, by + 4, 2);
    g_display.setDrawColor(0);
    g_display.drawBox(bx + 8, by + 2, 4, 2);
    g_display.drawBox(bx + 2, by + 15, 16, 1);
    g_display.setDrawColor(1);
    g_display.drawBox(bx + 3, by + 17, 2, 2);
    g_display.drawBox(bx + 7, by + 17, 2, 2);
    g_display.drawBox(bx + 11, by + 17, 2, 2);
    g_display.drawBox(bx + 15, by + 17, 2, 2);
    g_display.setDrawColor(0);
    g_display.drawDisc(cx, cy, 6);
    g_display.setDrawColor(1);

    // cartridge kind glyph
    if (cartridge_kind == 0) {
      g_display.drawCircle(cx, cy, 4);
      g_display.drawDisc(cx, cy, 1);
    } else if (cartridge_kind == 1) {
      g_display.drawDisc(cx, cy - 3, 1);
      g_display.drawBox(cx - 2, cy - 1, 5, 3);
    } else if (cartridge_kind == 2) {
      g_display.drawBox(cx - 3, cy - 1, 3, 3);
      fillTriangle(cx, cy - 3, cx, cy + 3, cx + 3, cy);
    } else if (cartridge_kind == 3) {
      g_display.drawFrame(cx - 3, cy - 3, 7, 7);
      g_display.drawBox(cx - 2, cy - 2, 1, 1);
      g_display.drawBox(cx, cy, 1, 1);
      g_display.drawBox(cx + 2, cy + 2, 1, 1);
    } else if (cartridge_kind == 4) {
      fillTriangle(cx - 2, cy - 3, cx - 2, cy + 3, cx + 3, cy);
    } else {
      g_display.drawCircle(cx, cy, 4);
      g_display.drawDisc(cx, cy, 1);
      g_display.drawLine(cx - 3, cy - 3, cx + 3, cy + 3);
      g_display.drawLine(cx - 3, cy + 3, cx + 3, cy - 3);
    }
  }
  g_display.setMaxClipWindow();

  // transport icon: only play or pause, reflecting the requested state until
  // the player confirms
  const bool starting =
      inputs_.command_status.startsWith("Stopping") ? false
      : inputs_.command_status.startsWith("Starting")
          ? true
          : inputs_.playback_state == "playing";
  if (starting) {
    icon_transport_ = 0;
    drawTransport(38, kIconY, "playing");
  } else {
    icon_transport_ = 1;
    drawTransport(38, kIconY, "paused");
  }

  // shuffle mode icon: 0 off, 1 shuffle
  const int shuffle_mode = inputs_.shuffle_state;
  icon_shuffle_ = shuffle_mode;
  drawShuffle(70, kIconY, shuffle_mode);

  // repeat mode icon
  const int repeat = inputs_.repeat;
  icon_repeat_ = repeat;
  drawRepeat(102, kIconY, repeat);
}





// fill a triangle span by span
void DisplayService::fillTriangle(int x0, int y0, int x1, int y1, int x2,
                                  int y2) {
  if (y0 > y1) {
    int t = x0;
    x0 = x1;
    x1 = t;
    t = y0;
    y0 = y1;
    y1 = t;
  }
  if (y1 > y2) {
    int t = x1;
    x1 = x2;
    x2 = t;
    t = y1;
    y1 = y2;
    y2 = t;
  }
  if (y0 > y1) {
    int t = x0;
    x0 = x1;
    x1 = t;
    t = y0;
    y0 = y1;
    y1 = t;
  }
  // bail out on flat triangles
  const int total = y2 - y0;
  if (total <= 0) {
    return;
  }
  // scan each row between the edges
  for (int y = y0; y <= y2; ++y) {
    int xa = x0 + (x2 - x0) * (y - y0) / total;
    int xb = 0;
    if (y <= y1) {
      xb = (y1 == y0) ? x0 : x0 + (x1 - x0) * (y - y0) / (y1 - y0);
    } else {
      xb = (y2 == y1) ? x1 : x1 + (x2 - x1) * (y - y1) / (y2 - y1);
    }
    if (xa > xb) {
      const int t = xa;
      xa = xb;
      xb = t;
    }
    g_display.drawLine(xa, y, xb, y);
  }
}

// draw the transport icon
void DisplayService::drawTransport(int x, int y, const String& state) {
  const uint8_t* icon = kMdiStop;
  if (state == "playing") {
    icon = kMdiPlay;
  } else if (state == "paused") {
    icon = kMdiPause;
  }
  drawMdiIconAt(x, y, icon);
}

// draw the shuffle mode icon
void DisplayService::drawShuffle(int x, int y, int mode) {
  
  
  const uint8_t* icon = kMdiShuffleDisabled;
  if (mode == 1) {
    icon = kMdiShuffle;
  }
  drawMdiIconAt(x, y, icon);
}

// draw the repeat mode icon
void DisplayService::drawRepeat(int x, int y, int mode) {
  
  const uint8_t* icon = kMdiRepeatOff;
  if (mode == 1) {
    icon = kMdiRepeatAll;
  } else if (mode == 2) {
    icon = kMdiRepeatOnce;
  }
  drawMdiIconAt(x, y, icon);
}

// build the display mirror as json
String DisplayService::mirrorJson(bool include_framebuffer) {
  // inputs are read under the state lock; frame outputs come from the last
  // published snapshot so a render cannot tear the mirror
  StateGuard guard(__FILE__, __LINE__);
  // reserve room for the framebuffer
  String out;
  out.reserve(include_framebuffer ? 5200 : 3000);
  // report the current state
  out += "{\"state\":\"";
  out += stateName(mirror_.state);
  out += "\",\"reason\":\"";
  out += mirror_.state_reason;
  out += "\",\"present\":";
  out += present_ ? "true" : "false";
  out += ",\"ready\":";
  out += ready_ ? "true" : "false";
  out += ",\"address\":";
  out += String(address_);
  // reader lockout kind and the fixed message chosen for this entry
  out += ",\"lockout\":{\"kind\":";
  out += String(mirror_.lockout_kind);
  out += ",\"kind_name\":\"";
  if (mirror_.lockout_kind == 1) {
    out += "media";
  } else if (mirror_.lockout_kind == 2) {
    out += "user";
  } else if (mirror_.lockout_kind == 3) {
    out += "device";
  } else {
    out += "none";
  }
  out += "\",\"line1\":\"";
  appendEscaped(out, mirror_.lockout_line1);
  out += "\",\"line2\":\"";
  appendEscaped(out, mirror_.lockout_line2);
  out += "\",\"message\":\"";
  String combined = mirror_.lockout_line1;
  if (combined.length() > 0 && mirror_.lockout_line2.length() > 0) {
    combined += ' ';
  }
  combined += mirror_.lockout_line2;
  appendEscaped(out, combined);
  out += "\"}";
  // active tag and playlist
  out += ",\"tag\":{\"active\":\"";
  appendEscaped(out, mirror_.active_tag);
  out += "\",\"slot\":";
  out += String(mirror_.active_slot);
  out += ",\"playlist\":\"";
  appendEscaped(out, mirror_.active_playlist);
  out += "\",\"mode\":\"";
  appendEscaped(out, tag_mode_);
  out += "\",\"override\":\"";
  appendEscaped(out, tag_override_);
  out += "\"}";

  // first status line
  out += ",\"line1\":{\"text\":\"";
  appendEscaped(out, mirror_.l1_text);
  out += "\",\"mode\":\"";
  appendEscaped(out, mirror_.l1_mode);
  out += "\",\"width_px\":";
  out += String(mirror_.l1_width);
  out += ",\"x\":";
  out += String(mirror_.l1_x);
  out += ",\"scrollable\":";
  out += mirror_.l1_scrollable ? "true" : "false";
  out += ",\"offline_marker\":";
  out += mirror_.l1_offline ? "true" : "false";
  out += '}';

  // second status line
  out += ",\"line2\":{\"text\":\"";
  appendEscaped(out, mirror_.l2_text);
  out += "\",\"mode\":\"";
  appendEscaped(out, mirror_.l2_mode);
  out += "\",\"x\":";
  out += String(mirror_.l2_x);
  out += ",\"offset_px\":";
  out += String(mirror_.l2_offset);
  out += ",\"font_px\":10,\"bottom_y\":37";
  out += ",\"split\":{\"active\":";
  out += mirror_.l2_split_active ? "true" : "false";
  out += ",\"clip_width\":";
  out += String(mirror_.l2_split_clip);
  out += ",\"icon_x\":";
  out += String(mirror_.l2_split_icon_x);
  out += ",\"name_x\":";
  out += String(mirror_.l2_split_name_x);
  out += ",\"name\":\"";
  appendEscaped(out, mirror_.l2_split_name);
  out += "\",\"name_clipped\":";
  out += mirror_.l2_split_name_clipped ? "true" : "false";
  out += '}';
  out += '}';

  // third status line
  out += ",\"line3\":{\"user\":{\"text\":\"";
  appendEscaped(out, mirror_.l3_user);
  out += "\",\"x\":";
  out += String(mirror_.l3_user_x);
  out += ",\"clipped\":";
  out += mirror_.l3_user_clipped ? "true" : "false";
  out += "},\"device\":{\"text\":\"";
  appendEscaped(out, mirror_.l3_device);
  out += "\",\"x\":";
  out += String(mirror_.l3_device_x);
  out += ",\"right_aligned\":";
  out += mirror_.l3_device_right ? "true" : "false";
  out += ",\"clipped\":";
  out += mirror_.l3_device_clipped ? "true" : "false";
  out += ",\"offline\":";
  out += mirror_.l3_device_offline ? "true" : "false";
  out += "}}";

  // menu model
  const MenuModel& menu = mirror_.menu;
  out += ",\"menu\":{\"open\":";
  out += menu.open ? "true" : "false";
  out += ",\"device\":";
  out += menu.device ? "true" : "false";
  out += ",\"count\":";
  out += String(menu.count);
  out += ",\"selected\":";
  out += String(menu.selected);
  out += ",\"start\":";
  out += String(menu.start);
  out += ",\"dirty\":";
  out += menu.dirty ? "true" : "false";
  out += ",\"rows\":[";
  for (int row = 0; row < 5; ++row) {
    if (row != 0) {
      out += ',';
    }
    const MenuRow& item = menu.rows[row];
    out += "{\"row\":";
    out += String(item.row);
    out += ",\"y\":";
    out += String(item.y);
    out += ",\"index\":";
    out += String(item.index);
    out += ",\"blank\":";
    out += item.blank ? "true" : "false";
    out += ",\"offline\":";
    out += item.offline ? "true" : "false";
    out += ",\"font_px\":";
    out += String(item.font_px);
    out += ",\"badge_x\":";
    out += String(item.badge_x);
    out += ",\"name_x\":";
    out += String(item.name_x);
    out += ",\"name\":\"";
    appendEscaped(out, item.name);
    out += "\"}";
  }
  out += "]}";

  // icon state
  out += ",\"icons\":{\"cartridge_present\":";
  out += mirror_.icon_present ? "true" : "false";
  out += ",\"visible\":";
  out += mirror_.icon_visible ? "true" : "false";
  out += ",\"oy\":";
  out += String(mirror_.icon_oy);
  out += ",\"t\":";
  out += String(mirror_.icon_t, 3);
  out += ",\"dir\":";
  out += String(mirror_.icon_dir);
  out += ",\"kind\":";
  out += String(mirror_.icon_kind);
  out += ",\"transport\":";
  out += String(mirror_.icon_transport);
  out += ",\"shuffle\":";
  out += String(mirror_.icon_shuffle);
  out += ",\"repeat\":";
  out += String(mirror_.icon_repeat);
  out += ",\"tray_drawn\":";
  out += mirror_.tray_drawn ? "true" : "false";
  out += ",\"tray_enabled\":";
  out += tray_enabled_ ? "true" : "false";
  out += "}";

  // playback
  out += ",\"playback\":{\"state\":\"";
  appendEscaped(out, mirror_.playback_state);
  out += "\",\"now_playing\":\"";
  appendEscaped(out, mirror_.now_playing);
  out += "\",\"command_status\":\"";
  appendEscaped(out, mirror_.command_status);
  out += "\",\"progress_ms\":";
  out += String(mirror_.playback_progress_ms);
  out += ",\"duration_ms\":";
  out += String(mirror_.playback_duration_ms);
  out += "}";

  // rejection and warning screens
  uint32_t reject_until = tag_service_->rejectUntil();
  if (static_cast<int32_t>(debug_reject_until_ - reject_until) > 0) {
    reject_until = debug_reject_until_;
  }
  out += ",\"screens\":{\"rejection\":{\"active\":";
  out += deadlineActive(millis(), reject_until) ? "true" : "false";
  out += ",\"tag\":\"";
  appendEscaped(out, tag_service_->rejectTag());
  out += "\",\"until_ms\":";
  out += String(reject_until);
  out += ",\"text_y\":20,\"tag_y\":38}";
  out += ",\"warning\":{\"active\":";
  out += warningActive() ? "true" : "false";
  out += ",\"code\":";
  out += String(warning_code_);
  out += ",\"message\":\"";
  out += warning_code_ == 0 ? "No device selected" : "Device unavailable";
  out += "\",\"until_ms\":";
  out += String(warning_until_);
  out += ",\"text_y\":26,\"border\":[0,0,128,64]}";
  // brightness and volume screens
  out += ",\"brightness\":{\"active\":";
  out += deadlineActive(millis(), brightness_until_) ? "true" : "false";
  out += ",\"value\":";
  out += String(config_->config().led_brightness);
  {
    float level = static_cast<float>(config_->config().led_brightness) / 100.0f;
    if (level < 0.0f) level = 0.0f;
    if (level > 1.0f) level = 1.0f;
    out += ",\"percent\":";
    out += String(config_->config().led_brightness);
    out += ",\"fill_px\":";
    out += String(static_cast<int>(level * 108.0f + 0.5f));
    out += ",\"bar\":[8,34,112,14],\"title_y\":0,\"label_y\":18,"
           "\"percent_y\":51";
  }
  out += "},\"volume\":{\"active\":";
  out += volume_ramp_ ? "true" : "false";
  out += ",\"ramp\":";
  out += volume_ramp_ ? "true" : "false";
  out += ",\"value\":";
  out += String(config_->config().storedVolumeLevel(), 3);
  {
    float level = config_->config().storedVolumeLevel();
    if (isnan(level)) level = 0.5f;
    if (level < 0.0f) level = 0.0f;
    if (level > 1.0f) level = 1.0f;
    out += ",\"percent\":";
    out += String(static_cast<int>(level * 100.0f + 0.5f));
    out += ",\"fill_px\":";
    out += String(static_cast<int>(level * 108.0f + 0.5f));
    out += ",\"bar\":[8,34,112,14],\"title_y\":0,\"label_y\":18,"
           "\"percent_y\":51";
  }
  // led on/off confirmation
  out += "},\"led_state\":{\"active\":";
  out += deadlineActive(millis(), led_state_until_) ? "true" : "false";
  out += ",\"on\":";
  out += led_state_on_ ? "true" : "false";
  out += ",\"brightness\":";
  out += String(led_state_brightness_);
  out += ",\"until_ms\":";
  out += String(led_state_until_);
  out += ",\"title_y\":0,\"label_y\":18,\"state_y\":40}";
  // splash screen
  out += ",\"splash\":{\"shown\":";
  out += splash_shown_ ? "true" : "false";
  out += ",\"active\":";
  out += deadlineActive(millis(), splash_until_) ? "true" : "false";
  out += ",\"until_ms\":";
  out += String(splash_until_);
  out += ",\"host\":\"";
  appendEscaped(out, String(identity_->deviceName()) + ".local");
  out += "\",\"ip\":\"";
  appendEscaped(out, network_->ip());
  out += "\",\"version\":\"";
  appendEscaped(out, String("v") + JUKIFY_VERSION);
  out += "\",\"line_ys\":[20,38,52]}";
  // link down screen
  out += ",\"link_down\":{\"active\":";
  out += linkDown() ? "true" : "false";
  out += ",\"reason\":\"";
  const bool wifi_down = network_->connected() == false && network_->everConnected();
  if (wifi_down) {
    out += "wifi";
  } else if (debug_link_down_) {
    out += "debug";
  } else if (spotify_unreachable_ && spotify_token_present_) {
    out += "spotify";
  } else {
    out += "none";
  }
  out += "\",\"spinner_center\":[64,32],\"spinner_radius\":16,"
         "\"spinner_positions\":16,\"spinner_phase\":";
  out += String(static_cast<int>((millis() * 16UL / 1000UL) % 16UL));
  out += ",\"spinner_step_ms\":62.5,\"spinner_text\":false}";
  // setup screens
  out += ",\"provisioning\":{\"title\":\"Wi-Fi setup\",\"ssid\":\"";
  appendEscaped(out, identity_->apSsid());
  out += "\",\"device\":\"";
  appendEscaped(out, identity_->deviceName());
  out += "\",\"pass_len\":";
  out += String(strlen(ap_password_));
  out += ",\"ap_ip\":\"192.168.4.1\",\"line_ys\":[0,13,16,25,37,46,56]}";
  out += ",\"connecting\":{\"title\":\"Connecting...\",\"ssid\":\"";
  appendEscaped(out, network_->ssid());
  out += "\",\"wait\":\"Please wait\",\"line_ys\":[0,13,16,25,42]}}";

  // connectivity health
  out += ",\"health\":{\"wifi_connected\":";
  out += network_->connected() ? "true" : "false";
  out += ",\"wifi_ever_connected\":";
  out += network_->everConnected() ? "true" : "false";
  out += ",\"debug_link_down\":";
  out += debug_link_down_ ? "true" : "false";
  out += ",\"spotify_unreachable\":";
  out += spotify_unreachable_ ? "true" : "false";
  out += ",\"spotify_token_present\":";
  out += spotify_token_present_ ? "true" : "false";
  out += ",\"spotify_unreachable_ms\":";
  out += String(spotify_unreachable_ ? (millis() - spotify_unreachable_since_)
                                     : 0);
  out += '}';

  // active debug overrides
  out += ",\"debug\":{\"states\":[";
  bool first_state = true;
  const uint32_t now = millis();
  for (int i = 0; i < kStateCount; ++i) {
    if (!deadlineActive(now, debug_state_until_[i])) {
      continue;
    }
    if (!first_state) {
      out += ',';
    }
    first_state = false;
    out += "{\"state\":\"";
    out += kStateNames[i];
    out += "\",\"remaining_ms\":";
    out += String(debug_state_until_[i] - now);
    out += '}';
  }
  out += "],\"cart_presence\":\"";
  appendEscaped(out, cart_presence_mode_);
  out += "\",\"cart_slide\":";
  out += String(cart_slide_override_);
  out += ",\"cart_kind_override\":";
  out += String(cart_kind_override_);
  out += "}";

  // layout geometry
  out += ",\"geometry\":{\"width\":128,\"height\":64,\"line1_y\":0,"
         "\"line2_y\":13,\"line3_y\":26,\"divider_y\":41,\"icon_y\":44,"
         "\"menu_rows\":[3,12,23,38,49],\"refresh_ms\":250}";
  // render counters
  out += ",\"render\":{\"renders\":";
  out += String(mirror_.renders);
  out += ",\"last_ms\":";
  out += String(mirror_.last_refresh_ms);
  out += ",\"tag_visible_ms\":";
  out += String(mirror_.tag_visible_ms);
  out += ",\"interval_ms\":";
  out += String(mirror_.interval_ms);
  out += ",\"ondemand_interval_ms\":";
  out += String(mirror_.ondemand_interval_ms);
  out += '}';

  // optional framebuffer dump
  if (include_framebuffer) {
    out += ",\"framebuffer\":{\"format\":\"u8g2_page_lsb\",\"width\":128,"
           "\"height\":64,\"bytes\":1024,\"hex\":\"";
    static const char* hex = "0123456789abcdef";
    for (int i = 0; i < 1024; ++i) {
      const uint8_t value = mirror_.framebuffer[i];
      out += hex[(value >> 4) & 0x0F];
      out += hex[value & 0x0F];
    }
    out += "\"}";
  }

  out += '}';
  return out;
}

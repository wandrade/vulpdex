#include "display.h"

#include <U8g2lib.h>
#include <Wire.h>
#include <math.h>
#include <string.h>

#include "config_store.h"
#include "identity.h"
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

constexpr uint8_t kDisplayAddress = 0x3C;
constexpr int kWidth = 128;
constexpr int kHeight = 64;
constexpr uint32_t kRefreshMs = 250;
constexpr int kDividerY = 41;
constexpr int kIconY = 44;
constexpr int kCartridgeX = 6;
constexpr uint32_t kSlideMs = 300;
constexpr int kSlidePx = 20;

// U8g2 built-in fonts. The reference uses Roboto at 10/8/9/12 and MDI at
// 20/36. U8g2 has no MDI font and no exact 9 px text font; 5x8 is the nearest
// for the 9 px role. The transport, shuffle and repeat glyphs are the
// reference MDI glyphs at 20 px, extracted into mdi_icons.h. The 36 px HA logo
// and the cartridge marks remain vectors.
const uint8_t* const kFont10 = u8g2_font_6x10_tf;
const uint8_t* const kFont9 = u8g2_font_5x8_tf;
const uint8_t* const kFont8 = u8g2_font_5x8_tf;
const uint8_t* const kFont12 = u8g2_font_6x12_tf;
const uint8_t* const kFont7 = u8g2_font_5x7_tf;

U8G2_SSD1306_128X64_NONAME_F_HW_I2C g_display(U8G2_R0, U8X8_PIN_NONE);

bool mdiPixel(const uint8_t* icon, int x, int y) {
  const uint8_t value =
      pgm_read_byte(icon + y * kMdiIconStride + (x >> 3));
  return (value & (0x80 >> (x & 7))) != 0;
}

void drawMdiIconAt(int x, int y, const uint8_t* icon) {
  for (uint8_t row = 0; row < kMdiIconHeight; ++row) {
    for (uint8_t col = 0; col < kMdiIconWidth; ++col) {
      if (mdiPixel(icon, col, row)) {
        g_display.drawPixel(x + col, y + row);
      }
    }
  }
}

bool mdiSmallPixel(const uint8_t* icon, int x, int y) {
  const uint8_t value =
      pgm_read_byte(icon + y * kMdiSmallStride + (x >> 3));
  return (value & (0x80 >> (x & 7))) != 0;
}

void drawMdiSmallIconAt(int x, int y, const uint8_t* icon) {
  for (uint8_t row = 0; row < kMdiSmallHeight; ++row) {
    for (uint8_t col = 0; col < kMdiSmallWidth; ++col) {
      if (mdiSmallPixel(icon, col, row)) {
        g_display.drawPixel(x + col, y + row);
      }
    }
  }
}

bool deadlineActive(uint32_t now, uint32_t until) {
  return until != 0 && static_cast<int32_t>(now - until) < 0;
}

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

const char* kStateNames[] = {
    "provisioning", "connecting", "user_menu",   "device_menu",
    "rejection",    "warning",    "brightness",  "volume",
    "splash",       "link_down",  "status",
};

}  // namespace

const char* DisplayService::stateName(State state) {
  const int index = static_cast<int>(state);
  if (index < 0 || index >= kStateCount) {
    return "status";
  }
  return kStateNames[index];
}

bool DisplayService::stateFromName(const String& name, State& out) {
  for (int i = 0; i < kStateCount; ++i) {
    if (name == kStateNames[i]) {
      out = static_cast<State>(i);
      return true;
    }
  }
  return false;
}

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

  if (!Wire.begin(4, 5, 400000)) {
    log.error("DISP", "Wire.begin(4,5,400000) failed");
  }
  Wire.setClock(400000);

  scanBus();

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

  last_refresh_ms_ = millis();
}

void DisplayService::scanBus() {
  if (log_ == nullptr) {
    return;
  }
  String found;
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

void DisplayService::loop() {
  const uint32_t now = millis();
  updateSplashTrigger();
  if (now - last_refresh_ms_ < kRefreshMs) {
    return;
  }
  last_refresh_ms_ = now;
  render(now);
  ++renders_;
}

void DisplayService::updateSplashTrigger() {
  if (splash_shown_) {
    return;
  }
  if (network_ == nullptr || !network_->connected() || !network_->timeSynced()) {
    return;
  }
  splash_shown_ = true;
  splash_until_ = millis() + 4000;
  if (log_ != nullptr) {
    log_->info("DISP",
               "splash 4000 ms after first join and NTP sync (uptime %lu ms)",
               static_cast<unsigned long>(millis()));
  }
}

DisplayService::State DisplayService::resolveState(const char** reason) const {
  const uint32_t now = millis();
  bool active[kStateCount] = {false};

  active[static_cast<int>(State::Provisioning)] = network_->portalOpen();
  active[static_cast<int>(State::Connecting)] =
      !network_->connected() && !network_->everConnected();
  active[static_cast<int>(State::UserMenu)] = menu_open_ && !menu_device_;
  active[static_cast<int>(State::DeviceMenu)] = menu_open_ && menu_device_;

  uint32_t reject_until = tag_service_->rejectUntil();
  if (static_cast<int32_t>(debug_reject_until_ - reject_until) > 0) {
    reject_until = debug_reject_until_;
  }
  active[static_cast<int>(State::Rejection)] = deadlineActive(now, reject_until);
  active[static_cast<int>(State::Warning)] = deadlineActive(now, warning_until_);
  active[static_cast<int>(State::Brightness)] =
      deadlineActive(now, brightness_until_);
  active[static_cast<int>(State::Volume)] =
      volume_ramp_ || deadlineActive(now, volume_until_);
  active[static_cast<int>(State::Splash)] = deadlineActive(now, splash_until_);
  active[static_cast<int>(State::LinkDown)] = linkDown();
  active[static_cast<int>(State::Status)] = true;

  for (int i = 0; i < kStateCount; ++i) {
    if (deadlineActive(now, debug_state_until_[i])) {
      active[i] = true;
    }
  }

  for (int i = 0; i < kStateCount; ++i) {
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
  if (network_ == nullptr) {
    return debug_link_down_;
  }
  if (!network_->connected() && network_->everConnected()) {
    return true;
  }
  if (debug_link_down_) {
    return true;
  }
  if (spotify_unreachable_ && spotify_token_present_) {
    const uint32_t elapsed = millis() - spotify_unreachable_since_;
    if (elapsed >= 60000UL) {
      return true;
    }
  }
  return false;
}

void DisplayService::setDebugLinkDown(bool down) {
  debug_link_down_ = down;
  if (log_ != nullptr) {
    log_->info("DISP", "debug link-down %s", down ? "on" : "off");
  }
}

void DisplayService::setSpotifyUnreachable(bool unreachable,
                                           bool token_present) {
  if (unreachable && (!spotify_unreachable_ || token_present != spotify_token_present_)) {
    spotify_unreachable_since_ = millis();
  }
  spotify_unreachable_ = unreachable;
  spotify_token_present_ = token_present;
  if (!unreachable) {
    spotify_unreachable_since_ = 0;
  }
  if (log_ != nullptr) {
    log_->info("DISP", "debug spotify unreachable=%s token=%s",
               unreachable ? "yes" : "no", token_present ? "yes" : "no");
  }
}

void DisplayService::backdateSpotifyUnreachable(uint32_t seconds) {
  if (!spotify_unreachable_) {
    return;
  }
  spotify_unreachable_since_ = millis() - (60000UL + seconds * 1000UL);
  if (log_ != nullptr) {
    log_->info("DISP", "debug spotify unreachable backdated %lu s",
               static_cast<unsigned long>(seconds));
  }
}

void DisplayService::debugActivate(State state, uint32_t duration_ms) {
  const int index = static_cast<int>(state);
  if (index < 0 || index >= kStateCount) {
    return;
  }
  if (duration_ms == 0) {
    duration_ms = 1;
  }
  debug_state_until_[index] = millis() + duration_ms;
  if (log_ != nullptr) {
    log_->info("DISP", "debug activate %s for %lu ms", stateName(state),
               static_cast<unsigned long>(duration_ms));
  }
}

void DisplayService::debugClearStates() {
  for (int i = 0; i < kStateCount; ++i) {
    debug_state_until_[i] = 0;
  }
  if (log_ != nullptr) {
    log_->info("DISP", "debug states cleared");
  }
}

bool DisplayService::debugActive(State state) const {
  const int index = static_cast<int>(state);
  if (index < 0 || index >= kStateCount) {
    return false;
  }
  return deadlineActive(millis(), debug_state_until_[index]);
}

void DisplayService::debugSetRejection(const String& tag, uint32_t duration_ms) {
  debug_reject_tag_ = tag;
  debug_reject_until_ = millis() + (duration_ms == 0 ? 3000 : duration_ms);
  if (log_ != nullptr) {
    log_->info("DISP", "debug rejection '%s' for %lu ms", tag.c_str(),
               static_cast<unsigned long>(duration_ms));
  }
}

void DisplayService::debugClearRejection() {
  debug_reject_tag_ = "";
  debug_reject_until_ = 0;
}

void DisplayService::debugSetTagMode(const String& mode, const String& uid) {
  tag_mode_ = mode;
  tag_override_ = uid;
  if (log_ != nullptr) {
    log_->info("DISP", "debug tag mode '%s' uid '%s'", mode.c_str(),
               uid.c_str());
  }
}

void DisplayService::debugSetPlaylistOverride(const String& playlist) {
  playlist_override_ = playlist;
}

void DisplayService::debugSetCartridgePresence(const String& mode) {
  cart_presence_mode_ = mode;
  if (log_ != nullptr) {
    log_->info("DISP", "debug cartridge presence '%s'", mode.c_str());
  }
}

void DisplayService::debugSetCartridgeSlide(int offset) {
  cart_slide_override_ = offset;
}

void DisplayService::debugSetCartridgeKind(int kind) {
  cart_kind_override_ = kind;
}

void DisplayService::debugSetTrayVisible(bool visible) {
  tray_enabled_ = visible;
  if (log_ != nullptr) {
    log_->info("DISP", "debug tray %s", visible ? "on" : "off");
  }
}

void DisplayService::setRandomPick(const String& text) {
  StateGuard guard(__FILE__, __LINE__);
  random_pick_ = text;
}

void DisplayService::showWarning(int code, bool force) {
  StateGuard guard(__FILE__, __LINE__);
  if (code < 0 || code > 1) {
    return;
  }
  const uint32_t now = millis();
  if (!force && warning_seen_[code] &&
      now - warning_last_ms_[code] < 30000UL) {
    if (log_ != nullptr) {
      log_->info("DISP", "warning %d suppressed (%lu ms since last)", code,
                 static_cast<unsigned long>(now - warning_last_ms_[code]));
    }
    return;
  }
  warning_code_ = static_cast<uint8_t>(code);
  warning_until_ = now + 4000;
  warning_seen_[code] = true;
  warning_last_ms_[code] = now;
  if (log_ != nullptr) {
    log_->info("DISP", "warning %d '%s' for 4000 ms", code,
               code == 0 ? "No device selected" : "Device unavailable");
  }
}

void DisplayService::dismissWarning() {
  warning_until_ = 0;
  if (log_ != nullptr) {
    log_->info("DISP", "warning dismissed");
  }
}

bool DisplayService::warningActive() const {
  return deadlineActive(millis(), warning_until_);
}

void DisplayService::showBrightness(uint32_t duration_ms) {
  brightness_until_ = millis() + duration_ms;
}

void DisplayService::showVolume(uint32_t duration_ms) {
  volume_until_ = millis() + duration_ms;
}

void DisplayService::setVolumeRampActive(bool active) {
  volume_ramp_ = active;
}

void DisplayService::showSplash(uint32_t duration_ms) {
  splash_until_ = millis() + duration_ms;
}

// ---------------------------------------------------------------------------
// Menus
// ---------------------------------------------------------------------------

int DisplayService::selectedNumber(const String& value, int max) const {
  int number = 0;
  bool canonical = false;
  if (!SelectionStore::parseNumber(value, max, number, canonical)) {
    return -1;
  }
  return number;
}

bool DisplayService::openMenu(bool device) {
  menu_device_ = device;
  const int count = device ? Registries::kDeviceCount : Registries::kUserCount;
  int first = -1;
  int selected = -1;
  const String selection = device ? selections_->device() : selections_->user();
  const int number = selectedNumber(selection, count);
  if (number > 0) {
    selected = number - 1;
  }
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
    if (log_ != nullptr) {
      log_->info("MENU", "%s no entries, not opened", device ? "device" : "user");
    }
    return false;
  }

  if (device) {
    // Reference device open: no selection means no dot (-1); a stale
    // non-empty selection falls back to the first populated entry.
    menu_index_ = selection.length() == 0 ? -1
                                          : (selected_populated ? selected : first);
  } else {
    menu_index_ = selected_populated ? selected : first;
  }
  menu_start_ = menu_index_;
  menu_dirty_ = false;
  menu_open_ = true;
  if (log_ != nullptr) {
    log_->info("MENU", "%s open start=%d", device ? "device" : "user",
               menu_index_ >= 0 ? menu_index_ + 1 : 0);
  }
  return true;
}

bool DisplayService::scrollMenu(int direction) {
  if (!menu_open_ || direction == 0) {
    return false;
  }
  const int count = menu_device_ ? Registries::kDeviceCount
                                 : Registries::kUserCount;
  const int from = menu_index_;
  if (menu_device_ && from < 0) {
    for (int k = 0; k < count; ++k) {
      const int index = direction > 0 ? k : (count - 1 - k);
      if (!registries_->deviceAt(index).used()) {
        continue;
      }
      menu_index_ = index;
      menu_dirty_ = menu_index_ != menu_start_;
      return true;
    }
    return false;
  }

  int base = from;
  if (base < 0 || base >= count) {
    base = 0;
  }
  for (int step = 1; step <= count; ++step) {
    const int index = ((base + direction * step) % count + count) % count;
    const bool used = menu_device_ ? registries_->deviceAt(index).used()
                                   : registries_->userAt(index).used();
    if (!used) {
      continue;
    }
    menu_index_ = index;
    menu_dirty_ = menu_index_ != menu_start_;
    if (log_ != nullptr) {
      log_->info("MENU", "%s move %d", menu_device_ ? "device" : "user",
                 index + 1);
    }
    return true;
  }
  return false;
}

bool DisplayService::commitMenu() {
  if (!menu_open_) {
    return false;
  }
  const bool device = menu_device_;
  const int index = menu_index_;
  const bool dirty = menu_dirty_;
  menu_open_ = false;
  menu_dirty_ = false;
  const int count = device ? Registries::kDeviceCount : Registries::kUserCount;
  if (!dirty || index < 0 || index >= count) {
    if (log_ != nullptr) {
      log_->info("MENU", "%s no commit", device ? "device" : "user");
    }
    return false;
  }
  const bool used = device ? registries_->deviceAt(index).used()
                           : registries_->userAt(index).used();
  if (!used) {
    if (log_ != nullptr) {
      log_->info("MENU", "%s no commit (empty entry)", device ? "device" : "user");
    }
    return false;
  }
  const String value = twoDigit(index + 1);
  if (device) {
    selections_->setDevice(value);
  } else {
    selections_->setUser(value);
  }
  if (log_ != nullptr) {
    log_->info("MENU", "%s commit %d", device ? "device" : "user", index + 1);
  }
  return true;
}

void DisplayService::closeMenu() {
  if (menu_open_ && log_ != nullptr) {
    log_->info("MENU", "%s closed", menu_device_ ? "device" : "user");
  }
  menu_open_ = false;
  menu_dirty_ = false;
}

void DisplayService::buildMenuModel() {
  menu_model_ = MenuModel();
  menu_model_.open = menu_open_;
  menu_model_.device = menu_device_;
  menu_model_.dirty = menu_dirty_;
  menu_model_.selected = 0;
  menu_model_.start = menu_start_ >= 0 ? menu_start_ + 1 : 0;
  const int row_y[5] = {3, 12, 23, 38, 49};
  for (int row = 0; row < 5; ++row) {
    menu_model_.rows[row].row = row;
    menu_model_.rows[row].y = row_y[row];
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

  int p = 0;
  bool has_selection = false;
  for (size_t k = 0; k < populated.size(); ++k) {
    if (populated[k] == menu_index_) {
      p = static_cast<int>(k);
      has_selection = true;
      break;
    }
  }
  if (has_selection) {
    menu_model_.selected = menu_index_ + 1;
  }

  int row_index[5] = {-1, -1, -1, -1, -1};
  if (static_cast<int>(populated.size()) >= 5) {
    int start = p - 2;
    if (start < 0) {
      start = 0;
    }
    if (start > static_cast<int>(populated.size()) - 5) {
      start = static_cast<int>(populated.size()) - 5;
    }
    for (int row = 0; row < 5; ++row) {
      row_index[row] = populated[start + row];
    }
  } else {
    int start_row = 2 - p;
    if (start_row < 0) {
      start_row = 0;
    }
    if (start_row > 5 - static_cast<int>(populated.size())) {
      start_row = 5 - static_cast<int>(populated.size());
    }
    for (size_t k = 0; k < populated.size(); ++k) {
      row_index[start_row + static_cast<int>(k)] = populated[k];
    }
  }

  for (int row = 0; row < 5; ++row) {
    MenuRow& out = menu_model_.rows[row];
    out.row = row;
    out.y = row_y[row];
    const int index = row_index[row];
    if (index < 0) {
      out.dash = true;
      out.font_px = row == 2 ? 12 : (row == 1 || row == 3 ? 8 : 7);
      continue;
    }
    out.index = index + 1;
    out.font_px = row == 2 ? (has_selection ? 12 : 8)
                           : (row == 1 || row == 3 ? 8 : 7);
    const bool offline =
        menu_device_ && registries_->deviceAt(index).last_seen_day != 0;
    out.offline = offline;
    if (menu_device_) {
      out.name = registries_->deviceAt(index).displayName();
    } else {
      const UserRecord& user = registries_->userAt(index);
      out.name = user.label[0] != '\0' ? user.label : user.account;
    }
    const int level = row == 2 ? 0 : 1;
    out.name_x = 26 + (offline ? zzWidth(level) : 0);
  }
}

// ---------------------------------------------------------------------------
// Text helpers
// ---------------------------------------------------------------------------

int DisplayService::ascentFor(const uint8_t* font) {
  g_display.setFont(font);
  return static_cast<int>(g_display.getAscent());
}

int DisplayService::textWidth(const uint8_t* font, const String& text) {
  g_display.setFont(font);
  return static_cast<int>(g_display.getUTF8Width(text.c_str()));
}

int DisplayService::textWidth(const uint8_t* font, const char* text) {
  g_display.setFont(font);
  return static_cast<int>(g_display.getUTF8Width(text));
}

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

void DisplayService::textTopCenter(int top, const uint8_t* font,
                                   const String& text) {
  const int width = textWidth(font, text);
  int x = (kWidth - width) / 2;
  if (x < 0) {
    x = 0;
  }
  textTop(x, top, font, text);
}

void DisplayService::textTopRight(int right, int top, const uint8_t* font,
                                  const String& text) {
  const int width = textWidth(font, text);
  textTop(right - width, top, font, text);
}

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

int DisplayService::zzWidth(int level) {
  const uint8_t* z_font = level == 0 ? kFont10 : kFont9;
  const uint8_t* zz_font = level == 0 ? kFont9 : kFont8;
  return textWidth(z_font, "Z") + 1 + textWidth(zz_font, "z") + 3;
}

void DisplayService::drawZz(int x, int top, int level) {
  const uint8_t* z_font = level == 0 ? kFont10 : kFont9;
  const uint8_t* zz_font = level == 0 ? kFont9 : kFont8;
  const int z_width = textWidth(z_font, "Z");
  drawScrolledString(top, z_font, "Z", x);
  drawScrolledString(top + 1, zz_font, "z", x + z_width + 1);
}

// Draws text at a possibly negative x. U8g2 coordinates are unsigned, so a
// partially visible leftmost glyph is drawn at x=0, captured from the
// framebuffer, cleared and blitted to its true pixel offset. This keeps the
// marquee pixel-smooth instead of jumping by character.
void DisplayService::drawScrolledString(int top, const uint8_t* font,
                                        const String& text, int x) {
  if (text.length() == 0 || x >= kWidth) {
    return;
  }
  g_display.setFont(font);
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
  if (index >= text.length()) {
    return;
  }

  int draw_x = x + pen;
  g_display.setFont(font);
  const int baseline = top + static_cast<int>(g_display.getAscent());
  if (draw_x >= 0) {
    g_display.drawUTF8(static_cast<u8g2_uint_t>(draw_x),
                       static_cast<u8g2_uint_t>(baseline),
                       text.substring(index).c_str());
    return;
  }

  const size_t next = utf8Next(text, index);
  const String glyph = text.substring(index, next);
  const int glyph_width = textWidth(font, glyph);
  const int glyph_top = top;
  const int glyph_height =
      static_cast<int>(g_display.getAscent()) -
      static_cast<int>(g_display.getDescent());
  if (glyph_width <= 0 || glyph_width > 32 || glyph_height <= 0 ||
      glyph_height > 32) {
    if (draw_x + glyph_width > 0) {
      g_display.drawUTF8(
          static_cast<u8g2_uint_t>(draw_x + glyph_width),
          static_cast<u8g2_uint_t>(baseline), text.substring(next).c_str());
    }
    return;
  }

  // Place the glyph at x=0, lift its pixels, clear the footprint, then blit at
  // its true offset (dropping the columns left of the screen).
  g_display.setFont(font);
  g_display.drawUTF8(0, static_cast<u8g2_uint_t>(baseline), glyph.c_str());
  uint8_t bits[32][32];
  uint8_t* buffer = g_display.getBufferPtr();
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
  if (next < text.length()) {
    g_display.drawUTF8(
        static_cast<u8g2_uint_t>(draw_x + glyph_width),
        static_cast<u8g2_uint_t>(baseline), text.substring(next).c_str());
  }
}

// ---------------------------------------------------------------------------
// Render
// ---------------------------------------------------------------------------

void DisplayService::render(uint32_t now) {
  const char* reason = "status";
  const State next = resolveState(&reason);
  if (next != state_) {
    if (log_ != nullptr) {
      log_->info("DISP", "state %s -> %s", stateName(state_), stateName(next));
    }
    state_ = next;
  }
  state_reason_ = reason;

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
    case State::Splash:
      renderSplash();
      break;
    case State::LinkDown:
      renderLinkDown();
      break;
    case State::Status:
    default:
      renderStatus(now);
      break;
  }

  g_display.setMaxClipWindow();
  g_display.setDrawColor(1);
  if (ready_) {
    g_display.sendBuffer();
  }
}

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

void DisplayService::renderConnecting() {
  textTop(0, 0, kFont10, "Connecting...");
  g_display.drawLine(0, 13, 127, 13);
  textTop(0, 16, kFont8, "SSID");
  String ssid = network_->ssid();
  if (ssid.length() == 0) {
    ssid = "(none)";
  }
  textTop(0, 25, kFont8, ssid);
  textTop(0, 42, kFont8, "Please wait");
}

void DisplayService::renderMenu() {
  buildMenuModel();
  const uint8_t* row_fonts[5] = {kFont7, kFont8, kFont12, kFont8, kFont7};
  const bool has_selection = menu_model_.selected > 0;
  for (int row = 0; row < 5; ++row) {
    const MenuRow& item = menu_model_.rows[row];
    const uint8_t* font = row_fonts[row];
    if (row == 2 && !has_selection) {
      font = kFont8;
    }
    if (item.dash) {
      textTop(10, item.y, font, "-");
      continue;
    }
    textTop(10, item.y, font, twoDigit(item.index));
    if (item.offline) {
      drawZz(26, item.y, row == 2 ? 0 : 1);
    }
    if (item.name.length() > 0) {
      textTop(item.name_x, item.y, font, item.name);
    }
    if (row == 2 && has_selection) {
      g_display.drawDisc(4, item.y + 6, 2);
    }
  }
}

void DisplayService::renderRejection() {
  String tag = tag_service_->rejectTag();
  if (static_cast<int32_t>(debug_reject_until_ - tag_service_->rejectUntil()) >
      0) {
    tag = debug_reject_tag_;
  }
  textTopCenter(20, kFont10, "No free slot");
  textTopCenter(38, kFont8, tag);
}

void DisplayService::renderWarning() {
  g_display.drawFrame(0, 0, 128, 64);
  const char* message =
      warning_code_ == 0 ? "No device selected" : "Device unavailable";
  textTopCenter(26, kFont10, message);
}

void DisplayService::renderBrightness() {
  const String title = String(identity_->deviceName()) + ".local";
  textTopCenter(0, kFont10, title);
  g_display.drawLine(0, 13, 127, 13);
  textTopCenter(18, kFont10, "Brightness");
  g_display.drawFrame(8, 34, 112, 14);
  float level = static_cast<float>(config_->config().led_brightness) / 100.0f;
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
  char percent[8];
  snprintf(percent, sizeof(percent), "%d%%",
           static_cast<int>(config_->config().led_brightness + 0.5f));
  textTopCenter(51, kFont10, percent);
}

void DisplayService::renderVolume() {
  const String title = String(identity_->deviceName()) + ".local";
  textTopCenter(0, kFont10, title);
  g_display.drawLine(0, 13, 127, 13);
  textTopCenter(18, kFont10, "Volume");
  g_display.drawFrame(8, 34, 112, 14);
  float level = config_->config().stored_volume;
  if (isnan(level)) {
    level = 0.5f;
  }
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
  char percent[8];
  snprintf(percent, sizeof(percent), "%d%%",
           static_cast<int>(level * 100.0f + 0.5f));
  textTopCenter(51, kFont10, percent);
}

void DisplayService::renderSplash() {
  const String host = String(identity_->deviceName()) + ".local";
  textTopCenter(20, kFont10, host);
  textTopCenter(38, kFont10, network_->ip());
  textTopCenter(52, kFont8, String("v") + VULPDEX_VERSION);
}

void DisplayService::renderLinkDown() {
  const int phase = static_cast<int>((millis() / 125UL) % 8UL);
  const int cx = 96;
  const int cy = 26;
  const int radius = 16;
  drawHaLogo(14, 4, 36);
  for (int k = 0; k < 8; ++k) {
    const int index = (phase - k + 8) % 8;
    const int dot = (k == 0) ? 3 : (k <= 2 ? 2 : 1);
    const float angle = static_cast<float>(index) * 0.7853982f;
    const int x = cx + static_cast<int>(lroundf(radius * cosf(angle)));
    const int y = cy + static_cast<int>(lroundf(radius * sinf(angle)));
    g_display.drawDisc(x, y, dot);
  }
  textTopCenter(50, kFont8, "Connection lost");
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

void DisplayService::renderStatus(uint32_t now) {
  String tag;
  int slot = 0;
  String playlist;
  String raw_name;
  const bool present = activeCartridge(tag, slot, playlist, raw_name);
  active_tag_ = tag;
  active_slot_ = slot;
  active_playlist_ = playlist;

  bool user_valid = false;
  bool device_valid = false;
  bool device_offline = false;
  const String user_label = selectedUserLabel(user_valid);
  const String device_label = selectedDeviceLabel(device_valid, device_offline);

  const String name =
      present ? (raw_name.length() == 0 ? String("Unconfigured") : raw_name)
              : String("Insert cartridge");

  String line1 = name;
  bool scrollable = false;
  bool line1_offline = false;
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
    String random_pick;
    {
      StateGuard guard(__FILE__, __LINE__);
      random_pick = random_pick_;
    }
    if (random_pick.length() > 0) {
      line1 = "Random: " + random_pick;
      scrollable = true;
    }
  } else if (present && playlist == "resume" && resume_context_.length() > 0) {
    const String combined = "Resume: " + resume_context_;
    line1 = textWidth(kFont10, combined) > 128 ? resume_context_ : combined;
    scrollable = true;
  }

  l1_text_ = line1;
  l1_scrollable_ = scrollable;
  l1_offline_ = line1_offline;

  g_display.setClipWindow(0, 0, 127, 12);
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

  // Line 2: title/artist only while a cartridge is present.
  if (present && now_playing_.length() > 0) {
    const String song = now_playing_;
    l2_text_ = song;
    const int width = textWidth(kFont10, song);
    g_display.setClipWindow(0, 13, 127, 38);
    if (width <= 128) {
      l2_mode_ = "fit";
      l2_x_ = (128 - width) / 2;
      l2_offset_ = 0;
      textTopCenter(13, kFont10, song);
    } else {
      const uint32_t span = 128UL + static_cast<uint32_t>(width);
      const uint32_t offset = (now / 50UL) % span;
      const int x = 128 - static_cast<int>(offset);
      l2_mode_ = "marquee";
      l2_x_ = x;
      l2_offset_ = static_cast<int>(offset);
      drawScrolledString(13, kFont10, song, x);
    }
    g_display.setMaxClipWindow();
  }

  // Line 3: user left, device right.
  l3_user_ = user_label;
  l3_device_ = device_label;
  g_display.setClipWindow(0, 26, 56, 38);
  if (user_label.length() > 0) {
    l3_user_x_ = 0;
    l3_user_clipped_ = textWidth(kFont10, user_label) > 56;
    textTop(0, 26, kFont10, user_label);
  }
  g_display.setMaxClipWindow();

  g_display.setClipWindow(72, 26, 127, 38);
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

  // Liked Songs heart, centered between the user and device columns. It is
  // drawn only while a track exists, so an empty player leaves line 3 as it
  // was. The 12 px cell occupies x 58-69 and clears both text clips.
  l3_like_visible_ = now_playing_.length() > 0;
  l3_liked_ = like_liked_;
  if (l3_like_visible_) {
    l3_like_x_ = 58;
    drawMdiSmallIconAt(l3_like_x_, 26,
                       l3_liked_ ? kMdiHeart : kMdiHeartOutline);
  }

  g_display.drawLine(0, kDividerY, 127, kDividerY);

  int kind = 0;
  if (present) {
    if (cart_kind_override_ >= 0) {
      kind = cart_kind_override_;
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

void DisplayService::renderIcons(uint32_t now, bool cartridge_present,
                                 int cartridge_kind) {
  bool present = cartridge_present;
  if (cart_presence_mode_ == "present") {
    present = true;
  } else if (cart_presence_mode_ == "absent") {
    present = false;
  }
  icon_present_ = present;

  if (present != cart_prev_present_) {
    cart_prev_present_ = present;
    cart_anim_dir_ = present ? 1 : -1;
    cart_anim_start_ms_ = now;
    if (log_ != nullptr) {
      log_->info("DISP", "cartridge %s animation start",
                 present ? "insert" : "remove");
    }
  }

  float t = 1.0f;
  int oy = 0;
  bool draw = false;
  if (cart_slide_override_ != -999) {
    oy = cart_slide_override_;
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
    draw = true;
    oy = 0;
  } else {
    // Absent with no animation in flight: the shell is fully removed.
    oy = -kSlidePx;
  }

  const bool visible = draw && oy > -kSlidePx;
  icon_visible_ = visible;
  icon_oy_ = oy;
  icon_t_ = t;
  icon_dir_ = present ? 1 : -1;
  icon_kind_ = cartridge_kind;

  const int px = kCartridgeX;
  const int py = kIconY;
  g_display.setClipWindow(px, py, px + 19, py + 19);

  // Static tray, drawn first and always behind the shell. Its whole outline
  // sits inside the shell footprint, so a seated cartridge covers it.
  tray_drawn_ = tray_enabled_;
  if (tray_enabled_) {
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

  String transport = playback_state_;
  if (transport == "playing") {
    icon_transport_ = 0;
    drawTransport(38, kIconY, "playing");
  } else if (transport == "paused") {
    icon_transport_ = 1;
    drawTransport(38, kIconY, "paused");
  } else {
    icon_transport_ = 2;
    drawTransport(38, kIconY, "stopped");
  }

  const int play_mode = config_->config().play_mode;
  icon_shuffle_ = play_mode;
  drawShuffle(70, kIconY, play_mode);

  const int repeat = config_->config().repeat;
  icon_repeat_ = repeat;
  drawRepeat(102, kIconY, repeat);
}

// ---------------------------------------------------------------------------
// Vector icons
// ---------------------------------------------------------------------------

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
  const int total = y2 - y0;
  if (total <= 0) {
    return;
  }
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

void DisplayService::drawTransport(int x, int y, const String& state) {
  const uint8_t* icon = kMdiStop;
  if (state == "playing") {
    icon = kMdiPlay;
  } else if (state == "paused") {
    icon = kMdiPause;
  }
  drawMdiIconAt(x, y, icon);
}

void DisplayService::drawShuffle(int x, int y, int mode) {
  // The reference prints MDI shuffle-disabled for Normal, shuffle for Random
  // and auto-fix for Random Enhanced.
  const uint8_t* icon = kMdiShuffleDisabled;
  if (mode == 1) {
    icon = kMdiShuffle;
  } else if (mode == 2) {
    icon = kMdiAutoFix;
  }
  drawMdiIconAt(x, y, icon);
}

void DisplayService::drawRepeat(int x, int y, int mode) {
  // The reference prints repeat (all), repeat-once (one) and repeat-off (off).
  const uint8_t* icon = kMdiRepeatOff;
  if (mode == 1) {
    icon = kMdiRepeatAll;
  } else if (mode == 2) {
    icon = kMdiRepeatOnce;
  }
  drawMdiIconAt(x, y, icon);
}

void DisplayService::drawHaLogo(int x, int y, int size) {
  const int roof = y + size / 2;
  g_display.drawLine(x, roof, x + size / 2, y);
  g_display.drawLine(x + size / 2, y, x + size, roof);
  g_display.drawLine(x + size / 6, roof - 2, x + size / 6, y + size);
  g_display.drawLine(x + size / 6, y + size, x + size - size / 6, y + size);
  g_display.drawLine(x + size - size / 6, y + size, x + size - size / 6,
                     roof - 2);
  const int cx = x + size / 2;
  g_display.drawLine(cx, roof + 1, cx, y + size - 4);
  g_display.drawLine(cx, roof + 7, cx - 6, roof + 7);
  g_display.drawLine(cx, roof + 12, cx + 6, roof + 12);
  g_display.drawDisc(cx - 6, roof + 7, 2);
  g_display.drawDisc(cx + 6, roof + 12, 2);
}

// ---------------------------------------------------------------------------
// Mirror
// ---------------------------------------------------------------------------

String DisplayService::mirrorJson(bool include_framebuffer) {
  String out;
  out.reserve(include_framebuffer ? 5200 : 3000);
  out += "{\"state\":\"";
  out += stateName(state_);
  out += "\",\"reason\":\"";
  out += state_reason_;
  out += "\",\"present\":";
  out += present_ ? "true" : "false";
  out += ",\"ready\":";
  out += ready_ ? "true" : "false";
  out += ",\"address\":";
  out += String(address_);
  out += ",\"tag\":{\"active\":\"";
  appendEscaped(out, active_tag_);
  out += "\",\"slot\":";
  out += String(active_slot_);
  out += ",\"playlist\":\"";
  appendEscaped(out, active_playlist_);
  out += "\",\"mode\":\"";
  appendEscaped(out, tag_mode_);
  out += "\",\"override\":\"";
  appendEscaped(out, tag_override_);
  out += "\"}";

  out += ",\"line1\":{\"text\":\"";
  appendEscaped(out, l1_text_);
  out += "\",\"mode\":\"";
  appendEscaped(out, l1_mode_);
  out += "\",\"width_px\":";
  out += String(l1_width_);
  out += ",\"x\":";
  out += String(l1_x_);
  out += ",\"scrollable\":";
  out += l1_scrollable_ ? "true" : "false";
  out += ",\"offline_marker\":";
  out += l1_offline_ ? "true" : "false";
  out += '}';

  out += ",\"line2\":{\"text\":\"";
  appendEscaped(out, l2_text_);
  out += "\",\"mode\":\"";
  appendEscaped(out, l2_mode_);
  out += "\",\"x\":";
  out += String(l2_x_);
  out += ",\"offset_px\":";
  out += String(l2_offset_);
  out += '}';

  out += ",\"line3\":{\"user\":{\"text\":\"";
  appendEscaped(out, l3_user_);
  out += "\",\"x\":";
  out += String(l3_user_x_);
  out += ",\"clipped\":";
  out += l3_user_clipped_ ? "true" : "false";
  out += "},\"device\":{\"text\":\"";
  appendEscaped(out, l3_device_);
  out += "\",\"x\":";
  out += String(l3_device_x_);
  out += ",\"right_aligned\":";
  out += l3_device_right_ ? "true" : "false";
  out += ",\"clipped\":";
  out += l3_device_clipped_ ? "true" : "false";
  out += ",\"offline\":";
  out += l3_device_offline_ ? "true" : "false";
  out += "},\"like\":{\"visible\":";
  out += l3_like_visible_ ? "true" : "false";
  out += ",\"liked\":";
  out += l3_liked_ ? "true" : "false";
  out += ",\"known\":";
  out += like_known_ ? "true" : "false";
  out += ",\"x\":";
  out += String(l3_like_x_);
  out += ",\"width\":";
  out += String(kMdiSmallWidth);
  out += "}}";

  buildMenuModel();
  out += ",\"menu\":{\"open\":";
  out += menu_open_ ? "true" : "false";
  out += ",\"device\":";
  out += menu_device_ ? "true" : "false";
  out += ",\"count\":";
  out += String(menu_model_.count);
  out += ",\"selected\":";
  out += String(menu_model_.selected);
  out += ",\"start\":";
  out += String(menu_model_.start);
  out += ",\"dirty\":";
  out += menu_dirty_ ? "true" : "false";
  out += ",\"rows\":[";
  for (int row = 0; row < 5; ++row) {
    if (row != 0) {
      out += ',';
    }
    const MenuRow& item = menu_model_.rows[row];
    out += "{\"row\":";
    out += String(item.row);
    out += ",\"y\":";
    out += String(item.y);
    out += ",\"index\":";
    out += String(item.index);
    out += ",\"dash\":";
    out += item.dash ? "true" : "false";
    out += ",\"offline\":";
    out += item.offline ? "true" : "false";
    out += ",\"font_px\":";
    out += String(item.font_px);
    out += ",\"name_x\":";
    out += String(item.name_x);
    out += ",\"name\":\"";
    appendEscaped(out, item.name);
    out += "\"}";
  }
  out += "]}";

  out += ",\"icons\":{\"cartridge_present\":";
  out += icon_present_ ? "true" : "false";
  out += ",\"visible\":";
  out += icon_visible_ ? "true" : "false";
  out += ",\"oy\":";
  out += String(icon_oy_);
  out += ",\"t\":";
  out += String(icon_t_, 3);
  out += ",\"dir\":";
  out += String(icon_dir_);
  out += ",\"kind\":";
  out += String(icon_kind_);
  out += ",\"transport\":";
  out += String(icon_transport_);
  out += ",\"shuffle\":";
  out += String(icon_shuffle_);
  out += ",\"repeat\":";
  out += String(icon_repeat_);
  out += ",\"tray_drawn\":";
  out += tray_drawn_ ? "true" : "false";
  out += ",\"tray_enabled\":";
  out += tray_enabled_ ? "true" : "false";
  out += "}";

  out += ",\"playback\":{\"state\":\"";
  appendEscaped(out, playback_state_);
  out += "\",\"now_playing\":\"";
  appendEscaped(out, now_playing_);
  out += "\",\"progress_ms\":";
  out += String(playback_progress_ms_);
  out += ",\"duration_ms\":";
  out += String(playback_duration_ms_);
  out += "}";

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
  out += (volume_ramp_ || deadlineActive(millis(), volume_until_)) ? "true"
                                                                   : "false";
  out += ",\"ramp\":";
  out += volume_ramp_ ? "true" : "false";
  out += ",\"value\":";
  out += String(config_->config().stored_volume, 3);
  {
    float level = config_->config().stored_volume;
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
  out += "},\"splash\":{\"shown\":";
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
  appendEscaped(out, String("v") + VULPDEX_VERSION);
  out += "\",\"line_ys\":[20,38,52]}";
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
  out += "\",\"spinner_center\":[96,26],\"spinner_radius\":16,"
         "\"spinner_phase\":";
  out += String(static_cast<int>((millis() / 125UL) % 8UL));
  out += ",\"spinner_step_ms\":125,\"text_y\":50,"
         "\"text\":\"Connection lost\"}";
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

  out += ",\"geometry\":{\"width\":128,\"height\":64,\"line1_y\":0,"
         "\"line2_y\":13,\"line3_y\":26,\"divider_y\":41,\"icon_y\":44,"
         "\"menu_rows\":[3,12,23,38,49],\"refresh_ms\":250}";
  out += ",\"render\":{\"renders\":";
  out += String(renders_);
  out += ",\"last_ms\":";
  out += String(last_refresh_ms_);
  out += '}';

  if (include_framebuffer) {
    out += ",\"framebuffer\":{\"format\":\"u8g2_page_lsb\",\"width\":128,"
           "\"height\":64,\"bytes\":1024,\"hex\":\"";
    const uint8_t* buffer = g_display.getBufferPtr();
    static const char* hex = "0123456789abcdef";
    for (int i = 0; i < 1024; ++i) {
      const uint8_t value = buffer != nullptr ? buffer[i] : 0;
      out += hex[(value >> 4) & 0x0F];
      out += hex[value & 0x0F];
    }
    out += "\"}";
  }

  out += '}';
  return out;
}

#include "config_store.h"

#include <stdio.h>
#include <string.h>

#include "log.h"
#include "nvs_guard.h"
#include "state_lock.h"
#include "version.h"

namespace {
// nvs namespace names. The config namespace keeps its original internal name
// so the rebrand does not orphan the stored settings on existing devices.
constexpr const char* kNamespace = "vulpdex";


constexpr const char* kLegacyNamespace = "jukeslot";
constexpr const char* kNetworkNamespace = "net";
constexpr const char* kMqttNamespace = "mqtt";

// nvs keys for the eight palette mains, animation order
const char* const kPaletteKeys[LedConfig::kAnimationCount][2] = {
    {"lp_idle_a", "lp_idle_b"},
    {"lp_norm_a", "lp_norm_b"},
    {"lp_rand_a", "lp_rand_b"},
};




// namespaces cleared by a factory reset
const char* const kAllNamespaces[] = {
    "jukify", "jukeslot", "net", "mqtt", "slots", "users",
    "devices", "sel",      "counters", "spotify", "utok", "last"};
constexpr size_t kAllNamespaceCount =
    sizeof(kAllNamespaces) / sizeof(kAllNamespaces[0]);

// bounded copy into a char buffer
void copyString(char* dst, size_t cap, const String& src) {
  if (cap == 0) {
    return;
  }
  strncpy(dst, src.c_str(), cap - 1);
  dst[cap - 1] = '\0';
}



// write a string or remove the key when empty
bool putOptionalString(Preferences& prefs, const char* key, const char* value) {
  if (value != nullptr && value[0] != '\0') {
    return prefs.putString(key, value) > 0;
  }
  prefs.remove(key);
  return true;
}

// a pin must be six digits
bool validPinString(const char* value) {
  if (value == nullptr) {
    return false;
  }
  size_t length = strlen(value);
  if (length != 6) {
    return false;
  }
  for (size_t i = 0; i < length; ++i) {
    if (value[i] < '0' || value[i] > '9') {
      return false;
    }
  }
  return true;
}
}  

// locked settings snapshots
DeviceConfig ConfigStore::config() const {
  StateGuard guard(__FILE__, __LINE__);
  return config_;
}

// return network settings as a snapshot, not a live reference
NetworkConfig ConfigStore::network() const {
  StateGuard guard(__FILE__, __LINE__);
  return network_;
}

// return mqtt settings as a snapshot, not a live reference
MqttConfig ConfigStore::mqtt() const {
  StateGuard guard(__FILE__, __LINE__);
  return mqtt_;
}

bool ConfigStore::webPinEnabled() const {
  StateGuard guard(__FILE__, __LINE__);
  return config_.web_pin_enabled;
}

// open nvs, create defaults and count the boot
bool ConfigStore::begin() {
  defaults_written_ = false;
  ready_ = false;

  bool exists = false;
  uint32_t raw_boot = 0;
  {
    // probe for an existing schema before opening
    Preferences probe;
    bool opened = probe.begin(kNamespace, true);
    if (!opened) {
      NvsGuard::logOpenFailure(log_, kNamespace, false);
    }
    if (opened) {
      exists = probe.isKey("schema");
      raw_boot = probe.getULong("boot", 0);
      probe.end();
    }
    log_.info("NVS", "probe namespace=%d schema_key=%d raw_boot=%lu",
              opened ? 1 : 0, exists ? 1 : 0,
              static_cast<unsigned long>(raw_boot));
  }

  if (!prefs_.begin(kNamespace, false)) {
    NvsGuard::logOpenFailure(log_, kNamespace, false);
    return false;
  }

  if (!exists) {
    
    
    if (migrateLegacyNamespace()) {
      exists = true;
    }
  }

  // write defaults when nothing exists
  if (!exists) {
    log_.info("NVS", "no schema found, writing defaults");
    if (!writeDefaults()) {
      return false;
    }
    defaults_written_ = true;
  } else {
    loadExisting();
  }

  // rewrite defaults when the schema changed
  if (config_.schema != kSchemaVersion) {
    log_.warn("NVS", "schema %u differs from %u, rewriting defaults",
              static_cast<unsigned>(config_.schema),
              static_cast<unsigned>(kSchemaVersion));
    // keep a compact backup of the rejected namespace in the log before the
    // defaults overwrite it
    NvsGuard::logNamespaceBackup(log_, kNamespace);
    if (!writeDefaults()) {
      return false;
    }
    defaults_written_ = true;
  }

  // count this boot and store the version
  boot_count_ = prefs_.getULong("boot", 0) + 1;
  size_t boot_written = 0;
  if (NvsGuard::allowWrite(log_, kNamespace, "boot")) {
    boot_written = prefs_.putULong("boot", boot_count_);
    if (boot_written != sizeof(uint32_t)) {
      NvsGuard::logWriteFailure(log_, kNamespace, "boot", sizeof(uint32_t),
                                boot_written);
    }
    prefs_.putString("version", JUKIFY_VERSION);
  } else {
    log_.warn("NVS", "boot counter not persisted; continuing in RAM");
  }
  log_.info("NVS", "boot counter %lu (raw %lu, stored %u bytes)",
            static_cast<unsigned long>(boot_count_),
            static_cast<unsigned long>(raw_boot),
            static_cast<unsigned>(boot_written));

  // load the network and mqtt settings
  loadNetwork();
  loadMqtt();

  ready_ = true;
  logSummary();
  return true;
}

bool ConfigStore::migrateLegacyNamespace() {
  Preferences legacy;
  if (!legacy.begin(kLegacyNamespace, true)) {
    return false;
  }
  if (!legacy.isKey("schema")) {
    legacy.end();
    return false;
  }

  bool ok = true;
  unsigned copied = 0;

  
  if (legacy.isKey("schema")) {
    ok = prefs_.putUShort("schema", legacy.getUShort("schema", kSchemaVersion)) && ok;
    ++copied;
  }
  if (legacy.isKey("play_mode")) {
    ok = prefs_.putUChar("play_mode", legacy.getUChar("play_mode", 0)) && ok;
    ++copied;
  }
  if (legacy.isKey("led_brightness")) {
    ok = prefs_.putUChar("led_brightness", legacy.getUChar("led_brightness", 20)) && ok;
    ++copied;
  }
  if (legacy.isKey("repeat")) {
    ok = prefs_.putUChar("repeat", legacy.getUChar("repeat", 0)) && ok;
    ++copied;
  }
  if (legacy.isKey("shuffle")) {
    ok = prefs_.putBool("shuffle", legacy.getBool("shuffle", false)) && ok;
    ++copied;
  }
  if (legacy.isKey("web_pin_enabled")) {
    ok = prefs_.putBool("web_pin_enabled",
                        legacy.getBool("web_pin_enabled", false)) && ok;
    ++copied;
  }
  if (legacy.isKey("stored_volume")) {
    ok = prefs_.putFloat("stored_volume",
                         legacy.getFloat("stored_volume", 0.5f)) && ok;
    ++copied;
  }
  if (legacy.isKey("boot")) {
    ok = prefs_.putULong("boot", legacy.getULong("boot", 0)) && ok;
    ++copied;
  }

  
  const char* const kStringKeys[] = {"user", "device", "pin", "version",
                                     "probe"};
  for (const char* key : kStringKeys) {
    if (!legacy.isKey(key)) {
      continue;
    }
    String value = legacy.getString(key, "");
    if (value.length() == 0) {
      prefs_.remove(key);
    } else {
      ok = prefs_.putString(key, value) > 0 && ok;
    }
    ++copied;
  }

  legacy.end();

  if (!ok) {
    log_.error("NVS",
               "legacy namespace migration incomplete; keeping jukeslot as a "
               "fallback");
    return false;
  }

  log_.info("NVS",
            "one-time migration: copied %u keys from legacy 'jukeslot' to "
            "'jukify'; legacy namespace left untouched",
            copied);
  return true;
}

void ConfigStore::loadExisting() {
  config_.schema = prefs_.getUShort("schema", kSchemaVersion);
  copyString(config_.user, sizeof(config_.user), prefs_.getString("user", ""));
  copyString(config_.device, sizeof(config_.device), prefs_.getString("device", ""));
  config_.play_mode = prefs_.getUChar("play_mode", 0);
  config_.led_brightness = prefs_.getUChar("led_brightness", 20);
  config_.led_idle_brightness =
      prefs_.getUChar("led_idle", 12);
  {
    const float level = prefs_.getFloat("stored_volume", 0.5f);
    config_.stored_volume =
        static_cast<uint8_t>(level * 100.0f + 0.5f);
  }
  config_.shuffle = prefs_.getBool("shuffle", false);
  config_.repeat = prefs_.getUChar("repeat", 0);
  config_.web_pin_enabled = prefs_.getBool("web_pin_enabled", false);
  config_.led_count = prefs_.getUChar("led_count", LedConfig::kDefaultCount);
  config_.led_progress_bar = prefs_.getBool("led_progress_bar", true);
  config_.show_cartridge_line = prefs_.getBool("show_cart_line", true);
  for (uint8_t anim = 0; anim < LedConfig::kAnimationCount; ++anim) {
    for (uint8_t slot = 0; slot < 2; ++slot) {
      config_.led_palette[anim][slot] =
          prefs_.getULong(kPaletteKeys[anim][slot],
                          LedConfig::kDefaultPalette[anim][slot]) &
          0x00FFFFFFu;
    }
  }
  copyString(pin_, sizeof(pin_), prefs_.getString("pin", "000000"));
  if (!validPinString(pin_)) {
    snprintf(pin_, sizeof(pin_), "000000");
  }

  if (config_.led_brightness > 100) {
    config_.led_brightness = 100;
  }
  if (config_.led_idle_brightness > 100) {
    config_.led_idle_brightness = 100;
  }
  if (config_.led_count < LedConfig::kMinCount ||
      config_.led_count > LedConfig::kMaxCount) {
    config_.led_count = LedConfig::kDefaultCount;
  }
  if (config_.stored_volume > 100) {
    config_.stored_volume = 50;
  }
  if (config_.repeat > 2) {
    config_.repeat = 0;
  }
  // the old smart mode is gone; keep the random shuffle setting
  if (config_.play_mode > 2) {
    config_.play_mode = 0;
  } else if (config_.play_mode == 2) {
    config_.play_mode = 1;
  }
}

// write fresh defaults but keep a custom pin
bool ConfigStore::writeDefaults() {
  
  // reset settings but keep a custom pin
  char kept_pin[sizeof(pin_)] = "000000";
  String stored_pin = prefs_.getString("pin", "000000");
  copyString(kept_pin, sizeof(kept_pin), stored_pin);
  if (!validPinString(kept_pin)) {
    snprintf(kept_pin, sizeof(kept_pin), "000000");
  }

  config_ = DeviceConfig();
  config_.schema = kSchemaVersion;

  if (!NvsGuard::allowWrite(log_, kNamespace, "defaults")) {
    log_.error("NVS", "defaults not written; keeping the previous namespace");
    return false;
  }
  prefs_.clear();
  bool ok = true;
  ok = prefs_.putUShort("schema", config_.schema) && ok;
  ok = putOptionalString(prefs_, "user", config_.user) && ok;
  ok = putOptionalString(prefs_, "device", config_.device) && ok;
  ok = prefs_.putUChar("play_mode", config_.play_mode) && ok;
  ok = prefs_.putUChar("led_brightness", config_.led_brightness) && ok;
  ok = prefs_.putUChar("led_idle", config_.led_idle_brightness) &&
       ok;
  ok = prefs_.putFloat("stored_volume", config_.storedVolumeLevel()) && ok;
  ok = prefs_.putBool("shuffle", config_.shuffle) && ok;
  ok = prefs_.putUChar("repeat", config_.repeat) && ok;
  ok = prefs_.putBool("web_pin_enabled", config_.web_pin_enabled) && ok;
  ok = prefs_.putUChar("led_count", config_.led_count) && ok;
  ok = prefs_.putBool("led_progress_bar", config_.led_progress_bar) && ok;
  ok = prefs_.putBool("show_cart_line", config_.show_cartridge_line) && ok;
  for (uint8_t anim = 0; anim < LedConfig::kAnimationCount; ++anim) {
    for (uint8_t slot = 0; slot < 2; ++slot) {
      ok = prefs_.putULong(kPaletteKeys[anim][slot],
                           config_.led_palette[anim][slot]) &&
           ok;
    }
  }
  if (strcmp(kept_pin, "000000") != 0) {
    ok = prefs_.putString("pin", kept_pin) && ok;
  }
  snprintf(pin_, sizeof(pin_), "%s", kept_pin);

  if (!ok) {
    NvsGuard::logWriteFailure(log_, kNamespace, "defaults", 1, 0);
  }
  return ok;
}

bool ConfigStore::setUser(const char* value) {
  StateGuard guard(__FILE__, __LINE__);
  copyString(config_.user, sizeof(config_.user), String(value));
  ++revision_;
  return ready_ && NvsGuard::allowWrite(log_, kNamespace, "user") &&
         putOptionalString(prefs_, "user", config_.user);
}

bool ConfigStore::setDevice(const char* value) {
  StateGuard guard(__FILE__, __LINE__);
  copyString(config_.device, sizeof(config_.device), String(value));
  ++revision_;
  return ready_ && NvsGuard::allowWrite(log_, kNamespace, "device") &&
         putOptionalString(prefs_, "device", config_.device);
}

bool ConfigStore::setPlayMode(uint8_t value) {
  StateGuard guard(__FILE__, __LINE__);
  if (value > 2) {
    return false;
  }
  config_.play_mode = value;
  ++revision_;
  return ready_ && NvsGuard::allowWrite(log_, kNamespace, "play_mode") &&
         prefs_.putUChar("play_mode", value);
}

bool ConfigStore::setLedBrightness(uint8_t value) {
  StateGuard guard(__FILE__, __LINE__);
  if (value > 100) {
    return false;
  }
  config_.led_brightness = value;
  ++revision_;
  return ready_ && NvsGuard::allowWrite(log_, kNamespace, "led_brightness") &&
         prefs_.putUChar("led_brightness", value);
}

bool ConfigStore::setLedIdleBrightness(uint8_t value) {
  StateGuard guard(__FILE__, __LINE__);
  if (value > 100) {
    return false;
  }
  config_.led_idle_brightness = value;
  ++revision_;
  return ready_ &&
         NvsGuard::allowWrite(log_, kNamespace, "led_idle") &&
         prefs_.putUChar("led_idle", value);
}

bool ConfigStore::setLedCount(uint8_t value) {
  StateGuard guard(__FILE__, __LINE__);
  if (value < LedConfig::kMinCount || value > LedConfig::kMaxCount) {
    return false;
  }
  config_.led_count = value;
  ++revision_;
  return ready_ && NvsGuard::allowWrite(log_, kNamespace, "led_count") &&
         prefs_.putUChar("led_count", value);
}

bool ConfigStore::setLedProgressBar(bool value) {
  StateGuard guard(__FILE__, __LINE__);
  config_.led_progress_bar = value;
  ++revision_;
  return ready_ && NvsGuard::allowWrite(log_, kNamespace, "led_progress_bar") &&
         prefs_.putBool("led_progress_bar", value);
}

bool ConfigStore::setShowCartridgeLine(bool value) {
  StateGuard guard(__FILE__, __LINE__);
  config_.show_cartridge_line = value;
  ++revision_;
  return ready_ && NvsGuard::allowWrite(log_, kNamespace, "show_cart_line") &&
         prefs_.putBool("show_cart_line", value);
}

bool ConfigStore::setLedPalette(
    const uint32_t palette[LedConfig::kAnimationCount][2]) {
  StateGuard guard(__FILE__, __LINE__);
  bool ok = true;
  for (uint8_t anim = 0; anim < LedConfig::kAnimationCount; ++anim) {
    for (uint8_t slot = 0; slot < 2; ++slot) {
      config_.led_palette[anim][slot] = palette[anim][slot] & 0x00FFFFFFu;
    }
  }
  ++revision_;
  if (!ready_ ||
      !NvsGuard::allowWrite(log_, kNamespace, "led_palette")) {
    return false;
  }
  for (uint8_t anim = 0; anim < LedConfig::kAnimationCount; ++anim) {
    for (uint8_t slot = 0; slot < 2; ++slot) {
      ok = prefs_.putULong(kPaletteKeys[anim][slot],
                           config_.led_palette[anim][slot]) &&
           ok;
    }
  }
  return ok;
}

bool ConfigStore::setStoredVolume(float value) {
  StateGuard guard(__FILE__, __LINE__);
  if (value < 0.0f || value > 1.0f) {
    return false;
  }
  const uint8_t percent =
      static_cast<uint8_t>(value * 100.0f + 0.5f);
  config_.stored_volume = percent;
  ++revision_;
  return ready_ && NvsGuard::allowWrite(log_, kNamespace, "stored_volume") &&
         prefs_.putFloat("stored_volume",
                         static_cast<float>(percent) / 100.0f);
}

// update brightness without an nvs write during a ramp
void ConfigStore::setLedBrightnessLive(uint8_t value) {
  StateGuard guard(__FILE__, __LINE__);
  if (value > 100) {
    return;
  }
  config_.led_brightness = value;
  ++revision_;
}

// update volume without an nvs write during a ramp
void ConfigStore::setStoredVolumeLive(float value) {
  StateGuard guard(__FILE__, __LINE__);
  if (value < 0.0f || value > 1.0f) {
    return;
  }
  config_.stored_volume = value;
  ++revision_;
}

bool ConfigStore::setShuffle(bool value) {
  StateGuard guard(__FILE__, __LINE__);
  config_.shuffle = value;
  ++revision_;
  return ready_ && NvsGuard::allowWrite(log_, kNamespace, "shuffle") &&
         prefs_.putBool("shuffle", value);
}

bool ConfigStore::setRepeat(uint8_t value) {
  StateGuard guard(__FILE__, __LINE__);
  if (value > 2) {
    return false;
  }
  config_.repeat = value;
  ++revision_;
  return ready_ && NvsGuard::allowWrite(log_, kNamespace, "repeat") &&
         prefs_.putUChar("repeat", value);
}

// adopt a player-reported repeat without an nvs write on every poll
void ConfigStore::setRepeatLive(uint8_t value) {
  StateGuard guard(__FILE__, __LINE__);
  if (value > 2) {
    return;
  }
  config_.repeat = value;
  ++revision_;
}

bool ConfigStore::setWebPinEnabled(bool value) {
  StateGuard guard(__FILE__, __LINE__);
  config_.web_pin_enabled = value;
  ++revision_;
  return ready_ && NvsGuard::allowWrite(log_, kNamespace, "web_pin_enabled") &&
         prefs_.putBool("web_pin_enabled", value);
}

// web pin handling
bool ConfigStore::pinIsDefault() const {
  StateGuard guard(__FILE__, __LINE__);
  return strcmp(pin_, "000000") == 0;
}

bool ConfigStore::verifyPin(const String& candidate) const {
  StateGuard guard(__FILE__, __LINE__);
  if (candidate.length() != 6) {
    return false;
  }
  
  // compare without an early exit
  unsigned char diff = 0;
  for (size_t i = 0; i < 6; ++i) {
    diff |= static_cast<unsigned char>(candidate[i]) ^
            static_cast<unsigned char>(pin_[i]);
  }
  return diff == 0;
}

// store the pin, or remove it when it is the default
bool ConfigStore::setPin(const String& value) {
  StateGuard guard(__FILE__, __LINE__);
  if (!validPinString(value.c_str())) {
    return false;
  }
  copyString(pin_, sizeof(pin_), value);
  bool ok = true;
  if (ready_) {
    if (!NvsGuard::allowWrite(log_, kNamespace, "pin")) {
      log_.error("NVS", "web PIN not persisted; RAM value still updated");
      return false;
    }
    if (value == "000000") {
      
      
      
      // remove the key when the pin is the default
      ok = prefs_.remove("pin");
    } else {
      ok = prefs_.putString("pin", pin_) > 0;
    }
  }
  if (!ok) {
    log_.error("NVS", "failed writing web PIN");
  }
  return ok;
}

// free form probe value
bool ConfigStore::setProbe(const char* value) {
  return ready_ && NvsGuard::allowWrite(log_, kNamespace, "probe") &&
         putOptionalString(prefs_, "probe", value ? value : "");
}

bool ConfigStore::debugSetSchema(uint16_t schema) {
  if (!ready_) {
    return false;
  }
  const bool ok = prefs_.putUShort("schema", schema) == sizeof(uint16_t);
  if (!ok) {
    NvsGuard::logWriteFailure(log_, kNamespace, "schema", sizeof(uint16_t), 0);
  }
  return ok;
}

String ConfigStore::probe() {
  return prefs_.getString("probe", "");
}

bool ConfigStore::loadNetwork() {
  network_ = NetworkConfig();

  Preferences net;
  if (!net.begin(kNetworkNamespace, true)) {
    log_.info("NVS", "net namespace absent, using compiled credentials");
    return true;
  }

  copyString(network_.ssid, sizeof(network_.ssid), net.getString("ssid", ""));
  copyString(network_.password, sizeof(network_.password),
             net.getString("password", ""));
  network_.static_ip = net.getBool("static", false);
  copyString(network_.ip, sizeof(network_.ip), net.getString("ip", ""));
  copyString(network_.mask, sizeof(network_.mask), net.getString("mask", ""));
  copyString(network_.gw, sizeof(network_.gw), net.getString("gw", ""));
  copyString(network_.dns1, sizeof(network_.dns1), net.getString("dns1", ""));
  copyString(network_.dns2, sizeof(network_.dns2), net.getString("dns2", ""));
  net.end();

  log_.info("NVS", "net namespace ssid='%s' password_set=%d static=%d ip='%s'",
            network_.ssid, network_.password[0] != '\0' ? 1 : 0,
            network_.static_ip ? 1 : 0, network_.ip);
  return true;
}

bool ConfigStore::saveNetwork(const NetworkConfig& cfg) {
  Preferences net;
  if (!net.begin(kNetworkNamespace, false)) {
    NvsGuard::logOpenFailure(log_, kNetworkNamespace, false);
    return false;
  }

  if (!NvsGuard::allowWrite(log_, kNetworkNamespace, "network")) {
    net.end();
    return false;
  }
  bool ok = true;
  ok = putOptionalString(net, "ssid", cfg.ssid) && ok;
  ok = putOptionalString(net, "password", cfg.password) && ok;
  ok = net.putBool("static", cfg.static_ip) && ok;
  ok = putOptionalString(net, "ip", cfg.ip) && ok;
  ok = putOptionalString(net, "mask", cfg.mask) && ok;
  ok = putOptionalString(net, "gw", cfg.gw) && ok;
  ok = putOptionalString(net, "dns1", cfg.dns1) && ok;
  ok = putOptionalString(net, "dns2", cfg.dns2) && ok;
  net.end();

  if (!ok) {
    log_.error("NVS", "failed writing network settings");
    return false;
  }

  {
    // publish the new settings atomically to every reader
    StateGuard guard(__FILE__, __LINE__);
    network_ = cfg;
    ++revision_;
  }
  log_.info("NVS", "net saved ssid='%s' password_set=%d static=%d ip='%s'",
            cfg.ssid, cfg.password[0] != '\0' ? 1 : 0,
            cfg.static_ip ? 1 : 0, cfg.ip);
  return true;
}

// clear only the network namespace
bool ConfigStore::clearNetwork() {
  Preferences net;
  if (!net.begin(kNetworkNamespace, false)) {
    NvsGuard::logOpenFailure(log_, kNetworkNamespace, false);
    return false;
  }
  if (!NvsGuard::allowWrite(log_, kNetworkNamespace, "clear")) {
    net.end();
    return false;
  }
  bool ok = net.clear();
  net.end();

  if (!ok) {
    log_.error("NVS", "failed clearing network settings");
    return false;
  }

  {
    StateGuard guard(__FILE__, __LINE__);
    network_ = NetworkConfig();
    ++revision_;
  }
  log_.info("NVS", "net namespace cleared, jukify settings untouched");
  return true;
}

// namespaces cleared by a factory reset
const char* const* ConfigStore::factoryResetNamespaces(size_t& count) {
  count = kAllNamespaceCount;
  return kAllNamespaces;
}

// clear every namespace and reset in-memory settings
bool ConfigStore::factoryResetAll() {
  bool ok = true;
  for (size_t i = 0; i < kAllNamespaceCount; ++i) {
    Preferences prefs;
    
    
    // open each namespace writable so it can be cleared
    if (!prefs.begin(kAllNamespaces[i], false)) {
      log_.error("NVS", "factory reset: cannot open namespace %s",
                 kAllNamespaces[i]);
      ok = false;
      continue;
    }
    if (!prefs.clear()) {
      log_.error("NVS", "factory reset: clear failed for namespace %s",
                 kAllNamespaces[i]);
      ok = false;
    }
    prefs.end();
  }

  
  
  // reset in-memory settings after clearing
  {
    StateGuard guard(__FILE__, __LINE__);
    config_ = DeviceConfig();
    network_ = NetworkConfig();
    mqtt_ = MqttConfig();
    snprintf(pin_, sizeof(pin_), "000000");
    ++revision_;
  }

  if (ok) {
    log_.warn("NVS",
              "FACTORY RESET: all %u namespaces cleared; reboot required for "
              "compiled defaults and PIN 000000",
              static_cast<unsigned>(kAllNamespaceCount));
  } else {
    log_.error("NVS", "factory reset completed with errors; see lines above");
  }
  return ok;
}

// read mqtt settings
bool ConfigStore::loadMqtt() {
  mqtt_ = MqttConfig();

  Preferences prefs;
  if (!prefs.begin(kMqttNamespace, true)) {
    log_.info("NVS", "mqtt namespace absent, bridge disabled by default");
    return true;
  }

  mqtt_.enabled = prefs.getBool("enabled", false);
  copyString(mqtt_.host, sizeof(mqtt_.host), prefs.getString("host", ""));
  mqtt_.port = prefs.getUShort("port", 1883);
  copyString(mqtt_.user, sizeof(mqtt_.user), prefs.getString("user", ""));
  copyString(mqtt_.password, sizeof(mqtt_.password),
             prefs.getString("password", ""));
  copyString(mqtt_.client_id, sizeof(mqtt_.client_id),
             prefs.getString("client_id", ""));
  mqtt_.discovery = prefs.getBool("discovery", false);
  prefs.end();

  if (mqtt_.port == 0) {
    mqtt_.port = 1883;
  }

  log_.info("NVS",
            "mqtt namespace enabled=%d host='%s' port=%u user_set=%d "
            "password_set=%d client_id='%s' discovery=%d",
            mqtt_.enabled ? 1 : 0, mqtt_.host,
            static_cast<unsigned>(mqtt_.port),
            mqtt_.user[0] != '\0' ? 1 : 0,
            mqtt_.password[0] != '\0' ? 1 : 0, mqtt_.client_id,
            mqtt_.discovery ? 1 : 0);
  return true;
}

// write mqtt settings
bool ConfigStore::saveMqtt(const MqttConfig& cfg) {
  Preferences prefs;
  if (!prefs.begin(kMqttNamespace, false)) {
    NvsGuard::logOpenFailure(log_, kMqttNamespace, false);
    return false;
  }

  if (!NvsGuard::allowWrite(log_, kMqttNamespace, "mqtt")) {
    prefs.end();
    return false;
  }
  bool ok = true;
  ok = prefs.putBool("enabled", cfg.enabled) && ok;
  ok = putOptionalString(prefs, "host", cfg.host) && ok;
  ok = prefs.putUShort("port", cfg.port == 0 ? 1883 : cfg.port) && ok;
  ok = putOptionalString(prefs, "user", cfg.user) && ok;
  ok = putOptionalString(prefs, "password", cfg.password) && ok;
  ok = putOptionalString(prefs, "client_id", cfg.client_id) && ok;
  ok = prefs.putBool("discovery", cfg.discovery) && ok;
  prefs.end();

  if (!ok) {
    log_.error("NVS", "failed writing mqtt settings");
    return false;
  }

  {
    // publish the new settings atomically to every reader
    StateGuard guard(__FILE__, __LINE__);
    mqtt_ = cfg;
    if (mqtt_.port == 0) {
      mqtt_.port = 1883;
    }
    ++revision_;
  }
  log_.info("NVS",
            "mqtt saved enabled=%d host='%s' port=%u user_set=%d "
            "password_set=%d client_id='%s' discovery=%d",
            cfg.enabled ? 1 : 0, cfg.host, static_cast<unsigned>(cfg.port),
            cfg.user[0] != '\0' ? 1 : 0,
            cfg.password[0] != '\0' ? 1 : 0, cfg.client_id,
            cfg.discovery ? 1 : 0);
  return true;
}

void ConfigStore::logSummary() const {
  log_.info("NVS",
            "schema=%u user='%s' device='%s' play=%u bright=%u led=%u "
            "volume=%.2f shuffle=%d repeat=%u web_pin=%d boot=%lu "
            "defaults_written=%d pin_set=%d",
            static_cast<unsigned>(config_.schema), config_.user, config_.device,
            static_cast<unsigned>(config_.play_mode),
            static_cast<unsigned>(config_.led_brightness),
            static_cast<unsigned>(config_.led_count),
            static_cast<double>(config_.storedVolumeLevel()),
            config_.shuffle ? 1 : 0,
            static_cast<unsigned>(config_.repeat),
            config_.web_pin_enabled ? 1 : 0,
            static_cast<unsigned long>(boot_count_), defaults_written_ ? 1 : 0,
            pinIsDefault() ? 0 : 1);
}

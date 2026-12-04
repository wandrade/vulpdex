#include "config_store.h"

#include <stdio.h>
#include <string.h>

#include "log.h"
#include "state_lock.h"
#include "version.h"

namespace {
constexpr const char* kNamespace = "vulpdex";
// Pre-0.12.0 settings namespace. It is read once for the migration and then
// left untouched as a fallback. Generic data namespaces never change.
constexpr const char* kLegacyNamespace = "jukeslot";
constexpr const char* kNetworkNamespace = "net";
constexpr const char* kMqttNamespace = "mqtt";

// Every namespace the firmware owns. Phase 10 factory reset clears each of
// these. "last" holds the last-played resume record; it is not in the plan's
// table list but it is device state and must not survive a factory reset.
const char* const kAllNamespaces[] = {
    "vulpdex", "jukeslot", "net", "mqtt", "slots", "users",
    "devices", "sel",      "counters", "spotify", "utok", "last"};
constexpr size_t kAllNamespaceCount =
    sizeof(kAllNamespaces) / sizeof(kAllNamespaces[0]);

void copyString(char* dst, size_t cap, const String& src) {
  if (cap == 0) {
    return;
  }
  strncpy(dst, src.c_str(), cap - 1);
  dst[cap - 1] = '\0';
}

// nvs_set_str rejects an empty value. Represent an empty string as a missing
// key; the read path already falls back to "".
bool putOptionalString(Preferences& prefs, const char* key, const char* value) {
  if (value != nullptr && value[0] != '\0') {
    return prefs.putString(key, value) > 0;
  }
  prefs.remove(key);
  return true;
}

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
}  // namespace

DeviceConfig ConfigStore::config() const {
  StateGuard guard(__FILE__, __LINE__);
  return config_;
}

bool ConfigStore::webPinEnabled() const {
  StateGuard guard(__FILE__, __LINE__);
  return config_.web_pin_enabled;
}

bool ConfigStore::begin() {
  defaults_written_ = false;
  ready_ = false;

  bool exists = false;
  uint32_t raw_boot = 0;
  {
    Preferences probe;
    bool opened = probe.begin(kNamespace, true);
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
    log_.error("NVS", "cannot open namespace %s", kNamespace);
    return false;
  }

  if (!exists) {
    // One-time 0.12.0 migration. Fresh units and earlier factory resets have
    // no legacy namespace, so this is a no-op there.
    if (migrateLegacyNamespace()) {
      exists = true;
    }
  }

  if (!exists) {
    log_.info("NVS", "no schema found, writing defaults");
    if (!writeDefaults()) {
      return false;
    }
    defaults_written_ = true;
  } else if (!loadExisting()) {
    return false;
  }

  if (config_.schema != kSchemaVersion) {
    log_.warn("NVS", "schema %u differs from %u, rewriting defaults",
              static_cast<unsigned>(config_.schema),
              static_cast<unsigned>(kSchemaVersion));
    if (!writeDefaults()) {
      return false;
    }
    defaults_written_ = true;
  }

  boot_count_ = prefs_.getULong("boot", 0) + 1;
  size_t boot_written = prefs_.putULong("boot", boot_count_);
  prefs_.putString("version", VULPDEX_VERSION);
  log_.info("NVS", "boot counter %lu (raw %lu, stored %u bytes)",
            static_cast<unsigned long>(boot_count_),
            static_cast<unsigned long>(raw_boot),
            static_cast<unsigned>(boot_written));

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

  // Scalars. Every key the pre-0.12.0 firmware writes is covered here.
  if (legacy.isKey("schema")) {
    ok = prefs_.putUShort("schema", legacy.getUShort("schema", kSchemaVersion)) && ok;
    ++copied;
  }
  if (legacy.isKey("play_mode")) {
    ok = prefs_.putUChar("play_mode", legacy.getUChar("play_mode", 0)) && ok;
    ++copied;
  }
  if (legacy.isKey("led_brightness")) {
    ok = prefs_.putUChar("led_brightness", legacy.getUChar("led_brightness", 100)) && ok;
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

  // Strings, including the PIN. An absent/empty value stays an absent key.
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
            "'vulpdex'; legacy namespace left untouched",
            copied);
  return true;
}

bool ConfigStore::loadExisting() {
  config_.schema = prefs_.getUShort("schema", kSchemaVersion);
  copyString(config_.user, sizeof(config_.user), prefs_.getString("user", ""));
  copyString(config_.device, sizeof(config_.device), prefs_.getString("device", ""));
  config_.play_mode = prefs_.getUChar("play_mode", 0);
  config_.led_brightness = prefs_.getUChar("led_brightness", 100);
  config_.stored_volume = prefs_.getFloat("stored_volume", 0.5f);
  config_.shuffle = prefs_.getBool("shuffle", false);
  config_.repeat = prefs_.getUChar("repeat", 0);
  config_.web_pin_enabled = prefs_.getBool("web_pin_enabled", false);
  copyString(pin_, sizeof(pin_), prefs_.getString("pin", "000000"));
  if (!validPinString(pin_)) {
    snprintf(pin_, sizeof(pin_), "000000");
  }

  if (config_.led_brightness > 100) {
    config_.led_brightness = 100;
  }
  if (config_.stored_volume < 0.0f || config_.stored_volume > 1.0f) {
    config_.stored_volume = 0.5f;
  }
  if (config_.repeat > 2) {
    config_.repeat = 0;
  }
  if (config_.play_mode > 2) {
    config_.play_mode = 0;
  }
  return true;
}

bool ConfigStore::writeDefaults() {
  // A schema rewrite must not silently reset a PIN the user changed.
  char kept_pin[sizeof(pin_)] = "000000";
  String stored_pin = prefs_.getString("pin", "000000");
  copyString(kept_pin, sizeof(kept_pin), stored_pin);
  if (!validPinString(kept_pin)) {
    snprintf(kept_pin, sizeof(kept_pin), "000000");
  }

  config_ = DeviceConfig();
  config_.schema = kSchemaVersion;

  prefs_.clear();
  bool ok = true;
  ok = prefs_.putUShort("schema", config_.schema) && ok;
  ok = putOptionalString(prefs_, "user", config_.user) && ok;
  ok = putOptionalString(prefs_, "device", config_.device) && ok;
  ok = prefs_.putUChar("play_mode", config_.play_mode) && ok;
  ok = prefs_.putUChar("led_brightness", config_.led_brightness) && ok;
  ok = prefs_.putFloat("stored_volume", config_.stored_volume) && ok;
  ok = prefs_.putBool("shuffle", config_.shuffle) && ok;
  ok = prefs_.putUChar("repeat", config_.repeat) && ok;
  ok = prefs_.putBool("web_pin_enabled", config_.web_pin_enabled) && ok;
  if (strcmp(kept_pin, "000000") != 0) {
    ok = prefs_.putString("pin", kept_pin) && ok;
  }
  snprintf(pin_, sizeof(pin_), "%s", kept_pin);

  if (!ok) {
    log_.error("NVS", "failed writing defaults");
  }
  return ok;
}

bool ConfigStore::setUser(const char* value) {
  StateGuard guard(__FILE__, __LINE__);
  copyString(config_.user, sizeof(config_.user), String(value));
  ++revision_;
  return ready_ && putOptionalString(prefs_, "user", config_.user);
}

bool ConfigStore::setDevice(const char* value) {
  StateGuard guard(__FILE__, __LINE__);
  copyString(config_.device, sizeof(config_.device), String(value));
  ++revision_;
  return ready_ && putOptionalString(prefs_, "device", config_.device);
}

bool ConfigStore::setPlayMode(uint8_t value) {
  StateGuard guard(__FILE__, __LINE__);
  if (value > 2) {
    return false;
  }
  config_.play_mode = value;
  ++revision_;
  return ready_ && prefs_.putUChar("play_mode", value);
}

bool ConfigStore::setLedBrightness(uint8_t value) {
  StateGuard guard(__FILE__, __LINE__);
  if (value > 100) {
    return false;
  }
  config_.led_brightness = value;
  ++revision_;
  return ready_ && prefs_.putUChar("led_brightness", value);
}

bool ConfigStore::setStoredVolume(float value) {
  StateGuard guard(__FILE__, __LINE__);
  if (value < 0.0f || value > 1.0f) {
    return false;
  }
  config_.stored_volume = value;
  ++revision_;
  return ready_ && prefs_.putFloat("stored_volume", value);
}

bool ConfigStore::setShuffle(bool value) {
  StateGuard guard(__FILE__, __LINE__);
  config_.shuffle = value;
  ++revision_;
  return ready_ && prefs_.putBool("shuffle", value);
}

bool ConfigStore::setRepeat(uint8_t value) {
  StateGuard guard(__FILE__, __LINE__);
  if (value > 2) {
    return false;
  }
  config_.repeat = value;
  ++revision_;
  return ready_ && prefs_.putUChar("repeat", value);
}

bool ConfigStore::setWebPinEnabled(bool value) {
  StateGuard guard(__FILE__, __LINE__);
  config_.web_pin_enabled = value;
  ++revision_;
  return ready_ && prefs_.putBool("web_pin_enabled", value);
}

bool ConfigStore::pinIsDefault() const {
  StateGuard guard(__FILE__, __LINE__);
  return strcmp(pin_, "000000") == 0;
}

bool ConfigStore::verifyPin(const String& candidate) const {
  StateGuard guard(__FILE__, __LINE__);
  if (candidate.length() != 6) {
    return false;
  }
  // Constant-time comparison: do not stop at the first differing digit.
  unsigned char diff = 0;
  for (size_t i = 0; i < 6; ++i) {
    diff |= static_cast<unsigned char>(candidate[i]) ^
            static_cast<unsigned char>(pin_[i]);
  }
  return diff == 0;
}

bool ConfigStore::setPin(const String& value) {
  StateGuard guard(__FILE__, __LINE__);
  if (!validPinString(value.c_str())) {
    return false;
  }
  copyString(pin_, sizeof(pin_), value);
  bool ok = true;
  if (ready_) {
    if (value == "000000") {
      // The factory PIN is represented by an absent key. Writing the default
      // explicitly is allowed for an authenticated reset, and the next login
      // is forced through the change flow again.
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

bool ConfigStore::setProbe(const char* value) {
  return ready_ && putOptionalString(prefs_, "probe", value ? value : "");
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
    log_.error("NVS", "cannot open namespace %s", kNetworkNamespace);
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

  network_ = cfg;
  log_.info("NVS", "net saved ssid='%s' password_set=%d static=%d ip='%s'",
            network_.ssid, network_.password[0] != '\0' ? 1 : 0,
            network_.static_ip ? 1 : 0, network_.ip);
  return true;
}

bool ConfigStore::clearNetwork() {
  Preferences net;
  if (!net.begin(kNetworkNamespace, false)) {
    log_.error("NVS", "cannot open namespace %s", kNetworkNamespace);
    return false;
  }
  bool ok = net.clear();
  net.end();

  if (!ok) {
    log_.error("NVS", "failed clearing network settings");
    return false;
  }

  network_ = NetworkConfig();
  log_.info("NVS", "net namespace cleared, vulpdex settings untouched");
  return true;
}

const char* const* ConfigStore::factoryResetNamespaces(size_t& count) {
  count = kAllNamespaceCount;
  return kAllNamespaces;
}

bool ConfigStore::factoryResetAll() {
  bool ok = true;
  for (size_t i = 0; i < kAllNamespaceCount; ++i) {
    Preferences prefs;
    // Opening with read/write creates an absent namespace; clearing it is a
    // no-op then, so every namespace ends empty either way.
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

  // Reset the in-RAM copy too, so a caller that does not reboot immediately
  // cannot keep publishing the old values.
  config_ = DeviceConfig();
  network_ = NetworkConfig();
  mqtt_ = MqttConfig();
  snprintf(pin_, sizeof(pin_), "000000");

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

bool ConfigStore::saveMqtt(const MqttConfig& cfg) {
  Preferences prefs;
  if (!prefs.begin(kMqttNamespace, false)) {
    log_.error("NVS", "cannot open namespace %s", kMqttNamespace);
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

  mqtt_ = cfg;
  if (mqtt_.port == 0) {
    mqtt_.port = 1883;
  }
  log_.info("NVS",
            "mqtt saved enabled=%d host='%s' port=%u user_set=%d "
            "password_set=%d client_id='%s' discovery=%d",
            mqtt_.enabled ? 1 : 0, mqtt_.host,
            static_cast<unsigned>(mqtt_.port),
            mqtt_.user[0] != '\0' ? 1 : 0,
            mqtt_.password[0] != '\0' ? 1 : 0, mqtt_.client_id,
            mqtt_.discovery ? 1 : 0);
  return true;
}

void ConfigStore::logSummary() const {
  log_.info("NVS",
            "schema=%u user='%s' device='%s' play=%u bright=%u volume=%.2f "
            "shuffle=%d repeat=%u web_pin=%d boot=%lu defaults_written=%d "
            "pin_set=%d",
            static_cast<unsigned>(config_.schema), config_.user, config_.device,
            static_cast<unsigned>(config_.play_mode),
            static_cast<unsigned>(config_.led_brightness),
            static_cast<double>(config_.stored_volume), config_.shuffle ? 1 : 0,
            static_cast<unsigned>(config_.repeat),
            config_.web_pin_enabled ? 1 : 0,
            static_cast<unsigned long>(boot_count_), defaults_written_ ? 1 : 0,
            pinIsDefault() ? 0 : 1);
}

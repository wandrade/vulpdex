#pragma once

#include <Arduino.h>
#include <Preferences.h>

class LogService;

// Network settings live in their own NVS namespace ("net") so a factory reset
// can clear only the network and leave the Vulpdex settings (and later the
// slots, users and devices tables) untouched. Empty strings are never stored:
// NVS rejects them, so an empty field is represented by an absent key.
struct NetworkConfig {
  char ssid[33] = "";
  char password[64] = "";
  bool static_ip = false;
  char ip[16] = "";
  char mask[16] = "";
  char gw[16] = "";
  char dns1[16] = "";
  char dns2[16] = "";
};

// Optional MQTT bridge settings, own NVS namespace ("mqtt") so the network
// factory reset and the settings rewrite cannot touch them. Off by default.
struct MqttConfig {
  bool enabled = false;
  char host[64] = "";
  uint16_t port = 1883;
  char user[64] = "";
  char password[64] = "";
  char client_id[64] = "";  // empty means the identity's client id
  bool discovery = false;   // Home Assistant discovery, default no
};

// The Phase 0 slice of the plan 1.3 data model: schema, meta and settings.
// Tables (slots, users, devices, spotify, mqtt) arrive in later phases.
struct DeviceConfig {
  uint16_t schema = 1;
  char user[3] = "";
  char device[3] = "";
  uint8_t play_mode = 0;        // 0 normal, 1 random, 2 enhanced
  uint8_t led_brightness = 100; // 0..100
  float stored_volume = 0.5f;   // 0..1
  bool shuffle = false;
  uint8_t repeat = 0;           // 0 off, 1 all, 2 one
  bool web_pin_enabled = false; // opt-in web PIN gate, off by default
};

class ConfigStore {
 public:
  static const uint16_t kSchemaVersion = 1;

  explicit ConfigStore(LogService& log) : log_(log) {}

  bool begin();
  // Value snapshot: the reader task reads play_mode while the loop task may
  // change settings.
  DeviceConfig config() const;
  uint32_t bootCount() const { return boot_count_; }
  bool defaultsWritten() const { return defaults_written_; }

  bool setUser(const char* value);
  bool setDevice(const char* value);
  bool setPlayMode(uint8_t value);
  bool setLedBrightness(uint8_t value);
  bool setStoredVolume(float value);
  bool setShuffle(bool value);
  bool setRepeat(uint8_t value);
  bool setWebPinEnabled(bool value);
  bool webPinEnabled() const;

  // Web PIN: six digits in NVS. The factory default is "000000" and forces a
  // change on first login when the gate is enabled. The value is never logged.
  // The gate is opt-in (`web_pin_enabled`, default false); when it is off the
  // PIN is stored but inert and every route is open.
  bool pinIsDefault() const;
  bool verifyPin(const String& candidate) const;
  bool setPin(const String& value);

  // Test hook for the Phase 0 power-cycle check.
  bool setProbe(const char* value);
  String probe();

  // Network settings (separate "net" namespace).
  const NetworkConfig& network() const { return network_; }
  bool saveNetwork(const NetworkConfig& cfg);
  // Clears only the "net" namespace. Other namespaces are untouched.
  bool clearNetwork();
  // Phase 10 feature 93: full factory reset. Clears every namespace the
  // firmware owns (settings/PIN, network, slots, users, devices, selections,
  // counters, Spotify, MQTT and the last-played record). The caller must
  // reboot afterwards: this process still holds the old values in RAM, and
  // the next boot writes compiled defaults with the factory PIN 000000.
  bool factoryResetAll();
  static const char* const* factoryResetNamespaces(size_t& count);

  // MQTT settings (separate "mqtt" namespace). Never logs the password.
  const MqttConfig& mqtt() const { return mqtt_; }
  bool saveMqtt(const MqttConfig& cfg);

  // Monotonic counter bumped by every settings setter. The MQTT bridge uses it
  // as a change hook for the state topic; it is not persisted.
  uint32_t revision() const { return revision_; }

  void logSummary() const;

 private:
  bool loadExisting();
  bool writeDefaults();
  // One-time 0.12.0 migration: copy the settings and PIN from the legacy
  // "jukeslot" namespace into "vulpdex" when the new namespace has no schema
  // key. The legacy namespace is read only and stays untouched as a fallback.
  bool migrateLegacyNamespace();
  bool loadNetwork();
  bool loadMqtt();

  LogService& log_;
  Preferences prefs_;
  DeviceConfig config_;
  NetworkConfig network_;
  MqttConfig mqtt_;
  char pin_[7] = "000000";
  uint32_t boot_count_ = 0;
  uint32_t revision_ = 0;
  bool defaults_written_ = false;
  bool ready_ = false;
};

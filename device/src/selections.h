#pragma once

#include <Arduino.h>
#include <Preferences.h>

class LogService;

// Selected user (01..12) and device (01..24), stored in their own NVS
// namespace ("sel") so they survive a network-only factory reset. Values are
// always persisted in two-digit canonical form. An incoming single digit is
// accepted and repaired; an invalid value keeps the last good one.
class SelectionStore {
 public:
  void begin(LogService& log);

  const String& user() const { return user_; }
  const String& device() const { return device_; }

  // Returns false when the input is outside the valid range. The stored value
  // is left unchanged in that case.
  bool setUser(const String& value, bool* repaired = nullptr);
  bool setDevice(const String& value, bool* repaired = nullptr);
  void clearUser();
  void clearDevice();

  static bool parseNumber(const String& value, int max, int& out,
                          bool& needs_canonical);
  static String canonical(int number);

  // Monotonic change counter bumped by every selection write. The MQTT bridge
  // uses it as the state change hook (no REST polling).
  uint32_t revision() const { return revision_; }

 private:
  bool save(const char* key, const String& value);
  LogService* log_ = nullptr;
  Preferences prefs_;
  bool nvs_open_ = false;
  String user_;
  String device_;
  uint32_t revision_ = 0;
};

#pragma once

#include <Arduino.h>
#include <Preferences.h>

class LogService;





// selected user and device numbers
class SelectionStore {
 public:
  void begin(LogService& log);

  String user() const;
  String device() const;

  
  
  // set a selection, repairing short numbers to two digits. writer names the
  // caller (menu, tag, settings, self-heal, ...) so every write is traceable.
  bool setUser(const String& value, bool* repaired = nullptr,
               const char* writer = "app");
  bool setDevice(const String& value, bool* repaired = nullptr,
                 const char* writer = "app");
  void clearUser(const char* writer = "app");
  void clearDevice(const char* writer = "app");

  static bool parseNumber(const String& value, int max, int& out,
                          bool& needs_canonical);
  static String canonical(int number);

  
  
  // revision counter for mqtt publishes
  uint32_t revision() const { return revision_; }

 private:
  // storage and lock-protected state
  bool save(const char* key, const String& value);
  LogService* log_ = nullptr;
  Preferences prefs_;
  bool nvs_open_ = false;
  String user_;
  String device_;
  uint32_t revision_ = 0;
};

#pragma once

#include <Arduino.h>
#include <Preferences.h>

class LogService;





// selection store
class SelectionStore {
 public:
  void begin(LogService& log);

  String user() const;
  String device() const;

  
  
  // sets a selection
  bool setUser(const String& value, bool* repaired = nullptr,
               const char* writer = "app");
  bool setDevice(const String& value, bool* repaired = nullptr,
                 const char* writer = "app");
  void clearUser(const char* writer = "app");
  void clearDevice(const char* writer = "app");

  static bool parseNumber(const String& value, int max, int& out,
                          bool& needs_canonical);
  static String canonical(int number);

  
  
  // revision counter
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

#pragma once

#include <Arduino.h>
#include <Preferences.h>

class LogService;





class SelectionStore {
 public:
  void begin(LogService& log);

  String user() const;
  String device() const;

  
  
  bool setUser(const String& value, bool* repaired = nullptr);
  bool setDevice(const String& value, bool* repaired = nullptr);
  void clearUser();
  void clearDevice();

  static bool parseNumber(const String& value, int max, int& out,
                          bool& needs_canonical);
  static String canonical(int number);

  
  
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

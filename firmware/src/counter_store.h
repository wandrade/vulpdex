#pragma once

#include <Arduino.h>
#include <Preferences.h>

class LogService;





// persistent counter table
class CounterStore {
 public:
  static constexpr int kMax = 12;

  void begin(LogService& log);
  void loop();
  void inc(const char* key);
  uint32_t get(const char* key) const;
  String json() const;

 private:
  // a named counter
  struct Entry {
    char key[12] = "";
    uint32_t value = 0;
    uint32_t persisted = 0;
    bool used = false;
  };

  Entry* find(const char* key);
  const Entry* find(const char* key) const;

  LogService* log_ = nullptr;
  Preferences prefs_;
  bool nvs_open_ = false;
  bool dirty_ = false;
  uint32_t last_flush_ms_ = 0;
  Entry entries_[kMax];
  int count_ = 0;
};

extern CounterStore Counters;

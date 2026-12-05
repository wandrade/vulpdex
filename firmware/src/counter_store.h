#pragma once

#include <Arduino.h>
#include <Preferences.h>

class LogService;





// small persistent counter table
class CounterStore {
 public:
  static constexpr int kMax = 12;

  void begin(LogService& log);
  void loop();
  void inc(const char* key);
  uint32_t get(const char* key) const;
  String json() const;

 private:
  // one named counter with its last persisted value
  struct Entry {
    char key[12] = "";
    uint32_t value = 0;
    uint32_t persisted = 0;
    bool used = false;
  };

  // lookup helpers
  Entry* find(const char* key);
  const Entry* find(const char* key) const;

  // storage and flush state
  LogService* log_ = nullptr;
  Preferences prefs_;
  bool nvs_open_ = false;
  bool dirty_ = false;
  uint32_t last_flush_ms_ = 0;
  Entry entries_[kMax];
  int count_ = 0;
};

// shared counter instance
extern CounterStore Counters;

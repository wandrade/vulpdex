#pragma once

#include <Arduino.h>
#include <stdarg.h>

enum class NotifyLevel : uint8_t { Info = 0, Warn = 1, Error = 2 };











class NotificationService {
 public:
  static constexpr size_t kMax = 32;

  struct Definition {
    const char* code;
    const char* title;
    NotifyLevel level;
    bool persistent;
    uint8_t phase;
    bool wired;
    const char* fmt;
    const char* demo;
  };

  
  void emit(const char* code, ...) __attribute__((format(printf, 2, 3)));
  
  
  bool emitDemo(const char* code);
  static const Definition* find(const char* code);
  static size_t catalogueCount();
  static String catalogueJson();

  uint32_t count() const { return total_; }
  String json() const;
  
  String lastJson() const;

  struct Entry {
    uint32_t seq = 0;
    uint32_t ms = 0;
    NotifyLevel level = NotifyLevel::Info;
    String code;
    bool persistent = false;
    String title;
    String message;
  };

 private:
  void add(NotifyLevel level, const char* title, const char* code,
           bool persistent, const char* fmt, va_list ap);
  void addFormatted(NotifyLevel level, const char* title, const char* code,
                    bool persistent, const char* message);

  Entry entries_[kMax];
  size_t next_ = 0;
  size_t size_ = 0;
  uint32_t total_ = 0;
};

#pragma once

#include <Arduino.h>
#include <stdarg.h>

// severity of a notification
enum class NotifyLevel : uint8_t { Info = 0, Warn = 1, Error = 2 };











// catalogue-backed ring of notification messages
class NotificationService {
 public:
  // ring capacity
  static constexpr size_t kMax = 32;

  // one catalogue entry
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

  
  // emit a notification by code
  void emit(const char* code, ...) __attribute__((format(printf, 2, 3)));
  
  
  // emit the sample text for a code
  bool emitDemo(const char* code);
  // catalogue lookup and export
  static const Definition* find(const char* code);
  static size_t catalogueCount();
  static String catalogueJson();

  // ring contents as json
  uint32_t count() const { return total_; }
  String json() const;
  
  String lastJson() const;

  // one stored notification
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
  // append to the ring
  void add(NotifyLevel level, const char* title, const char* code,
           bool persistent, const char* fmt, va_list ap);
  void addFormatted(NotifyLevel level, const char* title, const char* code,
                    bool persistent, const char* message);

  // ring buffer state
  Entry entries_[kMax];
  size_t next_ = 0;
  size_t size_ = 0;
  uint32_t total_ = 0;
};

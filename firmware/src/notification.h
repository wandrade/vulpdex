#pragma once

#include <Arduino.h>
#include <stdarg.h>

// severity of a notification
enum class NotifyLevel : uint8_t { Info = 0, Warn = 1, Error = 2 };











// catalogue-backed notification dispatcher. The removed notification UI
// needs no stored ring; only a count is kept for the status API.
class NotificationService {
 public:
  // one catalogue entry (flash-resident)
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
  // catalogue lookup and export
  static const Definition* find(const char* code);
  static size_t catalogueCount();
  static String catalogueJson();

  // total events emitted; no entries are retained in RAM
  uint32_t count() const { return total_; }
  String json() const;
  String lastJson() const;

 private:
  void add(NotifyLevel level, const char* title, const char* code,
           bool persistent, const char* fmt, va_list ap);
  void addFormatted(NotifyLevel level, const char* title, const char* code,
                    bool persistent, const char* message);

  uint32_t total_ = 0;
};

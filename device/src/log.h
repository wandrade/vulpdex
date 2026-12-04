#pragma once

#include <Arduino.h>
#include <stdarg.h>

enum class LogLevel : uint8_t {
  Debug = 0,
  Info = 1,
  Warn = 2,
  Error = 3,
};

// Serial mirror plus the 8 KB boot/ring buffer described in the plan.
// The ring holds whole lines, oldest lines are dropped first.
class LogService {
 public:
  static const size_t kRingSize = 8192;

  void begin(unsigned long baud);

  void vlogf(LogLevel level, const char* tag, const char* fmt, va_list ap);
  void logf(LogLevel level, const char* tag, const char* fmt, ...)
      __attribute__((format(printf, 4, 5)));
  void debug(const char* tag, const char* fmt, ...) __attribute__((format(printf, 3, 4)));
  void info(const char* tag, const char* fmt, ...) __attribute__((format(printf, 3, 4)));
  void warn(const char* tag, const char* fmt, ...) __attribute__((format(printf, 3, 4)));
  void error(const char* tag, const char* fmt, ...) __attribute__((format(printf, 3, 4)));

  // JSON document: {"lines":[{"seq":n,"line":"#n I TAG: ..."}],"next":n}
  String json(uint32_t since = 0) const;

  uint32_t lastSeq() const { return nextSeq_ - 1; }
  size_t buffered() const { return len_; }

 private:
  void appendLine(const char* line, size_t len);
  static char levelChar(LogLevel level);

  char ring_[kRingSize] = {0};
  size_t start_ = 0;
  size_t len_ = 0;
  uint32_t nextSeq_ = 1;
  bool begun_ = false;
};

extern LogService Log;

#pragma once

#include <Arduino.h>
#include <stdarg.h>

// log levels written to serial and the ring
enum class LogLevel : uint8_t {
  Debug = 0,
  Info = 1,
  Warn = 2,
  Error = 3,
};



// serial and ring-buffer logger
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

  
  // build the log json, optionally after a sequence number
  String json(uint32_t since = 0) const;

  // sequence helpers for the api
  uint32_t lastSeq() const { return nextSeq_ - 1; }
  size_t buffered() const { return len_; }

 private:
  // ring storage and counters
  void appendLine(const char* line, size_t len);
  static char levelChar(LogLevel level);

  char ring_[kRingSize] = {0};
  size_t start_ = 0;
  size_t len_ = 0;
  uint32_t nextSeq_ = 1;
  bool begun_ = false;
};

// shared logger instance
extern LogService Log;

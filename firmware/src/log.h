#pragma once

#include <Arduino.h>
#include <Preferences.h>
#include <stdarg.h>

enum class LogLevel : uint8_t {
  Debug = 0,
  Info = 1,
  Warn = 2,
  Error = 3,
};

// logger with retention caches
class LogService {
 public:
  // live buffer size
  static const size_t kLiveSize = 1024;
  // low-memory live size
  static const size_t kLiveLowSize = 1024;
  // retention cache size
  static const size_t kCacheCount = 2;
  static const size_t kCacheLine = 64;

  void begin(unsigned long baud);

  void vlogf(LogLevel level, const char* tag, const char* fmt, va_list ap);
  void logf(LogLevel level, const char* tag, const char* fmt, ...)
      __attribute__((format(printf, 4, 5)));
  void debug(const char* tag, const char* fmt, ...)
      __attribute__((format(printf, 3, 4)));
  void info(const char* tag, const char* fmt, ...) __attribute__((format(printf, 3, 4)));
  void warn(const char* tag, const char* fmt, ...) __attribute__((format(printf, 3, 4)));
  void error(const char* tag, const char* fmt, ...) __attribute__((format(printf, 3, 4)));

  // builds the log json
  String json(uint32_t since = 0) const;

  uint32_t nextSeq() const { return nextSeq_; }
  uint32_t lastSeq() const { return nextSeq_ - 1; }
  size_t buffered() const { return len_; }
  // static arena size
  static constexpr size_t staticBytes() {
    return kLiveSize + 2 * kCacheCount * kCacheLine;
  }

  // forces low-memory mode
  void setLowMemoryOverride(bool on);
  bool lowMemoryMode() const;

  // memory status hooks
  void releaseMemory();
  void restoreMemory();
  bool buffersReady() const { return arena_ != nullptr; }

  // stream selection mask
  void setMask(uint8_t mask);
  uint8_t mask() const { return mask_; }
  static uint8_t typeBit(LogLevel level) {
    return static_cast<uint8_t>(1U << static_cast<uint8_t>(level));
  }
  static const char* levelName(LogLevel level);

 private:
  struct CachedLine {
    uint32_t seq = 0;
    char text[kCacheLine] = {0};
  };

  // appends a formatted line
  void appendLive(const char* line, size_t len);
  static void appendCache(CachedLine* cache, uint8_t& count,
                          uint8_t& next, uint32_t seq, const char* line,
                          size_t len);
  static void appendJsonEscaped(String& out, const char* s, size_t len);
  static char levelChar(LogLevel level);
  // allocates the static arena
  bool ensureBuffers();

  // live buffer
  char* live_ = nullptr;
  size_t start_ = 0;
  size_t len_ = 0;
  // live window limit
  size_t limit_ = kLiveSize;

  // warn and error caches
  CachedLine* warn_cache_ = nullptr;
  CachedLine* error_cache_ = nullptr;
  uint8_t warn_count_ = 0;
  uint8_t warn_next_ = 0;
  uint8_t error_count_ = 0;
  uint8_t error_next_ = 0;

  uint32_t nextSeq_ = 1;
  bool begun_ = false;
  Preferences prefs_;
  bool prefs_ok_ = false;
  uint8_t mask_ = static_cast<uint8_t>(1U << static_cast<uint8_t>(LogLevel::Error));

  bool forced_low_ = false;
  mutable bool low_state_ = false;
  mutable bool low_sampled_ = false;
  mutable uint32_t low_sample_ms_ = 0;
  mutable uint32_t low_free_ = 0;
  mutable uint32_t low_largest_ = 0;
  // repeated-line history
  static constexpr uint8_t kRateSlots = 2;
  struct RateEntry {
    uint32_t ms = 0;
    uint8_t level = 0;
    char tag[16] = {0};
    char msg[160] = {0};
  };
  static constexpr size_t kArenaBytes =
      kLiveSize + 2 * kCacheCount * sizeof(CachedLine) +
      kRateSlots * sizeof(RateEntry);
  // static arena storage
  alignas(8) uint8_t arena_storage_[kArenaBytes] = {};
  RateEntry* rate_ = nullptr;
  void* arena_ = nullptr;
  uint8_t rate_next_ = 0;
  uint32_t repeated_dropped_ = 0;
};

extern LogService Log;

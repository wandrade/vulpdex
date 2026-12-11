#pragma once

#include <Arduino.h>
#include <Preferences.h>
#include <stdarg.h>

// log levels written to serial and the live buffer
enum class LogLevel : uint8_t {
  Debug = 0,
  Info = 1,
  Warn = 2,
  Error = 3,
};

// serial logger with two tiny retention caches (last 10 WARN and last 10
// ERROR) plus a short live buffer for polling web clients. General INFO and
// DEBUG lines are never cached on the device; a page that is not polling
// simply never sees them.
class LogService {
 public:
  // recent lines kept for a polling client; the collector polls every 100 ms
  static const size_t kLiveSize = 1024;
  // the live buffer keeps its window: the arena is static
  static const size_t kLiveLowSize = 1024;
  // the warn/error caches survive pressure and are never dropped
  static const size_t kCacheCount = 4;
  static const size_t kCacheLine = 96;

  void begin(unsigned long baud);

  void vlogf(LogLevel level, const char* tag, const char* fmt, va_list ap);
  void logf(LogLevel level, const char* tag, const char* fmt, ...)
      __attribute__((format(printf, 4, 5)));
  void debug(const char* tag, const char* fmt, ...)
      __attribute__((format(printf, 3, 4)));
  void info(const char* tag, const char* fmt, ...) __attribute__((format(printf, 3, 4)));
  void warn(const char* tag, const char* fmt, ...) __attribute__((format(printf, 3, 4)));
  void error(const char* tag, const char* fmt, ...) __attribute__((format(printf, 3, 4)));

  // build the log json. since == 0 seeds the 10+10 cache and returns the
  // current cursor; since > 0 returns live lines after that cursor.
  String json(uint32_t since = 0) const;

  // sequence helpers for the api
  uint32_t nextSeq() const { return nextSeq_; }
  uint32_t lastSeq() const { return nextSeq_ - 1; }
  size_t buffered() const { return len_; }
  // total static bytes used by the live buffer and the two retention caches
  static constexpr size_t staticBytes() {
    return kLiveSize + 2 * kCacheCount * kCacheLine;
  }

  // debug hook: force low-memory throttling without exhausting the heap
  void setLowMemoryOverride(bool on);
  bool lowMemoryMode() const;

  // the live buffer and retention caches are heap-backed. Under real heap
  // pressure they are the first thing released, and restored on recovery.
  void releaseMemory();
  void restoreMemory();
  bool buffersReady() const { return arena_ != nullptr; }

  // stream selection: independent on/off bits per message type. Default is
  // Error on, Warning/Info/Debug off.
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

  // append one formatted line (without its trailing newline) to the live
  // buffer and, for WARN/ERROR, to the retention cache
  void appendLive(const char* line, size_t len);
  static void appendCache(CachedLine* cache, uint8_t& count,
                          uint8_t& next, uint32_t seq, const char* line,
                          size_t len);
  static void appendJsonEscaped(String& out, const char* s, size_t len);
  static char levelChar(LogLevel level);
  // one heap arena holds the live buffer, both caches and the rate history
  bool ensureBuffers();

  // live buffer (circular)
  char* live_ = nullptr;
  size_t start_ = 0;
  size_t len_ = 0;
  // effective live window; shrinks to kLiveLowSize under pressure
  size_t limit_ = kLiveSize;

  // retained warn/error lines (circular, oldest overwritten)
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

  // low-memory throttling state
  bool forced_low_ = false;
  mutable bool low_state_ = false;
  mutable bool low_sampled_ = false;
  mutable uint32_t low_sample_ms_ = 0;
  mutable uint32_t low_free_ = 0;
  mutable uint32_t low_largest_ = 0;
  // repeated-line suppression: a small history catches identical lines even
  // when other lines appear between them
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
  // the log must survive heap pressure: a static arena means lines keep
  // flowing for the whole day instead of being freed and reallocated
  alignas(8) uint8_t arena_storage_[kArenaBytes] = {};
  RateEntry* rate_ = nullptr;
  void* arena_ = nullptr;
  uint8_t rate_next_ = 0;
  uint32_t repeated_dropped_ = 0;
};

// shared logger instance
extern LogService Log;

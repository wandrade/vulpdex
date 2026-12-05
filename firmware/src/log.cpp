#include "log.h"

#include <esp_heap_caps.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "state_lock.h"

// global logger
LogService Log;

namespace {

// same floors and hysteresis as the heap monitor in memory_guard.cpp. The
// TLS path is protected by releasing the api keep-alive before the accounts
// handshake (the measured failure was largest=19,444 with that session live).
constexpr uint32_t kLowFreeBytes = 32768;
constexpr uint32_t kLowLargestBytes = 16384;
constexpr uint32_t kRecoverFreeBytes = 40960;
constexpr uint32_t kRecoverLargestBytes = 20480;
constexpr uint32_t kRateLimitMs = 5000;
constexpr uint32_t kSampleMs = 250;

}  // namespace

void LogService::begin(unsigned long baud) {
  Serial.begin(baud);

  // never block the loop on a missing host
  Serial.setTxTimeoutMs(0);
  begun_ = true;
}

// one-letter level used in every log line
char LogService::levelChar(LogLevel level) {
  switch (level) {
    case LogLevel::Debug:
      return 'D';
    case LogLevel::Info:
      return 'I';
    case LogLevel::Warn:
      return 'W';
    case LogLevel::Error:
      return 'E';
  }
  return 'I';
}

// report whether throttling is active, with hysteresis on the real heap and
// a debug override for deterministic policy tests
bool LogService::lowMemoryMode() const {
  if (forced_low_) {
    low_state_ = true;
    return true;
  }
  const uint32_t now = millis();
  if (!low_sampled_ || now - low_sample_ms_ >= kSampleMs) {
    low_free_ = static_cast<uint32_t>(ESP.getFreeHeap());
    low_largest_ = static_cast<uint32_t>(
        heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    low_sample_ms_ = now;
    low_sampled_ = true;
  }
  if (!low_state_ &&
      (low_free_ < kLowFreeBytes || low_largest_ < kLowLargestBytes)) {
    low_state_ = true;
  } else if (low_state_ && low_free_ >= kRecoverFreeBytes &&
             low_largest_ >= kRecoverLargestBytes) {
    low_state_ = false;
  }
  return low_state_;
}

void LogService::setLowMemoryOverride(bool on) {
  forced_low_ = on;
  if (on) {
    low_state_ = true;
    // next line announces the ON edge
    last_log_low_ = false;
  } else {
    // a forced-low episode is not a real low event: classify against the real
    // enter floor so the OFF edge is emitted when the heap is healthy
    const uint32_t free_now = static_cast<uint32_t>(ESP.getFreeHeap());
    const uint32_t largest_now = static_cast<uint32_t>(
        heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    low_free_ = free_now;
    low_largest_ = largest_now;
    low_sample_ms_ = millis();
    low_sampled_ = true;
    low_state_ =
        free_now < kLowFreeBytes || largest_now < kLowLargestBytes;
    // next line announces the OFF edge when low_state_ flipped to false
    last_log_low_ = true;
  }
}

// format one line and send it to the live buffer and serial
void LogService::vlogf(LogLevel level, const char* tag, const char* fmt,
                       va_list ap) {
  StateGuard guard(__FILE__, __LINE__);
  char msg[160];
  vsnprintf(msg, sizeof(msg), fmt, ap);

  // build and emit one complete line; WARN/ERROR also reach the retention
  // caches, INFO/DEBUG only the live buffer
  auto emit = [&](LogLevel line_level, const char* line_tag,
                  const char* line_msg) {
    const uint32_t seq = nextSeq_++;
    char line[224];
    int n = snprintf(line, sizeof(line), "#%lu %c %s: ",
                     static_cast<unsigned long>(seq), levelChar(line_level),
                     line_tag);
    if (n < 0) {
      return;
    }
    size_t used = static_cast<size_t>(n);
    if (used >= sizeof(line) - 2) {
      used = sizeof(line) - 2;
    }
    size_t room = sizeof(line) - used - 2;
    size_t m = strlen(line_msg);
    if (m > room) {
      m = room;
    }
    memcpy(line + used, line_msg, m);
    used += m;
    line[used++] = '\n';
    line[used] = '\0';

    appendLine(seq, line_level, line, used);
    if (begun_) {
      // mirror to usb only when the host is reading
      size_t serial_room = static_cast<size_t>(Serial.availableForWrite());
      if (serial_room >= used) {
        Serial.write(reinterpret_cast<const uint8_t*>(line), used);
      }
    }
  };

  // announce the low-memory log mode at most once per episode and at most
  // once per minute; pair the OFF edge with the announced ON edge
  const bool low_now = lowMemoryMode();
  if (low_now != last_log_low_) {
    last_log_low_ = low_now;
    char note[160];
    snprintf(note, sizeof(note),
             "low-memory log mode %s free=%lu largest=%lu; DEBUG/INFO "
             "suppressed, WARN/ERROR limited to one per %u s",
             low_now ? "ON" : "OFF",
             static_cast<unsigned long>(low_free_),
             static_cast<unsigned long>(low_largest_),
             static_cast<unsigned>(kRateLimitMs / 1000));
    if (low_now) {
      const uint32_t now = millis();
      low_on_announced_ =
          last_low_on_ms_ == 0 || now - last_low_on_ms_ >= 60000;
      if (low_on_announced_) {
        last_low_on_ms_ = now;
        emit(LogLevel::Warn, "MEM", note);
      }
    } else if (low_on_announced_) {
      low_on_announced_ = false;
      emit(LogLevel::Info, "MEM", note);
    }
  }

  // suppress at the source under pressure
  if (low_now && (level == LogLevel::Debug || level == LogLevel::Info)) {
    return;
  }
  // remove repeated identical lines at every level; a distinct line is always
  // kept, and the first line of any repeat is always shown
  const uint32_t now = millis();
  for (uint8_t i = 0; i < kRateSlots; ++i) {
    const RateEntry& entry = rate_[i];
    if (entry.ms != 0 && entry.level == static_cast<uint8_t>(level) &&
        strncmp(tag, entry.tag, sizeof(entry.tag)) == 0 &&
        strncmp(msg, entry.msg, sizeof(entry.msg)) == 0 &&
        now - entry.ms < kRateLimitMs) {
      ++repeated_dropped_;
      return;
    }
  }
  RateEntry& slot = rate_[rate_next_];
  slot.ms = now;
  slot.level = static_cast<uint8_t>(level);
  snprintf(slot.tag, sizeof(slot.tag), "%s", tag);
  snprintf(slot.msg, sizeof(slot.msg), "%s", msg);
  rate_next_ = static_cast<uint8_t>((rate_next_ + 1) % kRateSlots);

  emit(level, tag, msg);
}

// level-specific wrappers
void LogService::logf(LogLevel level, const char* tag, const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vlogf(level, tag, fmt, ap);
  va_end(ap);
}

#ifdef VULPDEX_DEBUG_LOGS
void LogService::debug(const char* tag, const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vlogf(LogLevel::Debug, tag, fmt, ap);
  va_end(ap);
}
#endif

void LogService::info(const char* tag, const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vlogf(LogLevel::Info, tag, fmt, ap);
  va_end(ap);
}

void LogService::warn(const char* tag, const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vlogf(LogLevel::Warn, tag, fmt, ap);
  va_end(ap);
}

void LogService::error(const char* tag, const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vlogf(LogLevel::Error, tag, fmt, ap);
  va_end(ap);
}

// append to the live buffer, dropping whole lines when it is full
void LogService::appendLive(const char* line, size_t len) {
  for (size_t i = 0; i < len; ++i) {
    if (len_ == limit_) {
      start_ = (start_ + 1) % kLiveSize;
      --len_;
    }
    live_[(start_ + len_) % kLiveSize] = line[i];
    ++len_;
  }
  // advance to the next line boundary so a partial line is never parsed
  if (len_ == limit_) {
    while (len_ > 0 && live_[start_] != '\n') {
      start_ = (start_ + 1) % kLiveSize;
      --len_;
    }
    if (len_ > 0 && live_[start_] == '\n') {
      start_ = (start_ + 1) % kLiveSize;
      --len_;
    }
  }
}

// store one WARN or ERROR line, absent its newline
void LogService::appendCache(CachedLine (&cache)[kCacheCount], uint8_t& count,
                             uint8_t& next, uint32_t seq, const char* line,
                             size_t len) {
  if (len > 0 && line[len - 1] == '\n') {
    --len;
  }
  if (len >= kCacheLine) {
    len = kCacheLine - 1;
  }
  CachedLine& entry = cache[next];
  entry.seq = seq;
  memcpy(entry.text, line, len);
  entry.text[len] = '\0';
  if (count < kCacheCount) {
    ++count;
  }
  next = static_cast<uint8_t>((next + 1) % kCacheCount);
}

void LogService::appendLine(uint32_t seq, LogLevel level, const char* line,
                            size_t len) {
  // shrink the live window first under pressure; the 10+10 cache is untouched
  limit_ = lowMemoryMode() ? kLiveLowSize : kLiveSize;
  // trim the existing window down to the new limit at a line boundary
  if (len_ > limit_) {
    while (len_ > limit_) {
      start_ = (start_ + 1) % kLiveSize;
      --len_;
    }
    while (len_ > 0 && live_[start_] != '\n') {
      start_ = (start_ + 1) % kLiveSize;
      --len_;
    }
    if (len_ > 0 && live_[start_] == '\n') {
      start_ = (start_ + 1) % kLiveSize;
      --len_;
    }
  }
  appendLive(line, len);
  if (level == LogLevel::Warn) {
    appendCache(warn_cache_, warn_count_, warn_next_, seq, line, len);
  } else if (level == LogLevel::Error) {
    appendCache(error_cache_, error_count_, error_next_, seq, line, len);
  }
}

// escape a line for json output
void LogService::appendJsonEscaped(String& out, const char* s, size_t len) {
  for (size_t i = 0; i < len; ++i) {
    unsigned char c = static_cast<unsigned char>(s[i]);
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (c < 0x20) {
          char esc[7];
          snprintf(esc, sizeof(esc), "\\u%04x", c);
          out += esc;
        } else {
          out += static_cast<char>(c);
        }
        break;
    }
  }
}

// build the log json with a sequence filter
String LogService::json(uint32_t since) const {
  StateGuard guard(__FILE__, __LINE__);
  String out;

  // since == 0 seeds the last 10 warnings and 10 errors plus the cursor
  if (since == 0) {
    out.reserve(2 * kCacheCount * kCacheLine + 160);
    out += "{\"lines\":[";
    const CachedLine* entries[2 * kCacheCount];
    size_t count = 0;
    for (uint8_t i = 0; i < warn_count_; ++i) {
      entries[count++] = &warn_cache_[i];
    }
    for (uint8_t i = 0; i < error_count_; ++i) {
      entries[count++] = &error_cache_[i];
    }
    // order the seeded lines by sequence so the page shows them in time order
    for (size_t i = 1; i < count; ++i) {
      const CachedLine* key = entries[i];
      size_t j = i;
      while (j > 0 && entries[j - 1]->seq > key->seq) {
        entries[j] = entries[j - 1];
        --j;
      }
      entries[j] = key;
    }
    bool first = true;
    for (size_t i = 0; i < count; ++i) {
      if (!first) {
        out += ',';
      }
      first = false;
      out += "{\"seq\":";
      out += static_cast<unsigned long>(entries[i]->seq);
      out += ",\"line\":\"";
      appendJsonEscaped(out, entries[i]->text, strlen(entries[i]->text));
      out += "\"}";
    }
    out += "],\"next\":";
    out += static_cast<unsigned long>(lastSeq());
    out += ",\"buffered\":";
    out += static_cast<unsigned long>(len_);
    out += ",\"seeded\":true,\"warnings\":";
    out += static_cast<unsigned>(warn_count_);
    out += ",\"errors\":";
    out += static_cast<unsigned>(error_count_);
    out += ",\"truncated\":false}";
    return out;
  }

  // live window: find the oldest sequence so a gap can be reported
  uint32_t oldest = 0;
  bool have_oldest = false;
  {
    char line[kCacheLine];
    size_t lineLen = 0;
    for (size_t i = 0; i < len_; ++i) {
      const char c = live_[(start_ + i) % kLiveSize];
      if (c == '\n') {
        if (lineLen > 0 && line[0] == '#') {
          oldest = static_cast<uint32_t>(strtoul(line + 1, nullptr, 10));
          have_oldest = true;
          break;
        }
        lineLen = 0;
        continue;
      }
      if (lineLen < sizeof(line) - 1) {
        line[lineLen++] = c;
      }
    }
  }

  const uint32_t next = lastSeq();
  bool gap = false;
  const char* note = "";
  if (since > next) {
    gap = true;
    note = "log restarted; earlier lines are gone";
  } else if (have_oldest && oldest > since + 1) {
    gap = true;
    note = "lines dropped: the live buffer wrapped";
  } else if (!have_oldest && since < next) {
    gap = true;
    note = "lines dropped: the live buffer wrapped";
  }

  out.reserve(len_ * 2 + 224);
  out += "{\"lines\":[";
  bool first = true;
  char line[256];
  size_t lineLen = 0;
  for (size_t i = 0; i < len_; ++i) {
    const char c = live_[(start_ + i) % kLiveSize];
    if (c != '\n') {
      if (lineLen < sizeof(line) - 1) {
        line[lineLen++] = c;
      }
      continue;
    }
    line[lineLen] = '\0';
    uint32_t seq = 0;
    if (lineLen > 0 && line[0] == '#') {
      seq = static_cast<uint32_t>(strtoul(line + 1, nullptr, 10));
    }
    if (seq > since) {
      if (!first) {
        out += ',';
      }
      first = false;
      out += "{\"seq\":";
      out += static_cast<unsigned long>(seq);
      out += ",\"line\":\"";
      appendJsonEscaped(out, line, lineLen);
      out += "\"}";
    }
    lineLen = 0;
  }
  out += "],\"next\":";
  out += static_cast<unsigned long>(next);
  out += ",\"buffered\":";
  out += static_cast<unsigned long>(len_);
  out += ",\"seeded\":false,\"gap\":";
  out += gap ? "true" : "false";
  out += ",\"truncated\":";
  out += gap ? "true" : "false";
  if (gap) {
    out += ",\"note\":\"";
    out += note;
    out += "\"";
  }
  out += "}";
  return out;
}

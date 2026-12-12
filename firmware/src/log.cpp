#include "log.h"

#include <esp_heap_caps.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "state_lock.h"

LogService Log;

namespace {

// heap thresholds
constexpr uint32_t kLowFreeBytes = 32768;
constexpr uint32_t kLowLargestBytes = 16384;
constexpr uint32_t kRecoverFreeBytes = 40960;
constexpr uint32_t kRecoverLargestBytes = 20480;
constexpr uint32_t kRateLimitMs = 5000;
constexpr uint32_t kSampleMs = 250;

}  // namespace

void LogService::begin(unsigned long baud) {
  (void)baud;
  // starts the logger
  begun_ = true;
  ensureBuffers();

  // restores the stream mask
  prefs_ok_ = prefs_.begin("log", false);
  if (prefs_ok_) {
    mask_ = prefs_.getUChar("mask", mask_) & 0x0F;
  }
}

// allocates the static arena
bool LogService::ensureBuffers() {
  if (arena_ != nullptr) {
    return true;
  }
  void* raw = arena_storage_;
  memset(raw, 0, sizeof(arena_storage_));
  char* cursor = static_cast<char*>(raw);
  live_ = cursor;
  cursor += kLiveSize;
  warn_cache_ = reinterpret_cast<CachedLine*>(cursor);
  cursor += kCacheCount * sizeof(CachedLine);
  error_cache_ = reinterpret_cast<CachedLine*>(cursor);
  cursor += kCacheCount * sizeof(CachedLine);
  rate_ = reinterpret_cast<RateEntry*>(cursor);
  arena_ = raw;
  start_ = 0;
  len_ = 0;
  limit_ = kLiveSize;
  warn_count_ = warn_next_ = 0;
  error_count_ = error_next_ = 0;
  rate_next_ = 0;
  return true;
}

// keeps the window full
void LogService::releaseMemory() {
  StateGuard guard(__FILE__, __LINE__);
  limit_ = kLiveSize;
}

void LogService::restoreMemory() {
  StateGuard guard(__FILE__, __LINE__);
  ensureBuffers();
  limit_ = kLiveSize;
}

const char* LogService::levelName(LogLevel level) {
  switch (level) {
    case LogLevel::Error:
      return "error";
    case LogLevel::Warn:
      return "warning";
    case LogLevel::Info:
      return "info";
    case LogLevel::Debug:
      return "debug";
  }
  return "error";
}

void LogService::setMask(uint8_t mask) {
  mask_ = mask & 0x0F;
  if (prefs_ok_) {
    prefs_.putUChar("mask", mask_);
  }
}

// maps the level letter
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

// reports low-memory state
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
    return;
  }
  // resets against the real heap
  const uint32_t free_now = static_cast<uint32_t>(ESP.getFreeHeap());
  const uint32_t largest_now = static_cast<uint32_t>(
      heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
  low_free_ = free_now;
  low_largest_ = largest_now;
  low_sample_ms_ = millis();
  low_sampled_ = true;
  low_state_ = free_now < kLowFreeBytes || largest_now < kLowLargestBytes;
}

// formats and routes one line
void LogService::vlogf(LogLevel level, const char* tag, const char* fmt,
                       va_list ap) {
  StateGuard guard(__FILE__, __LINE__);
  char msg[160];
  vsnprintf(msg, sizeof(msg), fmt, ap);

  // applies low-memory policy
  const bool low_now = lowMemoryMode();
  if (low_now && (level == LogLevel::Debug || level == LogLevel::Info)) {
    return;
  }
  // shrinks the live window
  if (arena_ != nullptr) {
    limit_ = low_now ? kLiveLowSize : kLiveSize;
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

    // drops repeated lines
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
  }

  const uint32_t seq = nextSeq_++;
  char line[224];
  int n = snprintf(line, sizeof(line), "#%lu %c %s: ",
                   static_cast<unsigned long>(seq), levelChar(level), tag);
  if (n < 0) {
    return;
  }
  size_t used = static_cast<size_t>(n);
  if (used >= sizeof(line) - 2) {
    used = sizeof(line) - 2;
  }
  size_t room = sizeof(line) - used - 2;
  size_t m = strlen(msg);
  if (m > room) {
    m = room;
  }
  memcpy(line + used, msg, m);
  used += m;
  line[used++] = '\n';
  line[used] = '\0';

  // caches warn and error
  if (arena_ != nullptr) {
    if (level == LogLevel::Warn) {
      appendCache(warn_cache_, warn_count_, warn_next_, seq, line, used);
    } else if (level == LogLevel::Error) {
      appendCache(error_cache_, error_count_, error_next_, seq, line, used);
    }
  }

  // streams selected levels
  if ((mask_ & typeBit(level)) == 0) {
    return;
  }
  if (arena_ != nullptr) {
    appendLive(line, used);
  }
}

void LogService::logf(LogLevel level, const char* tag, const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vlogf(level, tag, fmt, ap);
  va_end(ap);
}

void LogService::debug(const char* tag, const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vlogf(LogLevel::Debug, tag, fmt, ap);
  va_end(ap);
}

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

// appends to the live buffer
void LogService::appendLive(const char* line, size_t len) {
  if (live_ == nullptr) {
    return;
  }
  for (size_t i = 0; i < len; ++i) {
    if (len_ == limit_) {
      start_ = (start_ + 1) % kLiveSize;
      --len_;
    }
    live_[(start_ + len_) % kLiveSize] = line[i];
    ++len_;
  }
  // trims to a line boundary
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

// stores one cached line
void LogService::appendCache(CachedLine* cache, uint8_t& count,
                             uint8_t& next, uint32_t seq, const char* line,
                             size_t len) {
  if (cache == nullptr) {
    return;
  }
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

String LogService::json(uint32_t since) const {
  StateGuard guard(__FILE__, __LINE__);
  String out;
  // returns an empty payload
  if (arena_ == nullptr) {
    out.reserve(128);
    out += "{\"lines\":[],\"next\":";
    out += static_cast<unsigned long>(lastSeq());
    out += ",\"buffered\":0,\"seeded\":";
    out += since == 0 ? "true" : "false";
    out += ",\"warnings\":0,\"errors\":0,\"mask\":";
    out += static_cast<unsigned>(mask_);
    out += ",\"truncated\":true}";
    return out;
  }

  // seeds both caches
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
    // sorts seeded lines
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
    out += ",\"mask\":";
    out += static_cast<unsigned>(mask_);
    out += ",\"truncated\":false}";
    return out;
  }

  // finds the oldest sequence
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
  out += ",\"mask\":";
  out += static_cast<unsigned>(mask_);
  out += "}";
  return out;
}

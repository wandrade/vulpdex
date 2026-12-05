#include "memory_guard.h"

#include <esp_heap_caps.h>
#include <stdio.h>

#include "log.h"

namespace {

// floor chosen from measured TLS work: below this free/largest pair the next
// TLS, wifi or web allocation is at risk. Recovery needs headroom above the
// floor to avoid flapping.
constexpr uint32_t kLowFreeBytes = 24576;
constexpr uint32_t kLowLargestBytes = 16384;
constexpr uint32_t kRecoverFreeBytes = 32768;
constexpr uint32_t kRecoverLargestBytes = 24576;
constexpr uint8_t kMaxEvictions = 4;

LogService* g_log = nullptr;
bool g_low = false;
bool g_sampled = false;
uint32_t g_last_sample_ms = 0;
uint32_t g_free = 0;
uint32_t g_largest = 0;
uint32_t g_min_free = 0xFFFFFFFFUL;
uint32_t g_min_largest = 0xFFFFFFFFUL;
uint32_t g_low_entries = 0;
uint32_t g_last_low_log_ms = 0;
uint32_t g_polls_deferred = 0;
struct Eviction {
  void (*callback)();
  void* context;
};
Eviction g_evictions[kMaxEvictions] = {};
uint8_t g_eviction_count = 0;

uint32_t currentFreeHeap() {
  return static_cast<uint32_t>(ESP.getFreeHeap());
}

uint32_t currentLargestBlock() {
  return static_cast<uint32_t>(
      heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
}

void runEvictions() {
  for (uint8_t i = 0; i < g_eviction_count; ++i) {
    if (g_evictions[i].callback != nullptr) {
      g_evictions[i].callback();
    }
  }
}

}  // namespace

namespace MemoryGuard {

void begin(LogService& log) {
  g_log = &log;
  g_free = currentFreeHeap();
  g_largest = currentLargestBlock();
  g_min_free = g_free;
  g_min_largest = g_largest;
  g_last_sample_ms = millis();
  g_sampled = true;
  log.info("MEM", "heap floor monitor: free=%lu largest=%lu floor=%lu/%lu",
           static_cast<unsigned long>(g_free),
           static_cast<unsigned long>(g_largest),
           static_cast<unsigned long>(kLowFreeBytes),
           static_cast<unsigned long>(kLowLargestBytes));
}

void loop() {
  const uint32_t now = millis();
  if (g_last_sample_ms != 0 && now - g_last_sample_ms < 1000) {
    return;
  }
  g_last_sample_ms = now;
  g_free = currentFreeHeap();
  g_largest = currentLargestBlock();
  g_sampled = true;
  if (g_free < g_min_free) {
    g_min_free = g_free;
  }
  if (g_largest < g_min_largest) {
    g_min_largest = g_largest;
  }

  if (!g_low && (g_free < kLowFreeBytes || g_largest < kLowLargestBytes)) {
    g_low = true;
    ++g_low_entries;
    // one LOW HEAP line per episode, and never more than once a minute
    const uint32_t now_ms = millis();
    if (g_log != nullptr &&
        (g_last_low_log_ms == 0 || now_ms - g_last_low_log_ms >= 60000UL)) {
      g_last_low_log_ms = now_ms;
      g_log->warn("MEM",
                  "LOW HEAP free=%lu largest=%lu (floor %lu/%lu); dropping "
                  "caches and deferring non-essential polls",
                  static_cast<unsigned long>(g_free),
                  static_cast<unsigned long>(g_largest),
                  static_cast<unsigned long>(kLowFreeBytes),
                  static_cast<unsigned long>(kLowLargestBytes));
    }
    runEvictions();
    return;
  }

  if (g_low && g_free >= kRecoverFreeBytes &&
      g_largest >= kRecoverLargestBytes) {
    g_low = false;
    if (g_log != nullptr) {
      // the LogService also reports the OFF edge; this detail line is debug
      g_log->debug("MEM",
                   "heap recovered free=%lu largest=%lu; caches and polls "
                   "resume",
                   static_cast<unsigned long>(g_free),
                   static_cast<unsigned long>(g_largest));
    }
  }
}

bool low() { return g_low; }

uint32_t freeHeap() {
  if (!g_sampled) {
    g_free = currentFreeHeap();
  }
  return g_free;
}

uint32_t largestBlock() {
  if (!g_sampled) {
    g_largest = currentLargestBlock();
  }
  return g_largest;
}

uint32_t minFreeHeap() { return g_min_free; }
uint32_t minLargestBlock() { return g_min_largest; }
uint32_t lowEntries() { return g_low_entries; }
uint32_t pollsDeferred() { return g_polls_deferred; }

void registerEviction(void (*callback)(), void* context) {
  if (callback == nullptr || g_eviction_count >= kMaxEvictions) {
    return;
  }
  g_evictions[g_eviction_count].callback = callback;
  g_evictions[g_eviction_count].context = context;
  ++g_eviction_count;
}

void notePollDeferred() { ++g_polls_deferred; }

}  // namespace MemoryGuard

#include "crash_breadcrumb.h"

#include <Preferences.h>
#include <esp_attr.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <new>
#include <stdio.h>
#include <string.h>

#include "boot_guard.h"
#include "log.h"
#include "memory_guard.h"

namespace {

constexpr uint32_t kMagic = 0x56425042UL;  // "VBPB"
constexpr const char* kNamespace = "crumb";
constexpr const char* kKey = "marker";

// copy the record to NVS once per interval, or more often while the heap is
// below the danger line. The RTC copy is updated on every mark, so the NVS
// cadence only controls power-loss coverage. Keeping it coarse avoids
// unnecessary flash wear on a device that marks every publish and request.
constexpr uint32_t kPersistIntervalMs = 30000;
constexpr uint32_t kPressurePersistMs = 10000;
constexpr uint32_t kPressureFreeBytes = 32768;
constexpr uint32_t kPressureLargestBytes = 18432;

struct Stored {
  uint32_t magic;
  uint32_t seq;
  uint32_t boot_count;
  uint8_t running;
  uint8_t reserved[3];
  char operation[28];
  char task[12];
  uint32_t free_heap;
  uint32_t largest;
};

static_assert(sizeof(Stored) == 64, "breadcrumb record should stay tiny");

// retained through panic and watchdog resets; zeroed by a power-on reset
RTC_NOINIT_ATTR Stored g_rtc;

LogService* g_log = nullptr;
SemaphoreHandle_t g_mutex = nullptr;
CrashBreadcrumb::Marker g_last;
uint32_t g_seq = 1;
uint32_t g_writes = 0;
uint32_t g_write_failures = 0;
uint32_t g_skipped = 0;
uint32_t g_last_persist_ms = 0;
bool g_have_persist = false;
bool g_nvs_running = false;
uint32_t g_nvs_seq = 0;

void copyText(char* dst, size_t size, const char* src) {
  if (dst == nullptr || size == 0) {
    return;
  }
  if (src == nullptr) {
    dst[0] = '\0';
    return;
  }
  snprintf(dst, size, "%s", src);
}

void fill(Stored& out, bool running, uint32_t seq, const char* operation,
          const char* task, uint32_t free_heap, uint32_t largest) {
  memset(&out, 0, sizeof(out));
  out.magic = kMagic;
  out.seq = seq;
  out.boot_count = BootGuard::status().boot_count;
  out.running = running ? 1 : 0;
  copyText(out.operation, sizeof(out.operation), operation);
  copyText(out.task, sizeof(out.task), task);
  out.free_heap = free_heap;
  out.largest = largest;
}

bool readNvs(Stored& out) {
  Preferences prefs;
  if (!prefs.begin(kNamespace, true)) {
    return false;
  }
  const size_t got = prefs.getBytes(kKey, &out, sizeof(out));
  prefs.end();
  return got == sizeof(out) && out.magic == kMagic;
}

bool writeNvs(const Stored& value) {
  Preferences prefs;
  if (!prefs.begin(kNamespace, false)) {
    if (g_log != nullptr) {
      g_log->warn("CRUMB", "cannot open nvs namespace %s", kNamespace);
    }
    return false;
  }
  const size_t wrote = prefs.putBytes(kKey, &value, sizeof(value));
  prefs.end();
  if (wrote != sizeof(value)) {
    if (g_log != nullptr) {
      g_log->warn("CRUMB", "nvs marker write failed (%u of %u bytes)",
                  static_cast<unsigned>(wrote),
                  static_cast<unsigned>(sizeof(value)));
    }
    return false;
  }
  ++g_writes;
  return true;
}

bool pressure() {
  return ESP.getFreeHeap() < kPressureFreeBytes ||
         ESP.getMaxAllocHeap() < kPressureLargestBytes || MemoryGuard::low();
}

const char* shown(const char* text) {
  return text != nullptr && text[0] != '\0' ? text : "?";
}

}  // namespace

namespace CrashBreadcrumb {

void begin(LogService& log) {
  g_log = &log;
  g_mutex = xSemaphoreCreateMutex();
  if (g_mutex == nullptr) {
    log.error("CRUMB", "cannot allocate marker mutex");
    return;
  }

  Stored rtc;
  memcpy(&rtc, &g_rtc, sizeof(rtc));
  const bool rtc_valid = rtc.magic == kMagic && rtc.boot_count != 0;
  Stored nvs;
  const bool nvs_valid = readNvs(nvs);

  // report the freshest of the two copies
  const Stored* latest = nullptr;
  if (rtc_valid && (!nvs_valid || rtc.seq >= nvs.seq)) {
    latest = &rtc;
  } else if (nvs_valid) {
    latest = &nvs;
  }
  const uint32_t boot_count = BootGuard::status().boot_count;
  if (latest != nullptr) {
    const bool previous_boot =
        latest->boot_count != 0 && latest->boot_count < boot_count;
    if (latest->running) {
      if (BootGuard::status().abnormal) {
        log.error("CRUMB",
                  "previous boot stopped during '%s' (task=%s seq=%lu "
                  "free=%lu largest=%lu boot=%lu%s)",
                  shown(latest->operation), shown(latest->task),
                  static_cast<unsigned long>(latest->seq),
                  static_cast<unsigned long>(latest->free_heap),
                  static_cast<unsigned long>(latest->largest),
                  static_cast<unsigned long>(latest->boot_count),
                  previous_boot ? "" : " current");
      } else {
        log.warn("CRUMB",
                 "operation '%s' (task=%s seq=%lu free=%lu largest=%lu) "
                 "did not finish before a clean reset",
                 shown(latest->operation), shown(latest->task),
                 static_cast<unsigned long>(latest->seq),
                 static_cast<unsigned long>(latest->free_heap),
                 static_cast<unsigned long>(latest->largest));
      }
    } else {
      log.info("CRUMB",
               "last risky operation '%s' (task=%s seq=%lu free=%lu "
               "largest=%lu) completed before the reset",
               shown(latest->operation), shown(latest->task),
               static_cast<unsigned long>(latest->seq),
               static_cast<unsigned long>(latest->free_heap),
               static_cast<unsigned long>(latest->largest));
    }
  }

  // the next sequence continues above anything already stored
  g_seq = 1;
  if (rtc_valid && rtc.seq >= g_seq) {
    g_seq = rtc.seq + 1;
  }
  if (nvs_valid && nvs.seq >= g_seq) {
    g_seq = nvs.seq + 1;
  }

  // start this boot with a clean RTC record
  fill(g_rtc, false, g_seq, "boot", "main", ESP.getFreeHeap(),
       ESP.getMaxAllocHeap());
  g_last.seq = g_rtc.seq;
  g_last.running = false;
  copyText(g_last.operation, sizeof(g_last.operation), g_rtc.operation);
  copyText(g_last.task, sizeof(g_last.task), g_rtc.task);
  g_last.free_heap = g_rtc.free_heap;
  g_last.largest = g_rtc.largest;

  // clear a stale persistent copy so the next boot does not report it again
  if (rtc_valid || nvs_valid) {
    Stored clean = g_rtc;
    if (writeNvs(clean)) {
      g_nvs_running = false;
      g_nvs_seq = clean.seq;
    } else {
      ++g_write_failures;
    }
  }
  g_have_persist = false;
  g_last_persist_ms = 0;
}

uint32_t mark(const char* operation, const char* task) {
  if (g_mutex == nullptr) {
    return 0;
  }
  if (xSemaphoreTake(g_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
    return 0;
  }

  const uint32_t seq = g_seq++;
  const uint32_t now = millis();
  const uint32_t free_heap = static_cast<uint32_t>(ESP.getFreeHeap());
  const uint32_t largest = static_cast<uint32_t>(ESP.getMaxAllocHeap());
  fill(g_rtc, true, seq, operation, task, free_heap, largest);

  g_last.seq = seq;
  g_last.running = true;
  copyText(g_last.operation, sizeof(g_last.operation), operation);
  copyText(g_last.task, sizeof(g_last.task), task);
  g_last.free_heap = free_heap;
  g_last.largest = largest;

  bool persist = !g_have_persist ||
                 now - g_last_persist_ms >= kPersistIntervalMs;
  if (!persist && pressure() &&
      now - g_last_persist_ms >= kPressurePersistMs) {
    persist = true;
  }
  // only the network tasks back the marker up to NVS; main/web/led marks are
  // RTC-only so a state-lock holder never waits on a flash write
  const bool persistable =
      task != nullptr &&
      (strcmp(task, "mqtt") == 0 || strcmp(task, "spotify") == 0);
  if (!persistable) {
    xSemaphoreGive(g_mutex);
    return seq;
  }
  if (persist) {
    // copy before releasing: the value is small and the mutex keeps g_rtc
    // stable while NVS is written
    if (writeNvs(g_rtc)) {
      g_have_persist = true;
      g_last_persist_ms = now;
      g_nvs_running = true;
      g_nvs_seq = seq;
    } else {
      ++g_write_failures;
    }
  } else {
    ++g_skipped;
  }

  xSemaphoreGive(g_mutex);
  return seq;
}

void clear(uint32_t seq) {
  if (g_mutex == nullptr || seq == 0) {
    return;
  }
  if (xSemaphoreTake(g_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
    return;
  }

  const bool owns_rtc =
      g_rtc.magic == kMagic && g_rtc.seq == seq && g_rtc.running != 0;
  if (owns_rtc) {
    g_rtc.running = 0;
    if (g_last.seq == seq) {
      g_last.running = false;
    }
  }

  // Only touch the persistent copy when this operation owns it. If another
  // task has persisted a newer marker, leave that marker running.
  if (g_nvs_running && g_nvs_seq == seq) {
    // g_rtc may already hold a newer operation from the other task; copying it
    // keeps the persistent record aligned with the freshest RTC marker.
    if (writeNvs(g_rtc)) {
      g_nvs_running = g_rtc.running != 0;
      g_nvs_seq = g_rtc.seq;
      g_have_persist = true;
      g_last_persist_ms = millis();
    } else {
      ++g_write_failures;
    }
  }

  xSemaphoreGive(g_mutex);
}

bool last(Marker& out) {
  if (g_mutex == nullptr) {
    return false;
  }
  if (xSemaphoreTake(g_mutex, pdMS_TO_TICKS(50)) != pdTRUE) {
    return false;
  }
  const bool valid = g_rtc.magic == kMagic;
  out.seq = g_rtc.seq;
  out.running = g_rtc.running != 0;
  copyText(out.operation, sizeof(out.operation), g_rtc.operation);
  copyText(out.task, sizeof(out.task), g_rtc.task);
  out.free_heap = g_rtc.free_heap;
  out.largest = g_rtc.largest;
  xSemaphoreGive(g_mutex);
  return valid;
}

uint32_t writes() { return g_writes; }
uint32_t skipped() { return g_skipped; }
uint32_t writeFailures() { return g_write_failures; }

Guard::Guard(const char* operation, const char* task)
    : seq_(mark(operation, task)) {}

Guard::~Guard() { clear(seq_); }

}  // namespace CrashBreadcrumb

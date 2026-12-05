#include "nvs_guard.h"

#include <atomic>
#include <nvs.h>
#include <stdio.h>
#include <string.h>

#include "log.h"

namespace {

std::atomic<uint32_t> g_armed_failures{0};
bool g_stats_valid = false;
uint32_t g_free_entries = 0;
uint32_t g_used_entries = 0;
uint32_t g_total_entries = 0;
uint32_t g_namespace_count = 0;

// the default NVS partition is labelled "nvs" in partitions.csv
constexpr const char* kPartition = "nvs";
// below this many free entries the partition is treated as nearly full
constexpr uint32_t kLowFreeEntries = 8;
constexpr size_t kBackupBytes = 32;

void readStats() {
  nvs_stats_t stats;
  memset(&stats, 0, sizeof(stats));
  const esp_err_t err = nvs_get_stats(kPartition, &stats);
  if (err != ESP_OK) {
    g_stats_valid = false;
    return;
  }
  g_stats_valid = true;
  g_free_entries = static_cast<uint32_t>(stats.free_entries);
  g_used_entries = static_cast<uint32_t>(stats.used_entries);
  g_total_entries = static_cast<uint32_t>(stats.total_entries);
  g_namespace_count = static_cast<uint32_t>(stats.namespace_count);
}

}  // namespace

namespace NvsGuard {

void begin(LogService& log) {
  readStats();
  NvsGuard::partitionFull();
  if (!g_stats_valid) {
    log.warn("NVS", "partition stats unavailable; writes report failures only");
    return;
  }
  log.info("NVS",
           "partition stats total=%lu used=%lu free=%lu namespaces=%lu%s",
           static_cast<unsigned long>(g_total_entries),
           static_cast<unsigned long>(g_used_entries),
           static_cast<unsigned long>(g_free_entries),
           static_cast<unsigned long>(g_namespace_count),
           partitionFull() ? " (LOW)" : "");
}

void armWriteFailure(uint32_t count) {
  g_armed_failures.store(count);
  Log.warn("NVS", "fault injection: %lu write failure(s) armed",
           static_cast<unsigned long>(count));
}

uint32_t armedWriteFailures() { return g_armed_failures.load(); }

bool takeWriteFailure() {
  uint32_t current = g_armed_failures.load();
  while (current > 0) {
    if (g_armed_failures.compare_exchange_weak(current, current - 1)) {
      return true;
    }
  }
  return false;
}

bool allowWrite(LogService& log, const char* ns, const char* key) {
  if (!takeWriteFailure()) {
    return true;
  }
  readStats();
  log.error("NVS",
            "injected write failure ns=%s key=%s free=%lu used=%lu; keeping "
            "the previous record",
            ns != nullptr ? ns : "?", key != nullptr ? key : "?",
            static_cast<unsigned long>(g_free_entries),
            static_cast<unsigned long>(g_used_entries));
  return false;
}

void logWriteFailure(LogService& log, const char* ns, const char* key,
                     size_t requested, size_t written) {
  readStats();
  log.error("NVS",
            "write failed ns=%s key=%s requested=%u written=%u free=%lu "
            "used=%lu%s",
            ns != nullptr ? ns : "?", key != nullptr ? key : "?",
            static_cast<unsigned>(requested), static_cast<unsigned>(written),
            static_cast<unsigned long>(g_free_entries),
            static_cast<unsigned long>(g_used_entries),
            partitionFull() ? " (partition full)" : "");
}

void logOpenFailure(LogService& log, const char* ns, bool opened) {
  if (opened) {
    return;
  }
  readStats();
  log.error("NVS",
            "cannot open namespace %s; free=%lu used=%lu%s; continuing in RAM",
            ns != nullptr ? ns : "?",
            static_cast<unsigned long>(g_free_entries),
            static_cast<unsigned long>(g_used_entries),
            partitionFull() ? " (partition full)" : "");
}

bool partitionFull() {
  if (!g_stats_valid) {
    return false;
  }
  return g_free_entries < kLowFreeEntries;
}

uint32_t freeEntries() {
  if (!g_stats_valid) {
    readStats();
  }
  return g_free_entries;
}

uint32_t usedEntries() {
  if (!g_stats_valid) {
    readStats();
  }
  return g_used_entries;
}

uint32_t totalEntries() {
  if (!g_stats_valid) {
    readStats();
  }
  return g_total_entries;
}

uint32_t namespaceCount() {
  if (!g_stats_valid) {
    readStats();
  }
  return g_namespace_count;
}

void logCorruptRecord(LogService& log, const char* ns, const char* key,
                      const uint8_t* data, size_t len) {
  if (data == nullptr || len == 0) {
    log.warn("NVS", "corrupt record ns=%s key=%s is empty; using defaults",
             ns != nullptr ? ns : "?", key != nullptr ? key : "?");
    return;
  }
  const size_t shown = len < kBackupBytes ? len : kBackupBytes;
  char hex[kBackupBytes * 3 + 1];
  size_t pos = 0;
  for (size_t i = 0; i < shown && pos + 3 < sizeof(hex); ++i) {
    pos += static_cast<size_t>(
        snprintf(hex + pos, sizeof(hex) - pos, "%02X", data[i]));
  }
  hex[pos] = '\0';
  log.warn("NVS",
           "corrupt record backup ns=%s key=%s len=%u hex=%s%s; falling back "
           "to defaults",
           ns != nullptr ? ns : "?", key != nullptr ? key : "?",
           static_cast<unsigned>(len), hex,
           len > shown ? "..." : "");
}

void logNamespaceBackup(LogService& log, const char* ns) {
  if (ns == nullptr) {
    return;
  }
  nvs_iterator_t it = nvs_entry_find(kPartition, ns, NVS_TYPE_ANY);
  unsigned count = 0;
  char keys[384] = {0};
  size_t pos = 0;
  while (it != nullptr && count < 24) {
    nvs_entry_info_t info;
    memset(&info, 0, sizeof(info));
    nvs_entry_info(it, &info);
    const int wrote = snprintf(keys + pos, sizeof(keys) - pos, "%s%s/%u",
                               count == 0 ? "" : ",",
                               info.key[0] != '\0' ? info.key : "?",
                               static_cast<unsigned>(info.type));
    if (wrote > 0) {
      pos += static_cast<size_t>(wrote);
      if (pos >= sizeof(keys)) {
        pos = sizeof(keys) - 1;
      }
    }
    ++count;
    it = nvs_entry_next(it);
  }
  if (it != nullptr) {
    nvs_release_iterator(it);
  }
  log.warn("NVS", "namespace backup ns=%s keys=%u [%s]%s", ns, count, keys,
           count >= 24 ? "..." : "");
}

}  // namespace NvsGuard

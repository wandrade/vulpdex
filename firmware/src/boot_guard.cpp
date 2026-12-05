#include "boot_guard.h"

#include <Preferences.h>
#include <esp_system.h>

#include "log.h"
#include "nvs_guard.h"

namespace {

constexpr const char* kNamespace = "boot";
// three abnormal resets inside this many boots enters safe mode
constexpr uint32_t kAbnormalLimit = 3;
constexpr uint32_t kWindowBoots = 5;

LogService* g_log = nullptr;
BootGuard::Status g_status;
bool g_ready = false;

bool abnormalReason(esp_reset_reason_t reason) {
  switch (reason) {
    case ESP_RST_PANIC:
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:
    case ESP_RST_BROWNOUT:
      return true;
    default:
      return false;
  }
}

}  // namespace

namespace BootGuard {

const char* resetReasonName(uint32_t reason) {
  switch (static_cast<esp_reset_reason_t>(reason)) {
    case ESP_RST_UNKNOWN:
      return "unknown";
    case ESP_RST_POWERON:
      return "poweron";
    case ESP_RST_EXT:
      return "external";
    case ESP_RST_SW:
      return "software";
    case ESP_RST_PANIC:
      return "panic";
    case ESP_RST_INT_WDT:
      return "int_wdt";
    case ESP_RST_TASK_WDT:
      return "task_wdt";
    case ESP_RST_WDT:
      return "wdt";
    case ESP_RST_DEEPSLEEP:
      return "deepsleep";
    case ESP_RST_BROWNOUT:
      return "brownout";
    case ESP_RST_SDIO:
      return "sdio";
    default:
      return "other";
  }
}

void begin(LogService& log) {
  g_log = &log;
  const esp_reset_reason_t reason = esp_reset_reason();
  g_status.reset_reason = static_cast<uint32_t>(reason);
  g_status.abnormal = abnormalReason(reason);

  Preferences prefs;
  if (!prefs.begin(kNamespace, false)) {
    NvsGuard::logOpenFailure(log, kNamespace, false);
    log.warn("BOOT",
             "reset reason %u (%s); crash counters unavailable",
             static_cast<unsigned>(g_status.reset_reason),
             resetReasonName(g_status.reset_reason));
    g_ready = false;
    return;
  }
  g_ready = true;

  g_status.boot_count = prefs.getULong("boot_count", 0) + 1;
  g_status.crash_count = prefs.getULong("crash_count", 0);
  g_status.abnormal_count = prefs.getULong("abnormal_count", 0);
  g_status.window_start_boot = prefs.getULong("win_start", 0);
  const bool safe_flag = prefs.getBool("safe_mode", false);

  // safe_mode in NVS means "make the next boot safe". It is consumed here so
  // a safe-mode boot returns to normal on the following reset unless a new
  // abnormal reset re-arms it.
  bool next_safe_mode = false;
  if (safe_flag) {
    // safe mode lasts exactly one boot unless the device crashes again
    g_status.safe_mode = true;
    g_status.abnormal_count = 0;
    next_safe_mode = false;
    log.error("BOOT",
              "SAFE MODE: previous boot requested recovery; Wi-Fi and web only, "
              "reader/Spotify/MQTT/LED suppress");
  } else if (g_status.abnormal) {
    ++g_status.crash_count;
    if (g_status.window_start_boot == 0 ||
        g_status.boot_count <= g_status.window_start_boot ||
        g_status.boot_count - g_status.window_start_boot >= kWindowBoots) {
      g_status.window_start_boot = g_status.boot_count;
      g_status.abnormal_count = 1;
    } else {
      ++g_status.abnormal_count;
    }
    if (g_status.abnormal_count >= kAbnormalLimit) {
      g_status.safe_mode = true;
      next_safe_mode = true;
      log.error("BOOT",
                "SAFE MODE: %lu abnormal resets in %lu boots; entering "
                "safe-mode boot",
                static_cast<unsigned long>(g_status.abnormal_count),
                static_cast<unsigned long>(kWindowBoots));
    }
  } else {
    // a clean reset ends the crash window
    g_status.abnormal_count = 0;
    g_status.window_start_boot = g_status.boot_count;
  }

  // persist the next decision before any risky service starts
  size_t written = 0;
  written += prefs.putULong("boot_count", g_status.boot_count);
  written += prefs.putULong("crash_count", g_status.crash_count);
  written += prefs.putULong("abnormal_count", g_status.abnormal_count);
  written += prefs.putULong("win_start", g_status.window_start_boot);
  written += prefs.putUInt("reset_reason", g_status.reset_reason);
  const size_t safe_written = prefs.putBool("safe_mode", next_safe_mode);
  written += safe_written;
  prefs.end();
  if (written == 0) {
    NvsGuard::logWriteFailure(log, kNamespace, "boot counters", 5, written);
  }

  log.info("BOOT",
           "reset reason %u (%s) boot=%lu crash=%lu abnormal=%lu/%lu "
           "win_start=%lu safe_mode=%s",
           static_cast<unsigned>(g_status.reset_reason),
           resetReasonName(g_status.reset_reason),
           static_cast<unsigned long>(g_status.boot_count),
           static_cast<unsigned long>(g_status.crash_count),
           static_cast<unsigned long>(g_status.abnormal_count),
           static_cast<unsigned long>(kAbnormalLimit),
           static_cast<unsigned long>(g_status.window_start_boot),
           g_status.safe_mode ? "yes" : "no");
  log.info("BOOT", "safe flag read=%d next=%d wrote=%u",
           safe_flag ? 1 : 0, next_safe_mode ? 1 : 0,
           static_cast<unsigned>(safe_written));
}

bool safeMode() { return g_status.safe_mode; }
const Status& status() { return g_status; }

void requestSafeMode(const char* reason) {
  g_status.safe_mode = true;
  if (g_ready) {
    Preferences prefs;
    if (prefs.begin(kNamespace, false)) {
      prefs.putBool("safe_mode", true);
      prefs.putULong("abnormal_count", kAbnormalLimit);
      prefs.end();
    } else if (g_log != nullptr) {
      NvsGuard::logOpenFailure(*g_log, kNamespace, false);
    }
  }
  if (g_log != nullptr) {
    g_log->error("BOOT", "safe mode requested for the next boot: %s",
                 reason != nullptr ? reason : "supervisor recovery exhausted");
  }
}

void markHealthy() {
  if (!g_ready || g_status.abnormal_count == 0) {
    return;
  }
  Preferences prefs;
  if (!prefs.begin(kNamespace, false)) {
    NvsGuard::logOpenFailure(*g_log, kNamespace, false);
    return;
  }
  prefs.putULong("abnormal_count", 0);
  prefs.putULong("win_start", g_status.boot_count);
  prefs.end();
  g_status.abnormal_count = 0;
  g_status.window_start_boot = g_status.boot_count;
  if (g_log != nullptr) {
    g_log->info("BOOT", "boot health confirmed; crash window cleared");
  }
}

}  // namespace BootGuard

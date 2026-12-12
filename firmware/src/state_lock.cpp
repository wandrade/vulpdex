#include "state_lock.h"

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <esp_timer.h>
#include <string.h>

namespace {

SemaphoreHandle_t g_mutex = nullptr;
TaskHandle_t g_owner = nullptr;
uint32_t g_depth = 0;
uint32_t g_wait_max_us = 0;
uint32_t g_hold_max_us = 0;
uint32_t g_hold_start_us = 0;
uint32_t g_contention = 0;
const char* g_hold_file = nullptr;
uint32_t g_hold_line = 0;
const char* g_max_hold_file = nullptr;
uint32_t g_max_hold_line = 0;

uint32_t nowUs() {
  return static_cast<uint32_t>(esp_timer_get_time());
}

// trims the path
const char* baseName(const char* path) {
  if (path == nullptr) {
    return "unknown";
  }
  const char* slash = strrchr(path, '/');
  return slash != nullptr ? slash + 1 : path;
}

}  

void stateLockBegin() {
  if (g_mutex != nullptr) {
    return;
  }

  // creates a recursive mutex
  g_mutex = xSemaphoreCreateRecursiveMutex();
}

bool stateLockReady() { return g_mutex != nullptr; }

void stateLock() {
  if (g_mutex == nullptr) {
    return;
  }
  // measures the wait
  const uint32_t start = nowUs();
  if (xSemaphoreTakeRecursive(g_mutex, portMAX_DELAY) != pdTRUE) {
    return;
  }
  const uint32_t waited = nowUs() - start;
  if (waited > g_wait_max_us) {
    g_wait_max_us = waited;
  }
  if (waited > 200) {
    ++g_contention;
  }
  // tracks the outermost holder
  if (g_depth == 0) {
    g_owner = xTaskGetCurrentTaskHandle();
    g_hold_start_us = nowUs();
    g_hold_file = nullptr;
    g_hold_line = 0;
  }
  ++g_depth;
}

void stateUnlock() {
  if (g_mutex == nullptr) {
    return;
  }
  if (g_depth > 0) {
    // releases one level
    --g_depth;
    // measures the hold
    if (g_depth == 0 && g_owner == xTaskGetCurrentTaskHandle()) {
      const uint32_t held = nowUs() - g_hold_start_us;
      if (held > g_hold_max_us) {
        g_hold_max_us = held;
        g_max_hold_file = g_hold_file;
        g_max_hold_line = g_hold_line;
      }
      g_owner = nullptr;
    }
  }
  xSemaphoreGiveRecursive(g_mutex);
}

uint32_t stateLockWaitMaxUs() { return g_wait_max_us; }
uint32_t stateLockHoldMaxUs() { return g_hold_max_us; }
uint32_t stateLockContentionCount() { return g_contention; }
uint32_t stateLockDepth() { return g_depth; }
const char* stateLockMaxHoldFile() {
  return g_max_hold_file != nullptr ? g_max_hold_file : "unknown";
}
uint32_t stateLockMaxHoldLine() { return g_max_hold_line; }

StateGuard::StateGuard(const char* file, int line) {
  if (g_mutex != nullptr) {
    stateLock();
    // records the call site
    if (g_depth == 1) {
      g_hold_file = baseName(file);
      g_hold_line = static_cast<uint32_t>(line);
    }
    locked_ = true;
  }
}

StateGuard::~StateGuard() {
  if (locked_) {
    stateUnlock();
  }
}

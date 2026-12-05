#include "state_lock.h"

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <esp_timer.h>
#include <string.h>

namespace {

// shared lock state and worst-case timing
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

// read the microsecond clock
uint32_t nowUs() {
  return static_cast<uint32_t>(esp_timer_get_time());
}

// keep only the file name for reports
const char* baseName(const char* path) {
  if (path == nullptr) {
    return "unknown";
  }
  const char* slash = strrchr(path, '/');
  return slash != nullptr ? slash + 1 : path;
}

}  

// create the recursive mutex once
void stateLockBegin() {
  if (g_mutex != nullptr) {
    return;
  }

  // recursive so nested guards are safe
  g_mutex = xSemaphoreCreateRecursiveMutex();
}

bool stateLockReady() { return g_mutex != nullptr; }

// take the lock and record the wait
void stateLock() {
  if (g_mutex == nullptr) {
    return;
  }
  // measure how long the take blocks
  const uint32_t start = nowUs();
  if (xSemaphoreTakeRecursive(g_mutex, portMAX_DELAY) != pdTRUE) {
    return;
  }
  const uint32_t waited = nowUs() - start;
  // record the longest wait
  if (waited > g_wait_max_us) {
    g_wait_max_us = waited;
  }
  if (waited > 200) {
    ++g_contention;
  }
  // track the outermost holder and its call site
  if (g_depth == 0) {
    g_owner = xTaskGetCurrentTaskHandle();
    g_hold_start_us = nowUs();
    g_hold_file = nullptr;
    g_hold_line = 0;
  }
  ++g_depth;
}

// release the lock and record the hold time
void stateUnlock() {
  if (g_mutex == nullptr) {
    return;
  }
  if (g_depth > 0) {
    // release one recursion level
    --g_depth;
    // measure a completed outermost hold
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

// lock statistics for the status api
uint32_t stateLockWaitMaxUs() { return g_wait_max_us; }
uint32_t stateLockHoldMaxUs() { return g_hold_max_us; }
uint32_t stateLockContentionCount() { return g_contention; }
uint32_t stateLockDepth() { return g_depth; }
const char* stateLockMaxHoldFile() {
  return g_max_hold_file != nullptr ? g_max_hold_file : "unknown";
}
uint32_t stateLockMaxHoldLine() { return g_max_hold_line; }

// take the lock for this scope
StateGuard::StateGuard(const char* file, int line) {
  if (g_mutex != nullptr) {
    stateLock();
    // record the call site of the outermost hold
    if (g_depth == 1) {
      g_hold_file = baseName(file);
      g_hold_line = static_cast<uint32_t>(line);
    }
    locked_ = true;
  }
}

// release the lock when the scope ends
StateGuard::~StateGuard() {
  if (locked_) {
    stateUnlock();
  }
}

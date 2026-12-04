#include "state_lock.h"

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <esp_timer.h>

namespace {

SemaphoreHandle_t g_mutex = nullptr;
TaskHandle_t g_owner = nullptr;
uint32_t g_depth = 0;
uint32_t g_wait_max_us = 0;
uint32_t g_hold_max_us = 0;
uint32_t g_hold_start_us = 0;
uint32_t g_contention = 0;

uint32_t nowUs() {
  return static_cast<uint32_t>(esp_timer_get_time());
}

}  // namespace

void stateLockBegin() {
  if (g_mutex != nullptr) {
    return;
  }
  // Recursive mutex: FreeRTOS mutexes carry priority inheritance, so a lower
  // priority holder is boosted to the priority of the task waiting on it.
  g_mutex = xSemaphoreCreateRecursiveMutex();
}

bool stateLockReady() { return g_mutex != nullptr; }

void stateLock() {
  if (g_mutex == nullptr) {
    return;
  }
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
  if (g_depth == 0) {
    g_owner = xTaskGetCurrentTaskHandle();
    g_hold_start_us = nowUs();
  }
  ++g_depth;
}

void stateUnlock() {
  if (g_mutex == nullptr) {
    return;
  }
  if (g_depth > 0) {
    --g_depth;
    if (g_depth == 0 && g_owner == xTaskGetCurrentTaskHandle()) {
      const uint32_t held = nowUs() - g_hold_start_us;
      if (held > g_hold_max_us) {
        g_hold_max_us = held;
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

StateGuard::StateGuard() {
  if (g_mutex != nullptr) {
    stateLock();
    locked_ = true;
  }
}

StateGuard::~StateGuard() {
  if (locked_) {
    stateUnlock();
  }
}

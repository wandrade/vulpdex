#pragma once

#include <Arduino.h>

// Shared-state lock. One recursive FreeRTOS mutex with priority inheritance
// protects every cross-task in-RAM structure: reader tags/kinds/count, slots,
// registries, selections, settings, playback state, display inputs and the
// notification ring. The reader task (priority 3), the Arduino loop task
// (priority 2), the Spotify worker (1) and the LED task (1) all take it.
//
// Lock order: TagHandler's state is covered by this same mutex, so a tag
// action may nest playback/slot/notification calls. Nothing in the tree takes
// another lock while holding this one except the FreeRTOS queues and the
// Spotify worker's private mutexes, and those never call back into the
// services.
//
// The lock is never held across a PN532 SPI transaction, an HTTP send, a
// U8g2/I2C draw, or a network request. Store/write methods that persist to NVS
// hold it for a single key or 400-byte slot blob; the measured worst case is
// reported by stateLockMaxHoldUs().
void stateLockBegin();
bool stateLockReady();

void stateLock();
void stateUnlock();

// Diagnostics for /api/version. The wait timer measures how long a task spent
// blocked on the mutex; the hold timer measures the outermost guarded section.
uint32_t stateLockWaitMaxUs();
uint32_t stateLockHoldMaxUs();
uint32_t stateLockContentionCount();
uint32_t stateLockDepth();
// Longest outer guarded section, as the call site's basename and line.
const char* stateLockMaxHoldFile();
uint32_t stateLockMaxHoldLine();

// RAII guard. A null mutex (before stateLockBegin, e.g. static construction)
// is a no-op so initialisation order cannot crash a getter.
class StateGuard {
 public:
  // Call sites pass __FILE__/__LINE__ so /api/version can name the section
  // responsible for the worst measured hold.
  explicit StateGuard(const char* file = nullptr, int line = 0);
  ~StateGuard();

  StateGuard(const StateGuard&) = delete;
  StateGuard& operator=(const StateGuard&) = delete;

 private:
  bool locked_ = false;
};

#pragma once

#include <Arduino.h>

















// shared recursive state lock
void stateLockBegin();
bool stateLockReady();

void stateLock();
void stateUnlock();



uint32_t stateLockWaitMaxUs();
uint32_t stateLockHoldMaxUs();
uint32_t stateLockContentionCount();
uint32_t stateLockDepth();

const char* stateLockMaxHoldFile();
uint32_t stateLockMaxHoldLine();



class StateGuard {
 public:


  // call site for the hold report
  explicit StateGuard(const char* file = nullptr, int line = 0);
  ~StateGuard();

  StateGuard(const StateGuard&) = delete;
  StateGuard& operator=(const StateGuard&) = delete;

 private:
  bool locked_ = false;
};

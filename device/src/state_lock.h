#pragma once

#include <Arduino.h>

















// recursive state lock shared by all services
void stateLockBegin();
bool stateLockReady();

void stateLock();
void stateUnlock();



// lock statistics for the status api
uint32_t stateLockWaitMaxUs();
uint32_t stateLockHoldMaxUs();
uint32_t stateLockContentionCount();
uint32_t stateLockDepth();

const char* stateLockMaxHoldFile();
uint32_t stateLockMaxHoldLine();



// scoped lock guard
class StateGuard {
 public:


  // file and line are used for the slowest hold report
  explicit StateGuard(const char* file = nullptr, int line = 0);
  ~StateGuard();

  StateGuard(const StateGuard&) = delete;
  StateGuard& operator=(const StateGuard&) = delete;

 private:
  bool locked_ = false;
};

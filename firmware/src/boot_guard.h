#pragma once

#include <Arduino.h>

class LogService;

// tracks resets and safe mode
namespace BootGuard {

struct Status {
  uint32_t reset_reason = 0;
  uint32_t boot_count = 0;
  uint32_t crash_count = 0;
  uint32_t abnormal_count = 0;
  uint32_t window_start_boot = 0;
  bool abnormal = false;
  bool safe_mode = false;
};

void begin(LogService& log);
bool safeMode();
const Status& status();
const char* resetReasonName(uint32_t reason);
// clears the crash window
void markHealthy();
// requests safe mode
void requestSafeMode(const char* reason);

}  // namespace BootGuard

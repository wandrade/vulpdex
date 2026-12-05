#pragma once

#include <Arduino.h>

class LogService;

// Persisted reset reason and crash window. Three abnormal resets inside a
// five-boot window force the next boot into safe mode, which brings up Wi-Fi
// and the web UI only instead of bootlooping through the full service stack.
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
// called after the image has proved healthy; clears the crash window
void markHealthy();
// a supervisor-initiated reboot is not an abnormal reset reason, so record it
// explicitly and make the next boot safe mode
void requestSafeMode(const char* reason);

}  // namespace BootGuard

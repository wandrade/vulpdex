#pragma once

#include <Arduino.h>

class LogService;

// Last risky-operation marker for the panic path. Every mark updates a small
// RTC-retained record (survives panic and watchdog resets) and copies the same
// record to NVS at a bounded rate so a power loss cannot erase the evidence.
// The next boot reports the marker and clears it.
namespace CrashBreadcrumb {

struct Marker {
  uint32_t seq = 0;
  bool running = false;
  char operation[28] = {0};
  char task[12] = {0};
  uint32_t free_heap = 0;
  uint32_t largest = 0;
};

void begin(LogService& log);

// record that an operation is about to run; returns the sequence number used
// by clear() so concurrent callers cannot clear each other's marker
uint32_t mark(const char* operation, const char* task);

// record that the marked operation finished cleanly
void clear(uint32_t seq);

// copy the current marker for diagnostics
bool last(Marker& out);

uint32_t writes();
uint32_t skipped();
uint32_t writeFailures();

// scope helper: marks on construction, clears on normal destruction
class Guard {
 public:
  Guard(const char* operation, const char* task);
  ~Guard();
  Guard(const Guard&) = delete;
  Guard& operator=(const Guard&) = delete;

 private:
  uint32_t seq_ = 0;
};

}  // namespace CrashBreadcrumb

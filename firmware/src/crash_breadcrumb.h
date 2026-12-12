#pragma once

#include <Arduino.h>

class LogService;

// panic markers across resets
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

// marks a running operation
uint32_t mark(const char* operation, const char* task);

void clear(uint32_t seq);

bool last(Marker& out);

uint32_t writes();
uint32_t skipped();
uint32_t writeFailures();

// scope marker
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

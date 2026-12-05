#pragma once

#include <Arduino.h>

class LogService;

// Heap floor tracking with a hysteresis band. The main loop samples once a
// second; crossing the floor runs the registered cache eviction callbacks and
// logs once, recovery logs once when the heap climbs back.
namespace MemoryGuard {

void begin(LogService& log);
void loop();

bool low();
uint32_t freeHeap();
uint32_t largestBlock();
uint32_t minFreeHeap();
uint32_t minLargestBlock();
uint32_t lowEntries();
uint32_t pollsDeferred();

// up to four cache eviction hooks owned by the service layer
void registerEviction(void (*callback)(), void* context);
void notePollDeferred();

}  // namespace MemoryGuard

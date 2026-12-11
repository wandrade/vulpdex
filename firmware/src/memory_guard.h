#pragma once

#include <Arduino.h>

class LogService;

// Heap floor tracking with a hysteresis band. The main loop samples once a
// second; crossing the floor runs the registered cache eviction callbacks and
// logs once, recovery logs once when the heap climbs back.
namespace MemoryGuard {

// a hard floor for optional work: below this, defer or drop allocations
constexpr uint32_t kOptionalMinFree = 16384;
// 8 KB rejected the small device-list parse while 28 KB of heap was free and
// only the largest contiguous block was short; 6 KB still protects the big
// allocations without blocking routine API parsing
constexpr uint32_t kOptionalMinLargest = 6144;

void begin(LogService& log);
void loop();

bool low();
// live (uncached) headroom check for allocation gates
bool hasHeadroom(uint32_t min_free = kOptionalMinFree,
                 uint32_t min_largest = kOptionalMinLargest);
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

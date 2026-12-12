#pragma once

#include <Arduino.h>

class LogService;

// tracks heap pressure
namespace MemoryGuard {

// floor for optional work
constexpr uint32_t kOptionalMinFree = 16384;
// contiguous block floor
constexpr uint32_t kOptionalMinLargest = 6144;

void begin(LogService& log);
void loop();

bool low();
// checks live headroom
bool hasHeadroom(uint32_t min_free = kOptionalMinFree,
                 uint32_t min_largest = kOptionalMinLargest);
uint32_t freeHeap();
uint32_t largestBlock();
uint32_t minFreeHeap();
uint32_t minLargestBlock();
uint32_t lowEntries();
uint32_t pollsDeferred();

// eviction hooks
void registerEviction(void (*callback)(), void* context);
void notePollDeferred();

}  // namespace MemoryGuard

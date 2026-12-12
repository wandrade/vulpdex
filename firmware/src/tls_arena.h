#pragma once

#include <stddef.h>
#include <stdint.h>

class LogService;

// static tls allocator
namespace TlsArena {

// arena size
constexpr size_t kBytes = 65 * 1024;

// initializes the arena
void begin(LogService& log);

bool ready();
bool registered();

// allocator statistics
size_t size();
size_t used();        // bytes in use
size_t highWater();   // peak bytes
size_t largestFree(); // largest free block
uint32_t allocations();
uint32_t frees();
uint32_t failures();

// logs one boot summary
void logSummaryOnce();

}  // namespace TlsArena

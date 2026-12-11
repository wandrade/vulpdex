#pragma once

#include <stddef.h>
#include <stdint.h>

class LogService;

// Fixed, 8-byte-aligned memory arena for every mbedTLS allocation. TLS never
// competes with the general heap, so a fragmented heap cannot block a Spotify
// handshake. If the arena cannot satisfy a request the allocator returns null
// and mbedTLS fails cleanly instead of borrowing from the heap.
namespace TlsArena {

// 80 KB static reserve. Measured TLS peak is well below this; the arena holds
// the in/out record buffers, handshake state and the parsed pinned roots.
// both TLS contexts resident, an open API socket and handshake scratch
constexpr size_t kBytes = 65 * 1024;

// Initialise the arena and install it as the mbedTLS allocator. Call once,
// early in setup, before any TLS client is used.
void begin(LogService& log);

bool ready();
bool registered();

// Allocator statistics (cheap, lock-free reads of 32-bit aligned counters).
size_t size();
size_t used();        // bytes currently held by allocated blocks, headers included
size_t highWater();   // peak bytes ever held by allocated blocks
size_t largestFree(); // largest single free block right now
uint32_t allocations();
uint32_t frees();
uint32_t failures();

// Log one boot summary the first time it is called after at least one arena
// allocation. The allocator itself never logs or allocates.
void logSummaryOnce();

}  // namespace TlsArena

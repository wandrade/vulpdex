#include "tls_arena.h"

#include <Arduino.h>
#include <mbedtls/platform.h>
#include <stdlib.h>
#include <string.h>

#include <freertos/FreeRTOS.h>

#include "log.h"

// first-fit tls allocator
namespace {

constexpr size_t kAlign = 8;
constexpr size_t kHeaderBytes = 8;
constexpr uint32_t kFreeFlag = 1u;
constexpr size_t kMinPayload = kAlign;

// keeps payloads aligned
struct Block {
  uint32_t size;   // total block bytes
  uint32_t flags;  // free flag
};
static_assert(sizeof(Block) == kHeaderBytes, "TLS arena header must be 8 B");

alignas(kAlign) uint8_t g_arena[TlsArena::kBytes];
portMUX_TYPE g_lock = portMUX_INITIALIZER_UNLOCKED;

bool g_ready = false;
bool g_registered = false;
bool g_summary_logged = false;
size_t g_used = 0;
size_t g_high_water = 0;
uint32_t g_allocations = 0;
uint32_t g_frees = 0;
uint32_t g_failures = 0;

inline uintptr_t arenaBegin() {
  return reinterpret_cast<uintptr_t>(g_arena);
}
inline uintptr_t arenaEnd() {
  return arenaBegin() + sizeof(g_arena);
}
inline Block* firstBlock() {
  return reinterpret_cast<Block*>(g_arena);
}
inline size_t alignUp(size_t value) {
  return (value + (kAlign - 1)) & ~(kAlign - 1);
}
inline bool blockInBounds(const Block* block) {
  const uintptr_t at = reinterpret_cast<uintptr_t>(block);
  return at >= arenaBegin() && at + kHeaderBytes <= arenaEnd() &&
         (at - arenaBegin()) % kAlign == 0;
}
inline bool validBlockSize(const Block* block, uintptr_t limit) {
  const uintptr_t at = reinterpret_cast<uintptr_t>(block);
  return block->size >= kHeaderBytes && block->size <= limit - at;
}

void initLocked() {
  Block* block = firstBlock();
  block->size = sizeof(g_arena);
  block->flags = kFreeFlag;
  g_used = 0;
}

// allocates from the arena
void* arenaCalloc(size_t count, size_t size) {
  if (count != 0 && size > SIZE_MAX / count) {
    portENTER_CRITICAL(&g_lock);
    ++g_failures;
    portEXIT_CRITICAL(&g_lock);
    return nullptr;
  }
  size_t payload = alignUp(count * size);
  if (payload < kMinPayload) {
    payload = kMinPayload;
  }
  const size_t need = payload + kHeaderBytes;

  void* result = nullptr;
  portENTER_CRITICAL(&g_lock);
  if (!g_ready) {
    initLocked();
    g_ready = true;
  }
  Block* block = firstBlock();
  const uintptr_t end = arenaEnd();
  while (reinterpret_cast<uintptr_t>(block) < end) {
    if (!validBlockSize(block, end)) {
      break;
    }
    if ((block->flags & kFreeFlag) != 0 && block->size >= need) {
      // splits a free block
      if (block->size - need >= kHeaderBytes + kMinPayload) {
        Block* rest = reinterpret_cast<Block*>(
            reinterpret_cast<uint8_t*>(block) + need);
        rest->size = block->size - need;
        rest->flags = kFreeFlag;
        block->size = need;
      }
      block->flags = 0;
      g_used += block->size;
      if (g_used > g_high_water) {
        g_high_water = g_used;
      }
      ++g_allocations;
      result = reinterpret_cast<uint8_t*>(block) + kHeaderBytes;
      break;
    }
    block = reinterpret_cast<Block*>(
        reinterpret_cast<uint8_t*>(block) + block->size);
  }
  if (result == nullptr) {
    ++g_failures;
  }
  portEXIT_CRITICAL(&g_lock);

  if (result != nullptr) {
    // zeros the payload
    memset(result, 0, payload);
  }
  return result;
}

// frees an arena block
void arenaFree(void* ptr) {
  if (ptr == nullptr) {
    return;
  }
  const uintptr_t address = reinterpret_cast<uintptr_t>(ptr);
  if (address < arenaBegin() || address >= arenaEnd()) {
    ::free(ptr);
    return;
  }
  portENTER_CRITICAL(&g_lock);
  Block* block = reinterpret_cast<Block*>(
      reinterpret_cast<uint8_t*>(ptr) - kHeaderBytes);
  const uintptr_t end = arenaEnd();
  if (!blockInBounds(block) || !validBlockSize(block, end) ||
      ((block->flags & kFreeFlag) == 0 && block->size < kHeaderBytes)) {
    portEXIT_CRITICAL(&g_lock);
    return;
  }
  if ((block->flags & kFreeFlag) == 0) {
    block->flags |= kFreeFlag;
    g_used -= block->size;
    ++g_frees;
  }
  // coalesces free blocks
  Block* cursor = firstBlock();
  while (reinterpret_cast<uintptr_t>(cursor) < end) {
    if (!validBlockSize(cursor, end)) {
      break;
    }
    Block* next = reinterpret_cast<Block*>(
        reinterpret_cast<uint8_t*>(cursor) + cursor->size);
    if (reinterpret_cast<uintptr_t>(next) >= end) {
      break;
    }
    if (!validBlockSize(next, end)) {
      break;
    }
    if ((cursor->flags & kFreeFlag) != 0 &&
        (next->flags & kFreeFlag) != 0) {
      cursor->size += next->size;
      continue;  // absorbs another free block
    }
    cursor = next;
  }
  portEXIT_CRITICAL(&g_lock);
}

}  // namespace

namespace TlsArena {

void begin(LogService& log) {
  portENTER_CRITICAL(&g_lock);
  if (!g_ready) {
    initLocked();
    g_ready = true;
  }
  portEXIT_CRITICAL(&g_lock);

  if (!g_registered) {
    const int rc = mbedtls_platform_set_calloc_free(arenaCalloc, arenaFree);
    g_registered = (rc == 0);
    if (g_registered) {
      log.info("TLSA", "TLS arena ready: %lu B static, mbedTLS allocator bound",
               static_cast<unsigned long>(sizeof(g_arena)));
    } else {
      log.error("TLSA", "cannot bind TLS arena to mbedTLS (rc=%d)", rc);
    }
  }
}

bool ready() { return g_ready; }
bool registered() { return g_registered; }

size_t size() { return sizeof(g_arena); }
size_t used() { return g_used; }
size_t highWater() { return g_high_water; }

size_t largestFree() {
  size_t largest = 0;
  portENTER_CRITICAL(&g_lock);
  Block* block = firstBlock();
  const uintptr_t end = arenaEnd();
  while (reinterpret_cast<uintptr_t>(block) < end) {
    if (!validBlockSize(block, end)) {
      break;
    }
    if ((block->flags & kFreeFlag) != 0 &&
        block->size > largest) {
      largest = block->size;
    }
    block = reinterpret_cast<Block*>(
        reinterpret_cast<uint8_t*>(block) + block->size);
  }
  portEXIT_CRITICAL(&g_lock);
  return largest;
}

uint32_t allocations() { return g_allocations; }
uint32_t frees() { return g_frees; }
uint32_t failures() { return g_failures; }

void logSummaryOnce() {
  if (g_summary_logged || g_allocations == 0) {
    return;
  }
  g_summary_logged = true;
  Log.info("TLSA",
           "arena boot summary: size=%lu used=%lu high_water=%lu allocs=%lu "
           "frees=%lu failures=%lu",
           static_cast<unsigned long>(sizeof(g_arena)),
           static_cast<unsigned long>(g_used),
           static_cast<unsigned long>(g_high_water),
           static_cast<unsigned long>(g_allocations),
           static_cast<unsigned long>(g_frees),
           static_cast<unsigned long>(g_failures));
  if (g_failures > 0) {
    Log.warn("TLSA",
             "TLS arena refused %lu allocation request(s); mbedTLS failed "
             "cleanly instead of using the heap",
             static_cast<unsigned long>(g_failures));
  }
}

}  // namespace TlsArena

#pragma once

#include <Arduino.h>
#include <stddef.h>

class LogService;

// nvs diagnostics and fault hooks
namespace NvsGuard {

void begin(LogService& log);

// arms write failures
void armWriteFailure(uint32_t count);
uint32_t armedWriteFailures();
// consumes a write failure
bool takeWriteFailure();
// checks the write gate
bool allowWrite(LogService& log, const char* ns, const char* key);
void logWriteFailure(LogService& log, const char* ns, const char* key,
                     size_t requested, size_t written);
void logOpenFailure(LogService& log, const char* ns, bool opened);
bool partitionFull();
uint32_t freeEntries();
uint32_t usedEntries();
uint32_t totalEntries();
uint32_t namespaceCount();

// logs a corrupt record
void logCorruptRecord(LogService& log, const char* ns, const char* key,
                      const uint8_t* data, size_t len);
// logs a namespace backup
void logNamespaceBackup(LogService& log, const char* ns);

}  // namespace NvsGuard

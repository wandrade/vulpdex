#pragma once

#include <Arduino.h>
#include <stddef.h>

class LogService;

// NVS diagnostics, explicit failure logging and a bounded write-failure
// injection hook used by the hardening fault tests.
namespace NvsGuard {

// read the default NVS partition statistics once at boot
void begin(LogService& log);

// arm the next N write attempts to fail without touching flash
void armWriteFailure(uint32_t count);
uint32_t armedWriteFailures();
// true once while an armed failure is available; consumes one armed slot
bool takeWriteFailure();
// central write gate: consumes an armed failure and logs it
bool allowWrite(LogService& log, const char* ns, const char* key);
// report a failed Preferences write with partition statistics
void logWriteFailure(LogService& log, const char* ns, const char* key,
                     size_t requested, size_t written);
// report a failed namespace open and its NVS error
void logOpenFailure(LogService& log, const char* ns, bool opened);
// true when the partition is nearly full
bool partitionFull();
uint32_t freeEntries();
uint32_t usedEntries();
uint32_t totalEntries();
uint32_t namespaceCount();

// log a bounded hex backup of a record that failed validation
void logCorruptRecord(LogService& log, const char* ns, const char* key,
                      const uint8_t* data, size_t len);
// log a compact key/type backup of a whole namespace
void logNamespaceBackup(LogService& log, const char* ns);

}  // namespace NvsGuard

#pragma once

#include <Arduino.h>
#include <Preferences.h>

#include <vector>

#include "json_util.h"

class LogService;
class NotificationService;



// cartridge slot record
struct SlotRecord {
  // rfid uid buffer
  char rfid[32] = "";
  // cartridge display name
  char name[24] = "";
  // spotify playlist uri
  char playlist[96] = "";
};

// index in the slot table
struct UidIndex {
  // uid length or sentinel
  uint8_t len = 0;
  uint8_t bytes[10] = {};
};

// legacy slot record
struct __attribute__((packed)) SlotBlobV1 {
  uint32_t magic;
  uint8_t version;
  char rfid[65];
  char name[65];
  char playlist[256];
};

// current slot record
struct __attribute__((packed)) SlotBlobV2 {
  uint32_t magic;
  uint8_t version;
  uint8_t uid_len;  // uid length or sentinel
  uint8_t uid[10];
  char name[24];
  char playlist[96];
};

struct SlotFieldResult {
  int slot = 0;
  int field = 0;
  String value;
  String reason;
};




class SlotStore {
 public:
  static constexpr int kCount = 42;
  static constexpr int kRfid = 0;
  static constexpr int kName = 1;
  static constexpr int kPlaylist = 2;

  // loads the slot table
  void begin(LogService& log, NotificationService& notifications);
  void loop();



  SlotRecord at(int index) const;
  int count() const { return kCount; }
  bool slotEmpty(int index) const;

  bool findByUid(const String& uid, int& index) const;
  // verifies uid against nvs
  bool findByStoredUid(const String& uid, int& index);
  int freeRfidSlot() const;
  int usedRfidCount() const;
  bool bootWindow() const { return millis() < kBootWriteWindowMs; }



  void noteTagRead();
  void scheduleRepack();
  void runRepack();
  bool repackPending() const { return repack_due_ != 0; }
  uint32_t repackCount() const { return repack_count_; }
  uint32_t lastRepackDelayMs() const { return last_repack_delay_ms_; }


  uint32_t revision() const { return revision_; }

  uint32_t tagReadHoldMs() const;

  uint32_t repackDueMs() const;


  String tableJson() const;
  bool putSlots(const JsonValue* slotsObject, std::vector<SlotFieldResult>& applied,
                std::vector<SlotFieldResult>& rejected, String& error);
  bool removeSlot(int slot, bool& ok, String& message);
  bool moveSlot(int from, int to, bool& ok, String& message);



  bool replaceAll(const std::vector<SlotRecord>& records);



  bool addTagToFreeSlot(const String& uid, int& slot);
  bool readRfid(int slot, String& out) const;




  // validation path for tests
  bool simulateIncomingWrite(int slot, int field, const String& value,
                             String& reason);


  // writes without guards
  bool setRawField(int slot, int field, const String& value);

  // injects a test journal
  bool debugInjectTornJournal(bool complete);
  void debugClearJournal();
  // corrupts a test record
  bool debugCorruptRecord(int index);


  static bool normalizePlaylist(const String& input, String& canonical,
                                String& reason);
  static bool isCommandValue(const String& value);

 private:
  static constexpr uint32_t kBootWriteWindowMs = 5000;
  static constexpr uint32_t kRepackDebounceMs = 500;
  static constexpr uint32_t kRepackCheckMs = 50;
  static constexpr uint32_t kTagReadHoldMs = 1500;
  static constexpr uint32_t kRepairDelayMs = 50;

  void load();
  bool readRecord(int index, SlotRecord& out) const;
  bool readSlotBlob(int index, SlotBlobV2& blob, UidIndex& uid) const;
  bool readStagedBlob(int index, SlotBlobV2& blob, UidIndex& uid) const;
  // writes one record
  bool persistPrimary(int index, const SlotRecord& record,
                      const UidIndex* uid_fallback);
  bool persistField(int index, int field);
  bool persistSlot(int index);
  bool stageRecord(int index, const SlotRecord& record,
                   const UidIndex* uid_fallback);
  // commits staged records
  bool persistRecords(const int* indices, int count);
  bool applyBlobToPrimary(int index, const SlotBlobV2& blob,
                          const UidIndex& uid, bool guarded);
  bool recoverJournal();
  void clearJournal();
  void setField(SlotRecord& record, int field, const String& value) const;
  String fieldKey(int index, int field) const;
  void canonicaliseAll();
  void repairPending();
  void warnOnce(int index, int field, const char* what);
  void warnUidParse(int index, const SlotRecord& record);

  void setUidIndex(int index, const UidIndex& uid);
  bool cacheLookup(int index, SlotRecord& out) const;
  void cacheStore(int index, const SlotRecord& record) const;
  void invalidateCache(int index) const;

  LogService* log_ = nullptr;
  NotificationService* notifications_ = nullptr;
  mutable Preferences prefs_;
  bool nvs_open_ = false;
  bool ready_ = false;
  bool internal_ = false;
  bool packing_ = false;
  // legacy fallback flag
  bool legacy_fallback_ = false;

  UidIndex uid_index_[kCount];
  int used_rfid_count_ = 0;

  // reader cache
  mutable SlotRecord cached_[2];
  mutable int cached_slot_[2] = {-1, -1};
  mutable uint8_t cached_next_ = 0;

  uint32_t repack_due_ = 0;
  uint32_t tag_read_until_ = 0;
  uint32_t last_repack_check_ = 0;
  uint32_t repack_count_ = 0;
  uint32_t last_schedule_ms_ = 0;
  uint32_t last_repack_delay_ms_ = 0;
  uint32_t revision_ = 0;

  uint32_t warn_rfid_mask_ = 0;
  uint32_t warn_name_mask_ = 0;
  uint32_t warn_playlist_mask_ = 0;

  // pending repairs
  struct Repair {
    bool active = false;
    int slot = 0;
    int field = 0;
    uint32_t due = 0;
  };
  Repair repairs_[8];
};

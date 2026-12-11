#pragma once

#include <Arduino.h>
#include <Preferences.h>

#include <vector>

#include "json_util.h"

class LogService;
class NotificationService;



// one cartridge slot as handed to callers. The record is no longer kept in
// RAM for every slot: it is materialised from its nvs blob on demand. rfid
// stays text at the http, log and export edges.
struct SlotRecord {
  // PN532 UIDs are 4, 7, 8 or at most 10 bytes. As colon-separated hex a
  // 10-byte UID is 29 characters plus the terminator, so 32 covers every tag.
  char rfid[32] = "";
  // 24 bytes is enough for a cartridge display name
  char name[24] = "";
  // ordinary Spotify playlist URIs are 41-60 chars; 96 keeps the long form
  char playlist[96] = "";
};

// binary uid lookup entry. Position in the table is the slot index.
struct UidIndex {
  // 0 = empty, 1..10 = valid bytes, 0xFF = non-empty text that is not hex
  uint8_t len = 0;
  uint8_t bytes[10] = {};
};

// legacy on-flash record (v1): text uid, oversized name/playlist. Kept only
// so a device upgrading from the text format can be migrated in place.
struct __attribute__((packed)) SlotBlobV1 {
  uint32_t magic;
  uint8_t version;  // 1
  char rfid[65];
  char name[65];
  char playlist[256];
};

// current on-flash record (v2): binary uid, sizes matching SlotRecord
struct __attribute__((packed)) SlotBlobV2 {
  uint32_t magic;
  uint8_t version;     // 2
  uint8_t uid_len;     // 0 = empty, 1..10 = bytes, 0xFF = unparseable text
  uint8_t uid[10];
  char name[24];
  char playlist[96];
};

// outcome of one field write
struct SlotFieldResult {
  int slot = 0;
  int field = 0;
  String value;
  String reason;
};




// the 42-cartridge slot table
class SlotStore {
 public:
  // fixed table size and field ids
  static constexpr int kCount = 42;
  static constexpr int kRfid = 0;
  static constexpr int kName = 1;
  static constexpr int kPlaylist = 2;

  // wire up services and load the table
  void begin(LogService& log, NotificationService& notifications);
  void loop();



  // read slots and search by rfid
  SlotRecord at(int index) const;
  int count() const { return kCount; }
  bool slotEmpty(int index) const;

  bool findByUid(const String& uid, int& index) const;
  // verify a uid against the stored (nvs) slot records
  bool findByStoredUid(const String& uid, int& index);
  int freeRfidSlot() const;
  int usedRfidCount() const;
  bool bootWindow() const { return millis() < kBootWriteWindowMs; }



  // delayed re-pack control and status
  void noteTagRead();
  void scheduleRepack();
  void runRepack();
  bool repackPending() const { return repack_due_ != 0; }
  uint32_t repackCount() const { return repack_count_; }
  uint32_t lastRepackDelayMs() const { return last_repack_delay_ms_; }


  // change counter
  uint32_t revision() const { return revision_; }

  // remaining hold and delay in milliseconds
  uint32_t tagReadHoldMs() const;

  uint32_t repackDueMs() const;


  // json export and bulk changes
  String tableJson() const;
  bool putSlots(const JsonValue* slotsObject, std::vector<SlotFieldResult>& applied,
                std::vector<SlotFieldResult>& rejected, String& error);
  bool removeSlot(int slot, bool& ok, String& message);
  bool moveSlot(int from, int to, bool& ok, String& message);



  bool replaceAll(const std::vector<SlotRecord>& records);



  // tag registration helpers
  bool addTagToFreeSlot(const String& uid, int& slot);
  bool readRfid(int slot, String& out) const;




  // validation path used by tests
  bool simulateIncomingWrite(int slot, int field, const String& value,
                             String& reason);


  // bypass the guards for a raw write
  bool setRawField(int slot, int field, const String& value);

  // fault test: commit a journal for slots 1-2. complete stages valid copies
  // first, torn commits with the staged copies missing.
  bool debugInjectTornJournal(bool complete);
  void debugClearJournal();
  // fault test: replace one blob with bytes that fail validation
  bool debugCorruptRecord(int index);


  // playlist validation
  static bool normalizePlaylist(const String& input, String& canonical,
                                String& reason);
  static bool isCommandValue(const String& value);

 private:
  // timings
  static constexpr uint32_t kBootWriteWindowMs = 5000;
  static constexpr uint32_t kRepackDebounceMs = 500;
  static constexpr uint32_t kRepackCheckMs = 50;
  static constexpr uint32_t kTagReadHoldMs = 1500;
  static constexpr uint32_t kRepairDelayMs = 50;

  // internal record and nvs helpers
  void load();
  // read a slot as a full record, from the two-record cache or its nvs blob
  bool readRecord(int index, SlotRecord& out) const;
  bool readSlotBlob(int index, SlotBlobV2& blob, UidIndex& uid) const;
  bool readStagedBlob(int index, SlotBlobV2& blob, UidIndex& uid) const;
  // write one record to its primary key (removes the key when it is empty)
  bool persistPrimary(int index, const SlotRecord& record,
                      const UidIndex* uid_fallback);
  bool persistField(int index, int field);
  bool persistSlot(int index);
  // stage one record under its journal key, then commit a batch of them
  bool stageRecord(int index, const SlotRecord& record,
                   const UidIndex* uid_fallback);
  // journaled multi-slot write: staged copies must already be in place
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

  // uid index and cache bookkeeping
  void setUidIndex(int index, const UidIndex& uid);
  bool cacheLookup(int index, SlotRecord& out) const;
  void cacheStore(int index, const SlotRecord& record) const;
  void invalidateCache(int index) const;

  // services and runtime state
  LogService* log_ = nullptr;
  NotificationService* notifications_ = nullptr;
  // Preferences reads are non-const, so const accessors need a mutable handle
  mutable Preferences prefs_;
  bool nvs_open_ = false;
  bool ready_ = false;
  bool internal_ = false;
  bool packing_ = false;
  // true when a legacy per-field record could not be rewritten as a blob
  bool legacy_fallback_ = false;

  // per-slot binary uid lookup; position is the slot index, len 0 is empty
  UidIndex uid_index_[kCount];
  int used_rfid_count_ = 0;

  // the last two cartridge records read by the tag reader, held as text
  mutable SlotRecord cached_[2];
  mutable int cached_slot_[2] = {-1, -1};
  mutable uint8_t cached_next_ = 0;

  // re-pack and revision state
  uint32_t repack_due_ = 0;
  uint32_t tag_read_until_ = 0;
  uint32_t last_repack_check_ = 0;
  uint32_t repack_count_ = 0;
  uint32_t last_schedule_ms_ = 0;
  uint32_t last_repack_delay_ms_ = 0;
  uint32_t revision_ = 0;

  // one warning mask per field
  uint32_t warn_rfid_mask_ = 0;
  uint32_t warn_name_mask_ = 0;
  uint32_t warn_playlist_mask_ = 0;

  // pending repairs after a rejected write
  struct Repair {
    bool active = false;
    int slot = 0;
    int field = 0;
    uint32_t due = 0;
  };
  Repair repairs_[8];
};

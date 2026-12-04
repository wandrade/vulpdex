#pragma once

#include <Arduino.h>
#include <Preferences.h>

#include <vector>

#include "json_util.h"

class LogService;
class NotificationService;

// Plan 1.3 / features 11-24. Each slot holds the three fields exactly at the
// plan's field sizes; the 255-byte playlist makes a slot record ~386 bytes.
struct SlotRecord {
  char rfid[65] = "";
  char name[65] = "";
  char playlist[256] = "";
};

struct SlotFieldResult {
  int slot = 0;       // 1-based
  int field = 0;      // 0 rfid, 1 name, 2 playlist
  String value;
  String reason;
};

// Cartridge store: 32 slots, normalisation, write guards, class ordering,
// swap-based re-pack, remove and move. Persistence lives in its own NVS
// namespace ("slots") so a network factory reset cannot touch it.
class SlotStore {
 public:
  static constexpr int kCount = 32;
  static constexpr int kRfid = 0;
  static constexpr int kName = 1;
  static constexpr int kPlaylist = 2;

  void begin(LogService& log, NotificationService& notifications);
  void loop();

  // Value snapshot: the reader task may add a tag while the display or a web
  // handler iterates the table.
  SlotRecord at(int index) const;
  int count() const { return kCount; }
  bool slotEmpty(int index) const;

  bool findByUid(const String& uid, int& index) const;
  String playlistForUid(const String& uid, bool& found) const;
  int freeRfidSlot() const;  // lowest slot with an empty RFID, -1 when full
  int usedRfidCount() const;
  bool bootWindow() const { return millis() < kBootWriteWindowMs; }

  // Re-pack scheduling. noteTagRead renews the 1500 ms hold-off; any external
  // field write calls scheduleRepack after the 500 ms debounce.
  void noteTagRead();
  void scheduleRepack();
  void runRepack();
  bool repackPending() const { return repack_due_ != 0; }
  uint32_t repackCount() const { return repack_count_; }
  uint32_t lastRepackDelayMs() const { return last_repack_delay_ms_; }
  // Monotonic change counter bumped by every persisted field write. The MQTT
  // bridge uses it as the table change hook (no REST polling).
  uint32_t revision() const { return revision_; }
  // Remaining hold-off from the most recent tag read, in milliseconds.
  uint32_t tagReadHoldMs() const;
  // Time until the debounced re-pack fires, or 0 when none is scheduled.
  uint32_t repackDueMs() const;

  // REST table and mutations.
  String tableJson() const;
  bool putSlots(const JsonValue* slotsObject, std::vector<SlotFieldResult>& applied,
                std::vector<SlotFieldResult>& rejected, String& error);
  bool removeSlot(int slot, bool& ok, String& message);
  bool moveSlot(int from, int to, bool& ok, String& message);
  // Import path: replace all 32 records, including clearing entries. The
  // caller has already validated the complete document; this method only
  // writes, so a rejected document never reaches it.
  bool replaceAll(const std::vector<SlotRecord>& records);

  // Internal add used by the unknown-tag path. Writes only the RFID field and
  // never touches the name or playlist.
  bool addTagToFreeSlot(const String& uid, int& slot);
  bool readRfid(int slot, String& out) const;

  // Test hook: behaves like an incoming entity write, including the 5 s boot
  // window, the overwrite/clear guards, the 50 ms repair from cache and the
  // one-warning-per-boot-per-field suppression. Returns false when refused.
  bool simulateIncomingWrite(int slot, int field, const String& value,
                             String& reason);
  // Test hook: write a field to RAM and NVS without normalisation or guards,
  // so the boot cache-rebuild canonicalisation can be exercised.
  bool setRawField(int slot, int field, const String& value);

  // Normalisation exposed for tests and the REST validator.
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
  void persistSlot(int index);
  void persistField(int index, int field);
  void setField(int index, int field, const String& value);
  String fieldKey(int index, int field) const;
  void canonicaliseAll();
  void repairPending();
  void warnOnce(int index, int field, const char* what);
  int fieldIndexForKind(int kind) const { return kind; }

  LogService* log_ = nullptr;
  NotificationService* notifications_ = nullptr;
  Preferences prefs_;
  bool nvs_open_ = false;
  bool ready_ = false;
  bool internal_ = false;
  bool packing_ = false;

  SlotRecord slots_[kCount];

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

  struct Repair {
    bool active = false;
    int slot = 0;
    int field = 0;
    uint32_t due = 0;
  };
  Repair repairs_[8];
};

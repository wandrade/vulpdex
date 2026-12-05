#pragma once

#include <Arduino.h>
#include <Preferences.h>

#include <vector>

#include "json_util.h"

class LogService;
class NotificationService;



struct SlotRecord {
  char rfid[65] = "";
  char name[65] = "";
  char playlist[256] = "";
};

struct SlotFieldResult {
  int slot = 0;       
  int field = 0;      
  String value;
  String reason;
};




class SlotStore {
 public:
  static constexpr int kCount = 32;
  static constexpr int kRfid = 0;
  static constexpr int kName = 1;
  static constexpr int kPlaylist = 2;

  void begin(LogService& log, NotificationService& notifications);
  void loop();

  
  
  SlotRecord at(int index) const;
  int count() const { return kCount; }
  bool slotEmpty(int index) const;

  bool findByUid(const String& uid, int& index) const;
  String playlistForUid(const String& uid, bool& found) const;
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

  
  
  
  bool simulateIncomingWrite(int slot, int field, const String& value,
                             String& reason);
  
  
  bool setRawField(int slot, int field, const String& value);

  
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

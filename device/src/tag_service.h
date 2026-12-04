#pragma once

#include <Arduino.h>

class LedService;
class LogService;
class NotificationService;
class ReaderService;
class SlotStore;

// Plan feature 22/23: an unknown tag is written to the lowest slot with an
// empty RFID, verified after 400 ms, and never starts playback. A read of the
// same tag that started the current mapping does not restart it. Rejection
// happens only when all 32 RFID fields are non-empty.
class TagService {
 public:
  void begin(LogService& log, ReaderService& reader, SlotStore& slots,
             NotificationService& notifications);

  // Phase 6 seam: a rejected unknown tag flashes red while it stays.
  void setLedService(LedService* led) { led_ = led; }

  void loop();

  // Reader sighting callback (a tag newly entered the published set).
  void onSighted(const String& uid);

  uint32_t adds() const { return adds_; }
  uint32_t rejects() const { return rejects_; }
  uint32_t verifiesFailed() const { return verify_failed_; }
  const String& rejectTag() const { return reject_tag_; }
  uint32_t rejectUntil() const { return reject_until_; }
  bool pendingVerify() const;

 private:
  struct Pending {
    bool active = false;
    String uid;
    int slot = 0;
    uint32_t due = 0;
  };

  LogService* log_ = nullptr;
  ReaderService* reader_ = nullptr;
  SlotStore* slots_ = nullptr;
  NotificationService* notifications_ = nullptr;
  LedService* led_ = nullptr;

  String last_started_tag_;
  Pending pending_[2];
  String reject_tag_;
  String led_reject_tag_;
  uint32_t reject_until_ = 0;
  uint32_t adds_ = 0;
  uint32_t rejects_ = 0;
  uint32_t verify_failed_ = 0;
};

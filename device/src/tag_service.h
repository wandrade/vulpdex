#pragma once

#include <Arduino.h>

class LedService;
class LogService;
class NotificationService;
class ReaderService;
class SlotStore;





// add unknown tags and verify the write
class TagService {
 public:
  // wire up the services
  void begin(LogService& log, ReaderService& reader, SlotStore& slots,
             NotificationService& notifications);

  
  // attach the led feedback
  void setLedService(LedService* led) { led_ = led; }

  // run pending readback checks
  void loop();

  
  // handle a newly sighted tag
  void onSighted(const String& uid);

  // activity counters
  uint32_t adds() const { return adds_; }
  uint32_t rejects() const { return rejects_; }
  uint32_t verifiesFailed() const { return verify_failed_; }
  String rejectTag() const;
  uint32_t rejectUntil() const { return reject_until_; }
  bool pendingVerify() const;

 private:
  // a write waiting for readback
  struct Pending {
    bool active = false;
    String uid;
    int slot = 0;
    uint32_t due = 0;
  };

  // service references
  LogService* log_ = nullptr;
  ReaderService* reader_ = nullptr;
  SlotStore* slots_ = nullptr;
  NotificationService* notifications_ = nullptr;
  LedService* led_ = nullptr;

  // tag state and counters
  bool startup_done_ = false;
  String last_started_tag_;
  Pending pending_[2];
  String reject_tag_;
  String led_reject_tag_;
  uint32_t reject_until_ = 0;
  uint32_t adds_ = 0;
  uint32_t rejects_ = 0;
  uint32_t verify_failed_ = 0;
};

#include "tag_service.h"

#include "counter_store.h"
#include "led.h"
#include "log.h"
#include "state_lock.h"
#include "notification.h"
#include "reader.h"
#include "slots.h"

namespace {
// wait this long before reading the tag back
constexpr uint32_t kVerifyDelayMs = 400;
}

// wire up the services
void TagService::begin(LogService& log, ReaderService& reader, SlotStore& slots,
                       NotificationService& notifications) {
  log_ = &log;
  reader_ = &reader;
  slots_ = &slots;
  notifications_ = &notifications;
}

// read the rejected tag
String TagService::rejectTag() const {
  StateGuard guard(__FILE__, __LINE__);
  return reject_tag_;
}

// true while a readback is pending
bool TagService::pendingVerify() const {
  StateGuard guard(__FILE__, __LINE__);
  for (const Pending& pending : pending_) {
    if (pending.active) {
      return true;
    }
  }
  return false;
}

// run pending readback checks
void TagService::loop() {
  StateGuard guard(__FILE__, __LINE__);
  
  // forget the last tag once it leaves
  if (last_started_tag_.length() > 0 &&
      !reader_->isPresent(last_started_tag_)) {
    last_started_tag_ = "";
  }

  
  
  // clear led feedback when the rejected tag leaves
  if (led_reject_tag_.length() > 0 &&
      !reader_->isPresent(led_reject_tag_)) {
    led_reject_tag_ = "";
    if (led_ != nullptr) {
      led_->clearTagFeedback();
    }
  }

  // process due readbacks
  uint32_t now = millis();
  for (Pending& pending : pending_) {
    if (!pending.active || now < pending.due) {
      continue;
    }
    pending.active = false;
    // read the slot back and compare
    String readback;
    bool known = slots_->readRfid(pending.slot, readback);
    // accept and announce the verified tag
    if (known && readback == pending.uid) {
      ++adds_;
      Counters.inc("adds");
      notifications_->emit("add.new_cartridge", pending.uid.c_str(),
                           pending.slot);
      log_->info("TAGS", "verified tag %s in slot %02d after %lu ms",
                 pending.uid.c_str(), pending.slot,
                 static_cast<unsigned long>(kVerifyDelayMs));
    } else {
      // reject a mismatched readback
      ++verify_failed_;
      ++rejects_;
      Counters.inc("rejects");
      notifications_->emit("add.not_added", pending.slot, readback.c_str(),
                           pending.uid.c_str());
      log_->warn("TAGS", "readback mismatch for tag %s in slot %02d: got '%s'",
                 pending.uid.c_str(), pending.slot, readback.c_str());
    }
  }
}

// add a newly sighted tag to a free slot
void TagService::onSighted(const String& uid) {
  StateGuard guard(__FILE__, __LINE__);
  // ignore empty uids
  if (uid.length() == 0) {
    return;
  }
  
  // suppress repeat reads of the same tag
  if (uid == last_started_tag_) {
    log_->debug("TAGS", "duplicate read of %s suppressed", uid.c_str());
    return;
  }

  // tags already in a slot need no action
  int existing = -1;
  if (slots_->findByUid(uid, existing)) {
    
    return;
  }

  // ask the slot store for a free slot
  int slot = 0;
  if (!slots_->addTagToFreeSlot(uid, slot)) {
    
    // reject when no free slot is available
    last_started_tag_ = uid;
    reject_tag_ = uid;
    reject_until_ = millis() + 3000;
    ++rejects_;
    Counters.inc("rejects");
    notifications_->emit("add.no_free_slots", uid.c_str());
    log_->warn("TAGS", "tag %s rejected: no free RFID slot", uid.c_str());
    if (led_ != nullptr && led_reject_tag_ != uid) {
      led_->clearTagFeedback();
      led_->reject();
    }
    led_reject_tag_ = uid;
    return;
  }

  // remember the tag and queue a readback check
  last_started_tag_ = uid;
  for (Pending& pending : pending_) {
    if (!pending.active) {
      pending.active = true;
      pending.uid = uid;
      pending.slot = slot;
      pending.due = millis() + kVerifyDelayMs;
      break;
    }
  }
  log_->info("TAGS", "unknown tag %s written to slot %02d, verifying in %lu ms",
             uid.c_str(), slot, static_cast<unsigned long>(kVerifyDelayMs));
}

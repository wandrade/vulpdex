#include "tag_service.h"

#include "counter_store.h"
#include "led.h"
#include "log.h"
#include "state_lock.h"
#include "notification.h"
#include "reader.h"
#include "slots.h"

namespace {
// readback delay
constexpr uint32_t kVerifyDelayMs = 400;
}

void TagService::begin(LogService& log, ReaderService& reader, SlotStore& slots,
                       NotificationService& notifications) {
  log_ = &log;
  reader_ = &reader;
  slots_ = &slots;
  notifications_ = &notifications;
}

String TagService::rejectTag() const {
  StateGuard guard(__FILE__, __LINE__);
  return reject_tag_;
}

bool TagService::pendingVerify() const {
  StateGuard guard(__FILE__, __LINE__);
  for (const Pending& pending : pending_) {
    if (pending.active) {
      return true;
    }
  }
  return false;
}

void TagService::loop() {
  StateGuard guard(__FILE__, __LINE__);
  // arms the add path after boot
  if (!startup_done_ && reader_->successes() > 0) {
    startup_done_ = true;
    log_->info("TAGS", "tag add path armed after the initial reader snapshot");
  }

  if (last_started_tag_.length() > 0 &&
      !reader_->isPresent(last_started_tag_)) {
    last_started_tag_ = "";
  }

  
  
  if (led_reject_tag_.length() > 0 &&
      !reader_->isPresent(led_reject_tag_)) {
    led_reject_tag_ = "";
    if (led_ != nullptr) {
      led_->clearTagFeedback();
    }
  }

  uint32_t now = millis();
  for (Pending& pending : pending_) {
    if (!pending.active || static_cast<int32_t>(now - pending.due) < 0) {
      continue;
    }
    pending.active = false;
    // verifies the stored uid
    int stored = -1;
    const bool known = slots_->findByStoredUid(pending.uid, stored);
    if (known) {
      ++adds_;
      Counters.inc("adds");
      notifications_->emit("add.new_cartridge", pending.uid.c_str(),
                           stored + 1);
      log_->info("TAGS", "verified tag %s in slot %02d",
                 pending.uid.c_str(), stored + 1);
    } else {
      ++verify_failed_;
      ++rejects_;
      Counters.inc("rejects");
      notifications_->emit("add.not_added", pending.slot, "",
                           pending.uid.c_str());
      log_->warn("TAGS",
                 "readback failed for tag %s: it is not in the stored table",
                 pending.uid.c_str());
    }
  }
}

void TagService::onSighted(const String& uid) {
  StateGuard guard(__FILE__, __LINE__);
  if (uid.length() == 0) {
    return;
  }
  // ignores boot snapshot tags
  if (!startup_done_) {
    log_->info("TAGS", "boot tag %s left unregistered until it is re-seated",
               uid.c_str());
    return;
  }

  if (uid == last_started_tag_) {
    log_->debug("TAGS", "duplicate read of %s suppressed", uid.c_str());
    return;
  }

  int existing = -1;
  if (slots_->findByUid(uid, existing)) {

    return;
  }

  int slot = 0;
  if (!slots_->addTagToFreeSlot(uid, slot)) {
    const bool full = slots_->freeRfidSlot() < 0;
    last_started_tag_ = uid;
    reject_tag_ = uid;
    reject_until_ = millis() + 3000;
    ++rejects_;
    Counters.inc("rejects");
    if (full) {
      notifications_->emit("add.no_free_slots", uid.c_str());
      log_->warn("TAGS", "tag %s rejected: no free RFID slot", uid.c_str());
    } else {
      notifications_->emit("add.write_failed", uid.c_str());
      log_->error("TAGS", "tag %s rejected: slot write did not persist",
                  uid.c_str());
    }
    if (led_ != nullptr && led_reject_tag_ != uid) {
      led_->clearTagFeedback();
      led_->reject();
    }
    led_reject_tag_ = uid;
    return;
  }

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
  log_->info("TAGS", "unknown tag %s written to slot %02d",
             uid.c_str(), slot);
}

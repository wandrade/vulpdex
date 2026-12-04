#include "tag_service.h"

#include "counter_store.h"
#include "led.h"
#include "log.h"
#include "state_lock.h"
#include "notification.h"
#include "reader.h"
#include "slots.h"

namespace {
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
  // Duplicate suppression ends when the tag that started the mapping leaves.
  if (last_started_tag_.length() > 0 && reader_ != nullptr &&
      !reader_->isPresent(last_started_tag_)) {
    last_started_tag_ = "";
  }

  // Phase 6: red rejection stays solid while the rejected tag is present and
  // clears when it leaves. Phase 8 owns the full tag-status lifecycle.
  if (led_reject_tag_.length() > 0 && reader_ != nullptr &&
      !reader_->isPresent(led_reject_tag_)) {
    led_reject_tag_ = "";
    if (led_ != nullptr) {
      led_->clearTagFeedback();
    }
  }

  uint32_t now = millis();
  for (Pending& pending : pending_) {
    if (!pending.active || now < pending.due) {
      continue;
    }
    pending.active = false;
    String readback;
    bool known = slots_->readRfid(pending.slot, readback);
    if (known && readback == pending.uid) {
      ++adds_;
      Counters.inc("adds");
      notifications_->emit("add.new_cartridge", pending.uid.c_str(),
                           pending.slot);
      log_->info("TAGS", "verified tag %s in slot %02d after %lu ms",
                 pending.uid.c_str(), pending.slot,
                 static_cast<unsigned long>(kVerifyDelayMs));
    } else {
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

void TagService::onSighted(const String& uid) {
  StateGuard guard(__FILE__, __LINE__);
  if (uid.length() == 0) {
    return;
  }
  // Feature 23: the tag that started the current mapping does not restart it.
  if (uid == last_started_tag_) {
    log_->debug("TAGS", "duplicate read of %s suppressed", uid.c_str());
    return;
  }

  int existing = -1;
  if (slots_->findByUid(uid, existing)) {
    // A configured cartridge: Phase 2 has no playback or command handling.
    return;
  }

  int slot = 0;
  if (!slots_->addTagToFreeSlot(uid, slot)) {
    // Feature 24: rejection only when all 32 RFID fields are non-empty.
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

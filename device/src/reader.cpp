#include "reader.h"

#include <string.h>

#include "counter_store.h"
#include "log.h"
#include "slots.h"

namespace {

// Plan 1.5 wiring. Do not change these assumptions.
constexpr uint8_t kPinSck = 6;
constexpr uint8_t kPinMosi = 7;
constexpr uint8_t kPinMiso = 20;
constexpr uint8_t kPinCs = 10;

constexpr uint8_t PN532_PREAMBLE = 0x00;
constexpr uint8_t PN532_STARTCODE1 = 0x00;
constexpr uint8_t PN532_STARTCODE2 = 0xFF;
constexpr uint8_t PN532_POSTAMBLE = 0x00;
constexpr uint8_t PN532_HOST_TO_PN532 = 0xD4;
constexpr uint8_t PN532_PN532_TO_HOST = 0xD5;

constexpr uint8_t PN532_COMMAND_GET_FIRMWARE_VERSION = 0x02;
constexpr uint8_t PN532_COMMAND_SAM_CONFIGURATION = 0x14;
constexpr uint8_t PN532_COMMAND_IN_LIST_PASSIVE_TARGET = 0x4A;
constexpr uint8_t PN532_RESPONSE_IN_LIST_PASSIVE_TARGET = 0x4B;

constexpr uint32_t TAG_HOLD_MS = 1500;
constexpr uint32_t POLL_INTERVAL_MS = 200;
constexpr uint32_t RESPONSE_WAIT_MS = 300;
constexpr uint32_t ACK_WAIT_MS = 10;
constexpr uint8_t MAX_TARGETS = 2;

bool isAck(const uint8_t* buffer) {
  return buffer[0] == 0x00 && buffer[1] == 0x00 && buffer[2] == 0xFF &&
         buffer[3] == 0x00 && buffer[4] == 0xFF && buffer[5] == 0x00;
}

void copyFrameUid(const uint8_t* uid, size_t length, String& out) {
  out = "";
  char byte[3];
  for (size_t i = 0; i < length; ++i) {
    if (i != 0) {
      out += '-';
    }
    snprintf(byte, sizeof(byte), "%02X", uid[i]);
    out += byte;
  }
}

}  // namespace

void ReaderService::begin(SlotStore* slots) {
  slots_ = slots;

  SPI.begin(kPinSck, kPinMiso, kPinMosi, kPinCs);
  pinMode(kPinCs, OUTPUT);
  digitalWrite(kPinCs, HIGH);

  // SPI wake probe from the proven component: this build has no reset pin, so
  // the CS toggle plus the retries below are the only recovery path.
  digitalWrite(kPinCs, LOW);
  delay(10);
  digitalWrite(kPinCs, HIGH);
  delay(100);

  initialized_ = initialize();
  init_attempts_ = 1;
  next_init_ms_ = millis() + 5000;
  if (initialized_) {
    log_.info("READER", "PN532 ready on SPI (SCK %u MOSI %u MISO %u CS %u, 1 MHz "
                        "mode 0, MaxTg %u, poll %lu ms, hold %lu ms)",
              kPinSck, kPinMosi, kPinMiso, kPinCs, MAX_TARGETS,
              static_cast<unsigned long>(POLL_INTERVAL_MS),
              static_cast<unsigned long>(TAG_HOLD_MS));
  } else {
    log_.error("READER", "PN532 not responding; will retry every 5 s");
  }
}

bool ReaderService::initialize(bool quick) {
  ++init_attempts_;
  // A quick recovery stage must not hold the cooperative loop. One attempt
  // with short backoff bounds it to a few hundred milliseconds even when the
  // PN532 is completely unresponsive.
  const int attempts = quick ? 1 : 3;
  const uint32_t backoff_ms = quick ? 5 : 100;
  bool version_ok = false;
  for (int attempt = 0; attempt < attempts && !version_ok; ++attempt) {
    version_ok = getFirmwareVersionBlocking();
    if (!version_ok) {
      log_.warn("READER", "GetFirmwareVersion attempt %d failed", attempt + 1);
      delay(backoff_ms);
    }
  }
  bool sam_ok = false;
  if (version_ok) {
    for (int attempt = 0; attempt < attempts && !sam_ok; ++attempt) {
      sam_ok = samConfigurationBlocking();
      if (!sam_ok) {
        log_.warn("READER", "SAMConfiguration attempt %d failed", attempt + 1);
        delay(backoff_ms);
      }
    }
  }
  if (!version_ok) {
    log_.error("READER", "No response to GetFirmwareVersion");
    return false;
  }
  if (!sam_ok) {
    log_.error("READER", "SAMConfiguration failed");
    return false;
  }
  return true;
}

bool ReaderService::spiWrite(const uint8_t* data, size_t length) {
  SPI.beginTransaction(spi_settings_);
  digitalWrite(kPinCs, LOW);
  delay(2);
  SPI.transfer(0x01);
  for (size_t i = 0; i < length; ++i) {
    SPI.transfer(data[i]);
  }
  digitalWrite(kPinCs, HIGH);
  SPI.endTransaction();
  return true;
}

uint8_t ReaderService::spiStatus() {
  SPI.beginTransaction(spi_settings_);
  digitalWrite(kPinCs, LOW);
  SPI.transfer(0x02);
  uint8_t status = SPI.transfer(0x00);
  digitalWrite(kPinCs, HIGH);
  SPI.endTransaction();
  return status;
}

bool ReaderService::readWindow(uint8_t* buffer, size_t length) {
  SPI.beginTransaction(spi_settings_);
  digitalWrite(kPinCs, LOW);
  delay(2);
  SPI.transfer(0x03);
  for (size_t i = 0; i < length; ++i) {
    buffer[i] = SPI.transfer(0x00);
  }
  digitalWrite(kPinCs, HIGH);
  SPI.endTransaction();
  return true;
}

bool ReaderService::waitReadyBlocking(uint32_t timeout_ms) {
  uint32_t start = millis();
  while (millis() - start < timeout_ms) {
    uint8_t status = spiStatus();
    if ((status & 0x01) != 0) {
      return true;
    }
    delay(5);
  }
  return false;
}

bool ReaderService::readAckBlocking() {
  for (int attempt = 0; attempt < 3; ++attempt) {
    if (!waitReadyBlocking(ACK_WAIT_MS)) {
      continue;
    }
    uint8_t ack[6] = {0};
    readWindow(ack, sizeof(ack));
    if (isAck(ack)) {
      return true;
    }
    delay(5);
  }
  return false;
}

bool ReaderService::readResponseBlocking(uint8_t expected_code, uint8_t* response,
                                         size_t capacity, size_t& response_len) {
  if (!waitReadyBlocking(RESPONSE_WAIT_MS)) {
    return false;
  }
  uint8_t buffer[64] = {0};
  readWindow(buffer, sizeof(buffer));
  return parseFrame(buffer, sizeof(buffer), expected_code, response, capacity,
                    response_len);
}

bool ReaderService::sendCommandBlocking(uint8_t command, const uint8_t* data,
                                        size_t data_len, uint8_t* response,
                                        size_t capacity, size_t& response_len) {
  if (data_len > 32) {
    return false;
  }
  uint8_t frame[64];
  const uint8_t len = static_cast<uint8_t>(2 + data_len);
  frame[0] = PN532_PREAMBLE;
  frame[1] = PN532_STARTCODE1;
  frame[2] = PN532_STARTCODE2;
  frame[3] = len;
  frame[4] = static_cast<uint8_t>(~len + 1);
  frame[5] = PN532_HOST_TO_PN532;
  frame[6] = command;
  uint8_t sum = PN532_HOST_TO_PN532 + command;
  for (size_t i = 0; i < data_len; ++i) {
    frame[7 + i] = data[i];
    sum += data[i];
  }
  frame[7 + data_len] = static_cast<uint8_t>(~sum + 1);
  frame[8 + data_len] = PN532_POSTAMBLE;
  const size_t frame_len = 9 + data_len;

  spiWrite(frame, frame_len);
  if (!readAckBlocking()) {
    log_.warn("READER", "No ACK for command 0x%02X", command);
    spiRealign();
    return false;
  }
  if (!readResponseBlocking(command + 1, response, capacity, response_len)) {
    log_.warn("READER", "Timeout waiting for a valid response to 0x%02X", command);
    spiRealign();
    return false;
  }
  return true;
}

bool ReaderService::parseFrame(const uint8_t* buffer, size_t length,
                               uint8_t expected_code, uint8_t* response,
                               size_t capacity, size_t& response_len) {
  for (size_t i = 0; i + 6 <= length; ++i) {
    if (buffer[i] != PN532_PREAMBLE || buffer[i + 1] != PN532_STARTCODE1 ||
        buffer[i + 2] != PN532_STARTCODE2) {
      continue;
    }
    const uint8_t len = buffer[i + 3];
    const uint8_t lcs = buffer[i + 4];
    if (static_cast<uint8_t>(len + lcs) != 0) {
      continue;
    }
    if (i + 6 + len >= length) {
      return false;
    }
    if (buffer[i + 5] != PN532_PN532_TO_HOST) {
      continue;
    }
    if (buffer[i + 6] == 0x7F) {
      const uint8_t error_code = (len >= 3) ? buffer[i + 7] : 0;
      log_.warn("READER", "PN532 error frame: code=0x%02X", error_code);
      return false;
    }
    if (buffer[i + 6] != expected_code) {
      continue;
    }
    if (len < 2) {
      return false;
    }
    uint8_t sum = 0;
    for (size_t j = 0; j <= len; ++j) {
      sum += buffer[i + 5 + j];
    }
    if (sum != 0) {
      return false;
    }
    if (buffer[i + 6 + len] != PN532_POSTAMBLE) {
      return false;
    }
    const size_t data_len = len - 2;
    if (data_len > capacity) {
      log_.warn("READER", "Response data %u exceeds buffer %u",
                static_cast<unsigned>(data_len),
                static_cast<unsigned>(capacity));
      return false;
    }
    if (response != nullptr) {
      memcpy(response, &buffer[i + 7], data_len);
      response_len = data_len;
    }
    return true;
  }
  return false;
}

void ReaderService::spiRealign() {
  // Leave data-read mode by clocking a dummy byte with chip select asserted.
  const uint8_t dummy[2] = {0x00, 0x00};
  spiWrite(dummy, sizeof(dummy));
  delay(2);
}

void ReaderService::drainPending() {
  // A response left unread by an interrupted transaction must be consumed
  // before the next command frame, or its bytes are mistaken for an ACK. Read
  // until the PN532's ready bit clears, then realign the read pointer.
  for (int i = 0; i < 8; ++i) {
    const uint8_t status = spiStatus();
    if ((status & 0x01) == 0) {
      break;
    }
    uint8_t buffer[64];
    readWindow(buffer, sizeof(buffer));
  }
  spiRealign();
}

void ReaderService::abortPollCommand() {
  // InRelease (0x52) is the PN532's documented way to stop a running
  // InListPassiveTarget. If the controller is stuck inside a passive
  // activation (it ACKs new commands but never raises the ready bit), this is
  // the only command-level escape short of removing its power. Adafruit's
  // driver sends one zero target byte to release all targets.
  const uint8_t command = 0x52;
  const uint8_t data[] = {0x00};
  uint8_t frame[16];
  const uint8_t len = static_cast<uint8_t>(2 + sizeof(data));
  frame[0] = PN532_PREAMBLE;
  frame[1] = PN532_STARTCODE1;
  frame[2] = PN532_STARTCODE2;
  frame[3] = len;
  frame[4] = static_cast<uint8_t>(~len + 1);
  frame[5] = PN532_HOST_TO_PN532;
  frame[6] = command;
  uint8_t sum = PN532_HOST_TO_PN532 + command + data[0];
  frame[7] = data[0];
  frame[8] = static_cast<uint8_t>(~sum + 1);
  frame[9] = PN532_POSTAMBLE;
  spiWrite(frame, 10);
  // InRelease may or may not produce a normal response frame. Do not wait for
  // one; the ACK is enough to know the controller took the command.
  readAckBlocking();
  drainPending();
}

bool ReaderService::getFirmwareVersionBlocking() {
  uint8_t response[8];
  size_t response_len = 0;
  const bool ok = sendCommandBlocking(PN532_COMMAND_GET_FIRMWARE_VERSION, nullptr,
                                      0, response, sizeof(response),
                                      response_len);
  if (!ok) {
    return false;
  }
  if (response_len < 4) {
    log_.warn("READER", "Short firmware version response (%u bytes)",
              static_cast<unsigned>(response_len));
    return false;
  }
  log_.info("READER", "PN532 firmware: IC=0x%02X version=%u.%u support=0x%02X",
            response[0], response[1], response[2], response[3]);
  return true;
}

bool ReaderService::samConfigurationBlocking() {
  // Mode 0x01 normal, timeout 0x14 (20 * 50 ms), interrupt output disabled.
  const uint8_t data[] = {0x01, 0x14, 0x00};
  uint8_t response[8];
  size_t response_len = 0;
  return sendCommandBlocking(PN532_COMMAND_SAM_CONFIGURATION, data, sizeof(data),
                             response, sizeof(response), response_len);
}

void ReaderService::setEnabled(bool enabled) {
  if (enabled_ == enabled) {
    return;
  }
  enabled_ = enabled;
  if (!enabled_) {
    state_ = State::Idle;
    log_.warn("READER", "reader stopped by test hook; tags age out after %lu ms",
              static_cast<unsigned long>(TAG_HOLD_MS));
  } else {
    next_poll_ms_ = millis();
    log_.warn("READER", "reader started by test hook");
  }
}

void ReaderService::inject(const String& tag1, const String& tag2,
                           uint32_t hold_ms) {
  injected_tag1_ = tag1;
  injected_tag2_ = tag2;
  injected_until_ = millis() + (hold_ms == 0 ? 3000 : hold_ms);
  log_.warn("READER", "test hook injected tags '%s' / '%s' for %lu ms",
            tag1.c_str(), tag2.c_str(),
            static_cast<unsigned long>(hold_ms == 0 ? 3000 : hold_ms));
}

void ReaderService::clearInjected() {
  injected_tag1_ = "";
  injected_tag2_ = "";
  injected_until_ = 0;
  log_.warn("READER", "test hook injection cleared");
}

bool ReaderService::isPresent(const String& uid) const {
  if (uid.length() == 0) {
    return false;
  }
  return debounced_[0] == uid || debounced_[1] == uid;
}

void ReaderService::startPoll() {
  observed_.clear();
  poll_start_ms_ = millis();
  // One transaction may never run longer than this, even if a malformed reply
  // keeps the frame parser looking for a start code.
  poll_deadline_ms_ = poll_start_ms_ + 800;
  retried_ = false;
  beginCommand();
}

void ReaderService::beginCommand() {
  // Known-good 0.12.0 wire format: MaxTg=2, BrTy=ISO14443A/106k.
  const uint8_t data[] = {MAX_TARGETS, 0x00};
  uint8_t frame[16];
  const uint8_t len = static_cast<uint8_t>(2 + sizeof(data));
  frame[0] = PN532_PREAMBLE;
  frame[1] = PN532_STARTCODE1;
  frame[2] = PN532_STARTCODE2;
  frame[3] = len;
  frame[4] = static_cast<uint8_t>(~len + 1);
  frame[5] = PN532_HOST_TO_PN532;
  frame[6] = PN532_COMMAND_IN_LIST_PASSIVE_TARGET;
  frame[7] = data[0];
  frame[8] = data[1];
  uint8_t sum = PN532_HOST_TO_PN532 + PN532_COMMAND_IN_LIST_PASSIVE_TARGET +
                data[0] + data[1];
  frame[9] = static_cast<uint8_t>(~sum + 1);
  frame[10] = PN532_POSTAMBLE;

  spiWrite(frame, 11);
  state_ = State::WaitAck;
  ack_attempt_ = 0;
  uint32_t now = millis();
  ack_deadline_ms_ = now + ACK_WAIT_MS;
  state_deadline_ms_ = now;  // next status check
}

void ReaderService::failPoll(bool transport_failure) {
  if (!retried_) {
    retried_ = true;
    spiRealign();
    state_ = State::RetryWait;
    retry_at_ms_ = millis() + 2;
    return;
  }
  finishPoll(false, transport_failure);
}

void ReaderService::forcePollFailures(uint32_t count) {
  forced_failures_ = count;
  log_.warn("READER", "test hook: forcing %lu poll failure(s)",
            static_cast<unsigned long>(count));
}

void ReaderService::finishPoll(bool ok, bool transport_failure) {
  ++polls_;
  Counters.inc("polls");
  if (!ok) {
    ++failures_;
    if (transport_failure) {
      ++consecutive_failures_;
      log_.warn("READER", "InListPassiveTarget failed after retry (%lu in a row)",
                static_cast<unsigned long>(consecutive_failures_));
    } else {
      // The PN532 answered, just not with a usable target list. That is tag
      // churn or bus noise, not a stall; do not escalate to a recovery.
      consecutive_failures_ = 0;
      log_.warn("READER", "InListPassiveTarget returned an unusable frame");
    }
  } else {
    ++successes_;
    consecutive_failures_ = 0;
  }
  poll_ms_ = static_cast<float>(millis() - poll_start_ms_);
  if (static_cast<uint32_t>(poll_ms_) > poll_max_ms_) {
    poll_max_ms_ = static_cast<uint32_t>(poll_ms_);
  }
  applyDebounce(ok ? observed_ : std::vector<String>{});
  publish();
  for (const String& uid : newly_seen_) {
    if (sighting_callback_ != nullptr) {
      sighting_callback_(uid, sighting_context_);
    }
  }
  newly_seen_.clear();
  if (slots_ != nullptr && published_count_ > 0) {
    slots_->noteTagRead();
  }

  // Phase 10: a run of failed polls means the PN532 has stopped answering, not
  // that no tag is present. Re-run the wake/SAM sequence in place rather than
  // waiting for a reboot. A single failure already retried once above.
  if (!ok && enabled_ && initialized_ &&
      consecutive_failures_ >= kStallRecoveryThreshold) {
    recoverReader();
    return;
  }

  // Poll every 200 ms. If one transaction overran the interval, start the next
  // shortly after returning to the loop instead of bursting.
  next_poll_ms_ = poll_start_ms_ + POLL_INTERVAL_MS;
  if (static_cast<int32_t>(next_poll_ms_ - millis()) < 0) {
    next_poll_ms_ = millis() + 10;
  }
  state_ = State::Idle;
}

void ReaderService::recoverReader() {
  const uint32_t now = millis();
  // Phase 12: rate-limit recoveries. A third tag can produce a burst of
  // unusable frames, and re-initialising the PN532 while tags are coupling
  // must never turn into a recovery storm that starves HTTP and OTA.
  if (static_cast<int32_t>(now - next_recovery_ms_) < 0) {
    ++recoveries_blocked_;
    log_.debug("READER",
               "recovery suppressed by backoff (%lu ms remaining, %lu blocked)",
               static_cast<unsigned long>(next_recovery_ms_ - now),
               static_cast<unsigned long>(recoveries_blocked_));
    consecutive_failures_ = 0;
    state_ = State::Idle;
    next_poll_ms_ = now + 100;
    return;
  }

  log_.warn("READER",
            "%lu consecutive poll failures; re-running PN532 wake/SAM sequence",
            static_cast<unsigned long>(consecutive_failures_));
  // Same wake probe as begin(): this board has no reset pin, so the CS toggle
  // is the only way to nudge the controller back to its command interface.
  digitalWrite(kPinCs, LOW);
  delay(10);
  digitalWrite(kPinCs, HIGH);
  delay(20);
  // Stop any passive-activation command the controller is still running, then
  // drain its response buffer before GetFirmwareVersion. A host pause can
  // leave a response the old transaction never read; the next command would
  // then consume those bytes instead of its ACK.
  abortPollCommand();
  drainPending();

  // Quick stage: one attempt, short backoff. The whole call stays well under
  // the 500 ms poll bound so the loop, HTTP and OTA keep running.
  const bool ok = initialize(true);
  ++recoveries_;
  consecutive_failures_ = 0;
  retried_ = false;
  state_ = State::Idle;
  initialized_ = ok;
  next_poll_ms_ = millis() + (ok ? 0 : 1000);
  if (ok) {
    recovery_backoff_ms_ = 15000;
    next_recovery_ms_ = millis() + recovery_backoff_ms_;
    next_init_ms_ = millis() + 5000;
    log_.info("READER", "reader recovered in place (recovery %lu)",
              static_cast<unsigned long>(recoveries_));
  } else {
    // Exponential backoff, capped at two minutes. A disconnected or wedged
    // PN532 must not be hammered on every failed poll.
    recovery_backoff_ms_ *= 2;
    if (recovery_backoff_ms_ > 120000) {
      recovery_backoff_ms_ = 120000;
    }
    next_recovery_ms_ = millis() + recovery_backoff_ms_;
    next_init_ms_ = next_recovery_ms_;
    log_.error("READER",
               "reader recovery failed (recovery %lu); next attempt in %lu ms",
               static_cast<unsigned long>(recoveries_),
               static_cast<unsigned long>(recovery_backoff_ms_));
  }
}

void ReaderService::loop() {
  // If another service held the cooperative loop, extend the poll deadlines by
  // that gap. The PN532 transaction was not late; this loop simply was not
  // scheduled. Without this, one long HTTP send looks like a reader stall and
  // makes a resting tag disappear and reappear (tag churn).
  const uint32_t service_now = millis();
  if (last_service_ms_ != 0 && state_ != State::Idle) {
    const uint32_t gap = service_now - last_service_ms_;
    if (gap > 1000) {
      // A long host pause (ArduinoOTA's 3 s connect timeout, a flash erase)
      // means the in-flight response is stale. Abandon it cleanly instead of
      // reading bytes that no longer match the state machine, and drain the
      // PN532 before the next command.
      ++gaps_abandoned_;
      log_.warn("READER",
                "abandoning poll after %lu ms loop gap; aborting/draining",
                static_cast<unsigned long>(gap));
      abortPollCommand();
      drainPending();
      state_ = State::Idle;
      retried_ = false;
      next_poll_ms_ = service_now + 50;
    } else if (gap > 50) {
      poll_deadline_ms_ += gap;
      state_deadline_ms_ += gap;
      retry_at_ms_ += gap;
    }
  }
  last_service_ms_ = service_now;

  if (!initialized_) {
    if (static_cast<int32_t>(millis() - next_init_ms_) >= 0) {
      // Runtime retries use the quick stage. Only begin() may spend three
      // attempts; a dead PN532 must not add a long boot-style stall to every
      // five-second retry while HTTP and OTA need the loop.
      initialized_ = initialize(true);
      next_init_ms_ = millis() + 5000;
      if (initialized_) {
        log_.info("READER", "PN532 recovered after %lu attempts",
                  static_cast<unsigned long>(init_attempts_));
      }
    }
    applyDebounce(std::vector<String>{});
    publish();
    return;
  }

  if (!enabled_) {
    if (state_ != State::Idle) {
      state_ = State::Idle;
    }
    // Injected test tags still flow through the sighting callback while the
    // reader is stopped, so the unknown-tag path can be exercised without the
    // physical cartridges on the antenna.
    applyDebounce(std::vector<String>{});
    publish();
    for (const String& uid : newly_seen_) {
      if (sighting_callback_ != nullptr) {
        sighting_callback_(uid, sighting_context_);
      }
    }
    newly_seen_.clear();
    if (slots_ != nullptr && published_count_ > 0) {
      slots_->noteTagRead();
    }
    return;
  }

  uint32_t now = millis();
  // Hard bound: a single poll can never run past its deadline. This covers a
  // wedged ACK wait, a response that never arrives, and repeated retries.
  if (state_ != State::Idle &&
      static_cast<int32_t>(now - poll_deadline_ms_) >= 0) {
    log_.warn("READER",
              "poll exceeded %lu ms; abandoning transaction (status=0x%02X)",
              static_cast<unsigned long>(now - poll_start_ms_),
              static_cast<unsigned>(spiStatus()));
    ++response_timeouts_;
    abortPollCommand();
    finishPoll(false, true);
    return;
  }
  switch (state_) {
    case State::Idle:
      if (static_cast<int32_t>(now - next_poll_ms_) >= 0) {
        if (forced_failures_ > 0) {
          --forced_failures_;
          poll_start_ms_ = now;
          retried_ = false;
          observed_.clear();
          finishPoll(false);
        } else {
          startPoll();
        }
      }
      break;

    case State::WaitAck:
      if (static_cast<int32_t>(now - state_deadline_ms_) < 0) {
        break;
      }
      if ((spiStatus() & 0x01) != 0) {
        uint8_t ack[6] = {0};
        readWindow(ack, sizeof(ack));
        if (isAck(ack)) {
          state_ = State::WaitResponse;
          state_deadline_ms_ = now + RESPONSE_WAIT_MS;
          retry_at_ms_ = now;
          break;
        }
        ++ack_attempt_;
        if (ack_attempt_ >= 3) {
          // A non-ACK frame still proves the PN532 is answering.
          ++ack_failures_;
          failPoll(false);
          break;
        }
        state_deadline_ms_ = now + 5;
        ack_deadline_ms_ = now + ACK_WAIT_MS;
        break;
      }
      if (static_cast<int32_t>(now - ack_deadline_ms_) >= 0) {
        ++ack_attempt_;
        if (ack_attempt_ >= 3) {
          ++ack_failures_;
          failPoll(true);
          break;
        }
        ack_deadline_ms_ = now + ACK_WAIT_MS;
        state_deadline_ms_ = now + 1;
      } else {
        state_deadline_ms_ = now + 1;
      }
      break;

    case State::WaitResponse:
      if ((spiStatus() & 0x01) != 0) {
        uint8_t buffer[64] = {0};
        readWindow(buffer, sizeof(buffer));
        uint8_t response[64];
        size_t response_len = 0;
        if (!parseFrame(buffer, sizeof(buffer), PN532_RESPONSE_IN_LIST_PASSIVE_TARGET,
                        response, sizeof(response), response_len)) {
          // The controller responded with something unusable (typically tag
          // churn or an error frame), so this is not a stall.
          ++frame_errors_;
          failPoll(false);
          break;
        }
        if (silent_state_) {
          silent_state_ = false;
          log_.info("READER", "InListPassiveTarget responding again");
        }
        observed_.clear();
        finishPoll(parseTargets(response, response_len));
      } else if (static_cast<int32_t>(now - state_deadline_ms_) >= 0) {
        // This PN532 ACKs InListPassiveTarget but can stay inside the passive
        // activation with no response (observed with no target present and
        // with more tags than MaxTg). Waiting longer does not help. Abort the
        // command and treat the poll as a successful zero-target read: the
        // loop stays responsive, the tag set ages out normally, and a silent
        // controller cannot trigger a recovery storm. A real transport
        // failure (no ACK) still goes through failPoll().
        ++silent_polls_;
        if (!silent_state_) {
          silent_state_ = true;
          log_.info("READER",
                    "no response from InListPassiveTarget; treating polls as "
                    "zero targets (silent)");
        }
        abortPollCommand();
        observed_.clear();
        finishPoll(true);
      }
      break;

    case State::RetryWait:
      if (static_cast<int32_t>(now - retry_at_ms_) >= 0) {
        beginCommand();
      }
      break;
  }
}

bool ReaderService::parseTargets(const uint8_t* response, size_t response_len) {
  if (response_len < 1) {
    return false;
  }
  const uint8_t targets = response[0];
  size_t pos = 1;
  for (uint8_t i = 0; i < targets && i < MAX_TARGETS; ++i) {
    // Tg, SENS_RES (2), SEL_RES, NFCIDLength, NFCID.
    if (pos + 5 > response_len) {
      log_.warn("READER", "Truncated target block at offset %u",
                static_cast<unsigned>(pos));
      break;
    }
    pos += 1;  // Tg
    pos += 2;  // SENS_RES
    pos += 1;  // SEL_RES
    const uint8_t uid_len = response[pos++];
    if (uid_len != 4 && uid_len != 7 && uid_len != 10) {
      log_.warn("READER", "Unsupported NFCID length %u", uid_len);
      break;
    }
    if (pos + uid_len > response_len) {
      log_.warn("READER", "Truncated NFCID at offset %u",
                static_cast<unsigned>(pos));
      break;
    }
    String uid;
    copyFrameUid(&response[pos], uid_len, uid);
    observed_.push_back(uid);
    pos += uid_len;
  }
  return true;
}

void ReaderService::formatUid(const uint8_t* uid, size_t length, String& out) {
  copyFrameUid(uid, length, out);
}

void ReaderService::applyDebounce(const std::vector<String>& input) {
  newly_seen_.clear();
  std::vector<String> tags = input;
  uint32_t now = millis();
  // Test-hook tags behave like extra sightings until their hold expires.
  if (now < injected_until_) {
    if (injected_tag1_.length() > 0) {
      bool present = false;
      for (const String& tag : tags) {
        if (tag == injected_tag1_) {
          present = true;
          break;
        }
      }
      if (!present) {
        tags.push_back(injected_tag1_);
      }
    }
    if (injected_tag2_.length() > 0 && injected_tag2_ != injected_tag1_) {
      bool present = false;
      for (const String& tag : tags) {
        if (tag == injected_tag2_) {
          present = true;
          break;
        }
      }
      if (!present) {
        tags.push_back(injected_tag2_);
      }
    }
  }

  bool seen[2] = {false, false};

  for (const String& tag : tags) {
    for (int i = 0; i < 2; ++i) {
      if (debounced_[i] == tag) {
        present_[i] = true;
        last_seen_ms_[i] = now;
        seen[i] = true;
      }
    }
  }

  for (const String& tag : tags) {
    bool already_held = false;
    for (int i = 0; i < 2; ++i) {
      if (debounced_[i] == tag) {
        already_held = true;
        break;
      }
    }
    if (already_held) {
      continue;
    }

    int slot = -1;
    for (int i = 0; i < 2; ++i) {
      if (debounced_[i].length() == 0) {
        slot = i;
        break;
      }
    }
    if (slot < 0) {
      for (int i = 0; i < 2; ++i) {
        if (!seen[i] && now - last_seen_ms_[i] >= TAG_HOLD_MS) {
          slot = i;
          break;
        }
      }
    }
    if (slot < 0) {
      continue;
    }
    debounced_[slot] = tag;
    present_[slot] = true;
    last_seen_ms_[slot] = now;
    seen[slot] = true;
    newly_seen_.push_back(tag);
  }

  for (int i = 0; i < 2; ++i) {
    if (present_[i] && !seen[i] && now - last_seen_ms_[i] >= TAG_HOLD_MS) {
      debounced_[i] = "";
      present_[i] = false;
      last_seen_ms_[i] = 0;
    }
  }

  // Keep tag 1 occupied when only the second tag remains, so a surviving tag
  // collapses into slot 1 when slot 0 expires.
  if (debounced_[0].length() == 0 && debounced_[1].length() > 0) {
    debounced_[0] = debounced_[1];
    last_seen_ms_[0] = last_seen_ms_[1];
    present_[0] = present_[1];
    debounced_[1] = "";
    present_[1] = false;
    last_seen_ms_[1] = 0;
  }
}

String ReaderService::kindOf(const String& uid) const {
  if (uid.length() == 0) {
    return "none";
  }
  if (slots_ == nullptr) {
    return "other";
  }
  int index = -1;
  if (!slots_->findByUid(uid, index)) {
    return "other";
  }
  String playlist = slots_->at(index).playlist;
  if (playlist.startsWith("user:")) {
    return "user";
  }
  if (playlist.startsWith("device:")) {
    return "device";
  }
  if (playlist.startsWith("spotify:")) {
    return "media";
  }
  int colon = playlist.indexOf(':');
  if (colon >= 0 && static_cast<size_t>(colon + 1) < playlist.length()) {
    String type = playlist.substring(0, colon);
    if (type == "playlist" || type == "album" || type == "artist" ||
        type == "track" || type == "show" || type == "episode") {
      return "media";
    }
  }
  return "other";
}

void ReaderService::publish() {
  String tag1 = debounced_[0];
  String tag2 = debounced_[1];
  String kind1 = kindOf(tag1);
  String kind2 = kindOf(tag2);

  auto rank = [](const String& kind) {
    if (kind == "media") return 2;
    if (kind == "other") return 1;
    if (kind == "user" || kind == "device") return 0;
    return -1;
  };

  const bool swap =
      tag2.length() > 0 && (tag1.length() == 0 || rank(kind2) > rank(kind1));
  const String old_tag1 = published_tag1_;
  const String old_tag2 = published_tag2_;
  const String old_kind1 = published_kind1_;
  const String old_kind2 = published_kind2_;
  const int old_count = published_count_;
  published_tag1_ = swap ? tag2 : tag1;
  published_tag2_ = swap ? tag1 : tag2;
  published_kind1_ = swap ? kind2 : kind1;
  published_kind2_ = swap ? kind1 : kind2;
  const int count = (tag1.length() == 0 ? 0 : 1) + (tag2.length() == 0 ? 0 : 1);
  published_count_ = count;
  if (published_tag1_ != old_tag1 || published_tag2_ != old_tag2 ||
      published_kind1_ != old_kind1 || published_kind2_ != old_kind2 ||
      published_count_ != old_count) {
    ++revision_;
  }

  if (count != last_count_) {
    log_.info("READER", "Tag count %d -> %d (tag1=%s/%s tag2=%s/%s poll=%.1fms)",
              last_count_, count,
              published_tag1_.length() == 0 ? "none" : published_tag1_.c_str(),
              published_kind1_.c_str(),
              published_tag2_.length() == 0 ? "none" : published_tag2_.c_str(),
              published_kind2_.c_str(), poll_ms_);
    last_count_ = count;
  }
}

void ReaderService::logHex(const char* label, const uint8_t* data, size_t length) {
  String out;
  char byte[4];
  for (size_t i = 0; i < length; ++i) {
    snprintf(byte, sizeof(byte), "%02X", data[i]);
    if (out.length() > 0) {
      out += ' ';
    }
    out += byte;
  }
  log_.info("READER", "%s (%u): %s", label, static_cast<unsigned>(length),
            out.c_str());
}

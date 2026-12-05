#include "reader.h"

#include <string.h>

#include "counter_store.h"
#include "log.h"
#include "slots.h"
#include "state_lock.h"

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
// 0.13.28 tested MxRtyPassiveActivation=1. This controller still ACKed and
// then returned no frame at rest, so the finite-retry parameter does not make
// the empty-field poll return NbTg=0 here. Per the coordinator's fallback, the
// command keeps its proven two-byte form and silence is treated as a
// zero-target read. 0.13.32 polls continuously and allows 600 ms, which covers
// the observed 147-335 ms tag responses with room for a tag placed mid-window.
constexpr uint32_t RESPONSE_WAIT_MS = 600;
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
                        "mode 0, MaxTg %u, continuous poll, response window %lu "
                        "ms, hold %lu ms)",
              kPinSck, kPinMosi, kPinMiso, kPinCs, MAX_TARGETS,
              static_cast<unsigned long>(RESPONSE_WAIT_MS),
              static_cast<unsigned long>(TAG_HOLD_MS));
  } else {
    log_.error("READER", "PN532 not responding; will retry every 5 s");
  }
}

bool ReaderService::initialize() {
  ++init_attempts_;
  bool version_ok = false;
  for (int attempt = 0; attempt < 3 && !version_ok; ++attempt) {
    version_ok = getFirmwareVersionBlocking();
    if (!version_ok) {
      log_.warn("READER", "GetFirmwareVersion attempt %d failed", attempt + 1);
      delay(100);
    }
  }
  bool sam_ok = false;
  if (version_ok) {
    for (int attempt = 0; attempt < 3 && !sam_ok; ++attempt) {
      sam_ok = samConfigurationBlocking();
      if (!sam_ok) {
        log_.warn("READER", "SAMConfiguration attempt %d failed", attempt + 1);
        delay(100);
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

String ReaderService::tag1() const {
  StateGuard guard(__FILE__, __LINE__);
  return published_tag1_;
}

String ReaderService::tag2() const {
  StateGuard guard(__FILE__, __LINE__);
  return published_tag2_;
}

String ReaderService::kind1() const {
  StateGuard guard(__FILE__, __LINE__);
  return published_kind1_;
}

String ReaderService::kind2() const {
  StateGuard guard(__FILE__, __LINE__);
  return published_kind2_;
}

void ReaderService::setEnabled(bool enabled) {
  StateGuard guard(__FILE__, __LINE__);
  if (enabled_ == enabled) {
    return;
  }
  enabled_ = enabled;
  // The reader task owns the PN532 state machine. This hook only flips the
  // flag; the task's disabled branch parks the state machine on its next pass,
  // so a web request cannot write state_ while a poll is in flight.
  if (!enabled_) {
    log_.warn("READER", "reader stopped by test hook; tags age out after %lu ms",
              static_cast<unsigned long>(TAG_HOLD_MS));
  } else {
    log_.warn("READER", "reader started by test hook");
  }
}

void ReaderService::inject(const String& tag1, const String& tag2,
                           uint32_t hold_ms) {
  StateGuard guard(__FILE__, __LINE__);
  injected_tag1_ = tag1;
  injected_tag2_ = tag2;
  injected_until_ = millis() + (hold_ms == 0 ? 3000 : hold_ms);
  log_.warn("READER", "test hook injected tags '%s' / '%s' for %lu ms",
            tag1.c_str(), tag2.c_str(),
            static_cast<unsigned long>(hold_ms == 0 ? 3000 : hold_ms));
}

void ReaderService::clearInjected() {
  StateGuard guard(__FILE__, __LINE__);
  injected_tag1_ = "";
  injected_tag2_ = "";
  injected_until_ = 0;
  log_.warn("READER", "test hook injection cleared");
}

bool ReaderService::isPresent(const String& uid) const {
  StateGuard guard(__FILE__, __LINE__);
  if (uid.length() == 0) {
    return false;
  }
  return debounced_[0] == uid || debounced_[1] == uid;
}

void ReaderService::startPoll() {
  observed_.clear();
  poll_start_ms_ = millis();
  retried_ = false;
  beginCommand();
}

void ReaderService::beginCommand() {
  // MaxTg=2, BrTy=ISO14443A/106k. MxRty is omitted: the proven 0.11.2 form.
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
  uint8_t sum = PN532_HOST_TO_PN532 + PN532_COMMAND_IN_LIST_PASSIVE_TARGET;
  for (size_t i = 0; i < sizeof(data); ++i) {
    frame[7 + i] = data[i];
    sum += data[i];
  }
  frame[7 + sizeof(data)] = static_cast<uint8_t>(~sum + 1);
  frame[8 + sizeof(data)] = PN532_POSTAMBLE;

  spiWrite(frame, 9 + sizeof(data));
  command_sent_ms_ = millis();
  state_ = State::WaitAck;
  ack_attempt_ = 0;
  uint32_t now = millis();
  ack_deadline_ms_ = now + ACK_WAIT_MS;
  state_deadline_ms_ = now;
  next_status_ms_ = now;  // first status check immediately, then every 5 ms
}

void ReaderService::failPoll() {
  if (!retried_) {
    retried_ = true;
    spiRealign();
    state_ = State::RetryWait;
    retry_at_ms_ = millis() + 2;
    return;
  }
  finishPoll(false);
}

void ReaderService::forcePollFailures(uint32_t count) {
  StateGuard guard(__FILE__, __LINE__);
  forced_failures_ = count;
  log_.warn("READER", "test hook: forcing %lu poll failure(s)",
            static_cast<unsigned long>(count));
}

void ReaderService::finishPoll(bool ok) {
  poll_finished_ = true;
  ++polls_;
  Counters.inc("polls");
  if (!ok) {
    ++failures_;
    ++consecutive_failures_;
    log_.warn("READER", "InListPassiveTarget failed after retry (%lu in a row)",
              static_cast<unsigned long>(consecutive_failures_));
  } else {
    ++successes_;
    consecutive_failures_ = 0;
  }
  poll_ms_ = static_cast<float>(millis() - poll_start_ms_);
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

  // Continuous polling: no inter-poll gap once a poll completes. A true
  // transport/parse failure gets a 10 ms breather so a wedged controller
  // cannot busy-loop; empty-field silence is a success and starts the next
  // poll immediately. A no-tag poll spends the 600 ms window waiting, not
  // spinning, because the task still delays 1 ms per pass.
  next_poll_ms_ = millis() + (ok ? 0 : 10);
  state_ = State::Idle;
}

void ReaderService::recoverReader() {
  log_.warn("READER",
            "%lu consecutive poll failures; re-running PN532 wake/SAM sequence",
            static_cast<unsigned long>(consecutive_failures_));
  // Same wake probe as begin(): this board has no reset pin, so the CS toggle
  // is the only way to nudge the controller back to its command interface.
  digitalWrite(kPinCs, LOW);
  delay(10);
  digitalWrite(kPinCs, HIGH);
  delay(50);

  const bool ok = initialize();
  ++recoveries_;
  consecutive_failures_ = 0;
  retried_ = false;
  state_ = State::Idle;
  initialized_ = ok;
  next_poll_ms_ = millis() + (ok ? 0 : 1000);
  next_init_ms_ = millis() + 5000;
  if (ok) {
    log_.info("READER", "reader recovered in place (recovery %lu)",
              static_cast<unsigned long>(recoveries_));
  } else {
    log_.error("READER",
               "reader recovery failed (recovery %lu); retrying every 5 s",
               static_cast<unsigned long>(recoveries_));
  }
}

void ReaderService::loop() {
  if (!initialized_) {
    if (static_cast<int32_t>(millis() - next_init_ms_) >= 0) {
      initialized_ = initialize();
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
      if (static_cast<int32_t>(now - next_status_ms_) < 0) {
        break;
      }
      next_status_ms_ = now + 5;
      if ((spiStatus() & 0x01) != 0) {
        uint8_t ack[6] = {0};
        readWindow(ack, sizeof(ack));
        if (isAck(ack)) {
          const uint32_t ack_ms = millis() - command_sent_ms_;
          if (ack_ms > max_ack_ms_) {
            max_ack_ms_ = ack_ms;
          }
          state_ = State::WaitResponse;
          state_deadline_ms_ = now + RESPONSE_WAIT_MS;
          next_status_ms_ = now;
          retry_at_ms_ = now;
          break;
        }
        ++ack_attempt_;
        if (ack_attempt_ >= 3) {
          ++ack_failures_;
          failPoll();
          break;
        }
        ack_deadline_ms_ = now + ACK_WAIT_MS;
        break;
      }
      if (static_cast<int32_t>(now - ack_deadline_ms_) >= 0) {
        ++ack_attempt_;
        if (ack_attempt_ >= 3) {
          ++ack_failures_;
          failPoll();
          break;
        }
        ack_deadline_ms_ = now + ACK_WAIT_MS;
      }
      break;

    case State::WaitResponse:
      if (static_cast<int32_t>(now - next_status_ms_) < 0) {
        break;
      }
      next_status_ms_ = now + 5;
      if ((spiStatus() & 0x01) != 0) {
        uint8_t buffer[64] = {0};
        readWindow(buffer, sizeof(buffer));
        uint8_t response[64];
        size_t response_len = 0;
        if (!parseFrame(buffer, sizeof(buffer), PN532_RESPONSE_IN_LIST_PASSIVE_TARGET,
                        response, sizeof(response), response_len)) {
          ++parse_failures_;
          failPoll();
          break;
        }
        {
          const uint32_t response_ms = millis() - command_sent_ms_;
          if (response_ms > max_response_ms_) {
            max_response_ms_ = response_ms;
          }
        }
        observed_.clear();
        finishPoll(parseTargets(response, response_len));
      } else if (static_cast<int32_t>(now - state_deadline_ms_) >= 0) {
        ++response_timeouts_;
        // ACK-but-no-response is the PN532's empty-field silence, not a
        // transport failure. Treat it as a zero-target read so it never
        // increments failures or triggers SAM recovery. 0.13.28 proved that
        // MxRty=1 does not make this controller return NbTg=0, so the
        // two-byte command plus this zero-target fallback is the steady state.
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
  StateGuard guard(__FILE__, __LINE__);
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
  StateGuard guard(__FILE__, __LINE__);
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

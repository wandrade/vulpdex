#include "pn532_multi.h"

#include "esphome/core/hal.h"
#include "esphome/core/log.h"

#include <cstdio>
#include <cstring>

namespace esphome {
namespace pn532_multi {

static const char *const TAG = "pn532_multi";

// PN532 frame markers and host/PN532 transfer direction.
static const uint8_t PN532_PREAMBLE = 0x00;
static const uint8_t PN532_STARTCODE1 = 0x00;
static const uint8_t PN532_STARTCODE2 = 0xFF;
static const uint8_t PN532_POSTAMBLE = 0x00;
static const uint8_t PN532_HOST_TO_PN532 = 0xD4;
static const uint8_t PN532_PN532_TO_HOST = 0xD5;

// Commands used by this component.
static const uint8_t PN532_COMMAND_GET_FIRMWARE_VERSION = 0x02;
static const uint8_t PN532_COMMAND_SAM_CONFIGURATION = 0x14;
static const uint8_t PN532_COMMAND_IN_LIST_PASSIVE_TARGET = 0x4A;

// Presence hysteresis. A tag stays published for this long after its last
// successful read, which absorbs one or two missed polls.
static const uint32_t TAG_HOLD_MS = 1500;
static const uint8_t MAX_TARGETS = 2;

static bool is_ack_(const uint8_t *buffer) {
  return buffer[0] == 0x00 && buffer[1] == 0x00 && buffer[2] == 0xFF &&
         buffer[3] == 0x00 && buffer[4] == 0xFF && buffer[5] == 0x00;
}

void PN532Multi::setup() {
  this->spi_setup();

  // SPI wake probe: assert CS, hold it low briefly, then release. This build
  // has no reset pin, so the CS toggle plus the retries below are the only
  // recovery path.
  this->enable();
  delay(10);
  this->disable();
  delay(100);

  bool version_ok = false;
  for (int attempt = 0; attempt < 3 && !version_ok; attempt++) {
    version_ok = this->get_firmware_version_();
    if (!version_ok) {
      ESP_LOGW(TAG, "GetFirmwareVersion attempt %d failed", attempt + 1);
      delay(100);
    }
  }

  bool sam_ok = false;
  if (version_ok) {
    for (int attempt = 0; attempt < 3 && !sam_ok; attempt++) {
      sam_ok = this->sam_configuration_();
      if (!sam_ok) {
        ESP_LOGW(TAG, "SAMConfiguration attempt %d failed", attempt + 1);
        delay(100);
      }
    }
  }

  if (!version_ok) {
    ESP_LOGE(TAG, "No response to GetFirmwareVersion");
    this->mark_failed();
    return;
  }
  if (!sam_ok) {
    ESP_LOGE(TAG, "SAMConfiguration failed");
    this->mark_failed();
    return;
  }
}

void PN532Multi::dump_config() {
  ESP_LOGCONFIG(TAG, "PN532 multi-target reader (SPI):");
  LOG_SPI_DEVICE(this);
  ESP_LOGCONFIG(TAG, "  Update interval: %u ms", this->get_update_interval());
  ESP_LOGCONFIG(TAG, "  Presence hold: %u ms", TAG_HOLD_MS);
}

void PN532Multi::update() {
  const uint32_t start = micros();
  std::vector<std::string> tags;
  bool ok = this->read_passive_targets_(tags);
  if (!ok) {
    this->spi_realign_();
    delay(2);
    ok = this->read_passive_targets_(tags);
  }
  if (!ok) {
    ESP_LOGW(TAG, "InListPassiveTarget failed");
  }

  this->apply_debounce_(ok ? tags : std::vector<std::string>{});
  const float poll_ms = (micros() - start) / 1000.0f;

  const std::string &tag1 = this->debounced_[0];
  const std::string &tag2 = this->debounced_[1];
  const int count = (tag1.empty() ? 0 : 1) + (tag2.empty() ? 0 : 1);
  if (count != this->last_count_) {
    ESP_LOGD(TAG, "Tag count %d -> %d (tag1=%s tag2=%s poll=%.1fms)", this->last_count_,
             count, tag1.empty() ? "none" : tag1.c_str(),
             tag2.empty() ? "none" : tag2.c_str(), poll_ms);
    this->last_count_ = count;
  }

  this->fire_tags_(tag1, tag2, poll_ms);
}

bool PN532Multi::get_firmware_version_() {
  uint8_t response[8];
  size_t response_len = 0;
  const bool detailed = this->detailed_pending_;
  this->detailed_pending_ = false;
  this->detailed_log_ = detailed;
  this->detailed_poll_count_ = 0;
  const bool ok = this->send_command_(PN532_COMMAND_GET_FIRMWARE_VERSION, nullptr, 0,
                                      response, &response_len, sizeof(response));
  this->detailed_log_ = false;
  if (!ok) {
    return false;
  }
  if (response_len < 4) {
    ESP_LOGW(TAG, "Short firmware version response (%u bytes)", (unsigned) response_len);
    return false;
  }
  ESP_LOGI(TAG, "PN532 firmware: IC=0x%02X version=%u.%u support=0x%02X", response[0],
           response[1], response[2], response[3]);
  return true;
}

bool PN532Multi::sam_configuration_() {
  // Mode 0x01: normal. Timeout 0x14: 20 * 50 ms. Third byte 0x00: the
  // module's interrupt output stays disabled. Readiness is polled from the
  // SPI status byte.
  const uint8_t data[] = {0x01, 0x14, 0x00};
  uint8_t response[8];
  size_t response_len = 0;
  const bool detailed = this->detailed_sam_pending_;
  this->detailed_sam_pending_ = false;
  this->detailed_log_ = detailed;
  this->detailed_poll_count_ = 0;
  const bool ok = this->send_command_(PN532_COMMAND_SAM_CONFIGURATION, data, sizeof(data),
                                      response, &response_len, sizeof(response));
  this->detailed_log_ = false;
  return ok;
}

bool PN532Multi::read_passive_targets_(std::vector<std::string> &tags) {
  tags.clear();

  // MaxTg = 2, BrTy = 0x00 (ISO 14443 A, 106 kbps). The PN532 runs the
  // target selection and returns each target's UID in one response.
  const uint8_t data[] = {MAX_TARGETS, 0x00};
  uint8_t response[64];
  size_t response_len = 0;
  if (!this->send_command_(PN532_COMMAND_IN_LIST_PASSIVE_TARGET, data, sizeof(data), response,
                           &response_len, sizeof(response))) {
    return false;
  }
  if (response_len < 1) {
    return false;
  }

  const uint8_t targets = response[0];
  size_t pos = 1;
  for (uint8_t i = 0; i < targets && i < MAX_TARGETS; i++) {
    // Tg, SENS_RES (2), SEL_RES, NFCIDLength, NFCID.
    if (pos + 5 > response_len) {
      ESP_LOGW(TAG, "Truncated target block at offset %u", (unsigned) pos);
      break;
    }
    pos += 1;  // Tg
    pos += 2;  // SENS_RES
    pos += 1;  // SEL_RES
    const uint8_t uid_len = response[pos++];
    if (uid_len != 4 && uid_len != 7 && uid_len != 10) {
      ESP_LOGW(TAG, "Unsupported NFCID length %u", uid_len);
      break;
    }
    if (pos + uid_len > response_len) {
      ESP_LOGW(TAG, "Truncated NFCID at offset %u", (unsigned) pos);
      break;
    }
    std::string uid;
    this->format_uid_(&response[pos], uid_len, uid);
    tags.push_back(uid);
    pos += uid_len;
  }
  return true;
}

void PN532Multi::format_uid_(const uint8_t *uid, size_t length, std::string &out) {
  out.clear();
  char byte[3];
  for (size_t i = 0; i < length; i++) {
    if (i != 0) {
      out += '-';
    }
    snprintf(byte, sizeof(byte), "%02X", uid[i]);
    out += byte;
  }
}

// PN532 SPI transaction (UM0701-02 section 6.2.5):
//   data write: CS low, 0x01, frame, CS high
//   status:     CS low, 0x02, read 1 byte (bit 0 = RDY), CS high
//   data read:  CS low, 0x03, read frame, CS high
//
// Frame: 00 00 FF LEN LCS D4 CMD DATA... DCS 00.
// ACK:   00 00 FF 00 FF 00, exactly 6 bytes.
// The 0x03 read clocks 0x00 dummy bytes on MOSI. The fixed 64-byte read starts
// at the frame preamble and the parser ignores the padding after the frame.
bool PN532Multi::spi_write_(const uint8_t *data, size_t length) {
  this->enable();
  delay(2);
  this->write_byte(0x01);
  this->write_array(data, length);
  this->disable();
  return true;
}

uint8_t PN532Multi::spi_status_() {
  this->enable();
  this->write_byte(0x02);
  const uint8_t status = this->read_byte();
  this->disable();
  return status;
}

bool PN532Multi::wait_ready_(uint32_t timeout_ms) {
  const uint32_t start = millis();
  while (millis() - start < timeout_ms) {
    uint8_t status = this->spi_status_();
    if (this->detailed_log_ && this->detailed_poll_count_ == 0) {
      const uint8_t status2 = this->spi_status_();
      ESP_LOGW(TAG, "status double: first=0x%02X second=0x%02X", status, status2);
      status = status2;
    }
    if (this->detailed_log_) {
      if (this->detailed_poll_count_ < 30 ||
          (this->detailed_poll_count_ % 20) == 0) {
        ESP_LOGW(TAG, "status poll: raw=0x%02X RDY=%u", status,
                 (unsigned) (status & 0x01));
      }
      this->detailed_poll_count_++;
    }
    if ((status & 0x01) != 0) {
      return true;
    }
    delay(5);
  }
  return false;
}

bool PN532Multi::read_ack_() {
  // The ACK payload is exactly 6 bytes. The 0x03 data-read command is sent
  // first, then the six ACK bytes are clocked in.
  for (int attempt = 0; attempt < 3; attempt++) {
    if (!this->wait_ready_(10)) {
      continue;
    }
    uint8_t ack[6] = {0};
    this->enable();
    delay(2);
    this->write_byte(0x03);
    this->read_array(ack, sizeof(ack));
    this->disable();
    if (this->detailed_log_) {
      this->log_hex_("ACK (6)", ack, sizeof(ack));
    }
    if (is_ack_(ack)) {
      return true;
    }
    delay(5);
  }
  return false;
}

bool PN532Multi::send_command_(uint8_t command, const uint8_t *data, size_t data_len,
                               uint8_t *response, size_t *response_len,
                               size_t response_capacity) {
  if (data_len > 32) {
    return false;
  }

  uint8_t frame[64];
  const uint8_t len = static_cast<uint8_t>(2 + data_len);  // TFI + command + data, not DCS
  frame[0] = PN532_PREAMBLE;
  frame[1] = PN532_STARTCODE1;
  frame[2] = PN532_STARTCODE2;
  frame[3] = len;
  frame[4] = static_cast<uint8_t>(~len + 1);
  frame[5] = PN532_HOST_TO_PN532;
  frame[6] = command;
  uint8_t sum = PN532_HOST_TO_PN532 + command;
  for (size_t i = 0; i < data_len; i++) {
    frame[7 + i] = data[i];
    sum += data[i];
  }
  frame[7 + data_len] = static_cast<uint8_t>(~sum + 1);
  frame[8 + data_len] = PN532_POSTAMBLE;
  const size_t frame_len = 9 + data_len;

  if (this->detailed_log_) {
    this->log_hex_("TX frame", frame, frame_len);
  }

  if (!this->spi_write_(frame, frame_len)) {
    ESP_LOGW(TAG, "SPI write failed for command 0x%02X", command);
    return false;
  }
  if (!this->read_ack_()) {
    ESP_LOGW(TAG, "No ACK for command 0x%02X", command);
    this->spi_realign_();
    return false;
  }

  if (!this->read_response_(command, response, response_len, response_capacity)) {
    ESP_LOGW(TAG, "Timeout waiting for a valid response to 0x%02X", command);
    this->spi_realign_();
    return false;
  }

  return true;
}

bool PN532Multi::read_response_(uint8_t command, uint8_t *response,
                                size_t *response_len, size_t response_capacity) {
  if (!this->wait_ready_(150)) {
    if (this->detailed_log_) {
      ESP_LOGW(TAG, "No RDY before the response");
    }
    return false;
  }

  this->enable();
  delay(2);
  this->write_byte(0x03);

  uint8_t buffer[64] = {0};
  this->read_array(buffer, sizeof(buffer));
  this->disable();

  if (this->detailed_log_) {
    this->log_hex_("response window (64)", buffer, sizeof(buffer));
  }
  return this->parse_frame_(buffer, sizeof(buffer), command + 1, response, response_len,
                            response_capacity);
}

void PN532Multi::spi_realign_() {
  // Leave data-read mode by clocking a dummy byte with chip select asserted,
  // through the normal SPI write path. Clocking with CS high does nothing and
  // crashed the SPI device in an earlier build.
  const uint8_t dummy[2] = {0x00, 0x00};
  this->spi_write_(dummy, sizeof(dummy));
  delay(2);
}

void PN532Multi::log_hex_(const char *label, const uint8_t *data, size_t length) {
  std::string out;
  char byte[4];
  for (size_t i = 0; i < length; i++) {
    snprintf(byte, sizeof(byte), "%02X", data[i]);
    if (!out.empty()) {
      out += ' ';
    }
    out += byte;
  }
  ESP_LOGW(TAG, "%s (%u): %s", label, (unsigned) length, out.c_str());
}

bool PN532Multi::parse_frame_(const uint8_t *buffer, size_t length, uint8_t expected_code,
                              uint8_t *response, size_t *response_len,
                              size_t response_capacity) {
  for (size_t i = 0; i + 6 <= length; i++) {
    if (buffer[i] != PN532_PREAMBLE || buffer[i + 1] != PN532_STARTCODE1 ||
        buffer[i + 2] != PN532_STARTCODE2) {
      continue;
    }
    const uint8_t len = buffer[i + 3];
    const uint8_t lcs = buffer[i + 4];
    if (static_cast<uint8_t>(len + lcs) != 0) {
      continue;
    }
    // LEN counts TFI + response code + data. DCS and postamble follow LEN.
    if (i + 6 + len >= length) {
      return false;
    }
    if (buffer[i + 5] != PN532_PN532_TO_HOST) {
      continue;
    }
    if (buffer[i + 6] == 0x7F) {
      const uint8_t error_code = (len >= 3) ? buffer[i + 7] : 0;
      ESP_LOGW(TAG, "PN532 error frame: code=0x%02X", error_code);
      return false;
    }
    if (buffer[i + 6] != expected_code) {
      continue;
    }
    if (len < 2) {
      return false;
    }
    uint8_t sum = 0;
    for (size_t j = 0; j <= len; j++) {
      sum += buffer[i + 5 + j];
    }
    if (sum != 0) {
      return false;
    }
    if (buffer[i + 6 + len] != PN532_POSTAMBLE) {
      return false;
    }
    const size_t data_len = len - 2;
    if (data_len > response_capacity) {
      ESP_LOGW(TAG, "Response data %u exceeds buffer %u", (unsigned) data_len,
               (unsigned) response_capacity);
      return false;
    }
    if (response != nullptr && response_len != nullptr) {
      memcpy(response, &buffer[i + 7], data_len);
      *response_len = data_len;
    }
    return true;
  }
  return false;
}

void PN532Multi::apply_debounce_(const std::vector<std::string> &tags) {
  const uint32_t now = millis();
  bool seen[2] = {false, false};

  for (const auto &tag : tags) {
    for (int i = 0; i < 2; i++) {
      if (this->debounced_[i] == tag) {
        this->present_[i] = true;
        this->last_seen_ms_[i] = now;
        seen[i] = true;
      }
    }
  }

  for (const auto &tag : tags) {
    bool already_held = false;
    for (int i = 0; i < 2; i++) {
      if (this->debounced_[i] == tag) {
        already_held = true;
        break;
      }
    }
    if (already_held) {
      continue;
    }

    int slot = -1;
    for (int i = 0; i < 2; i++) {
      if (this->debounced_[i].empty()) {
        slot = i;
        break;
      }
    }
    if (slot < 0) {
      for (int i = 0; i < 2; i++) {
        if (!seen[i] && now - this->last_seen_ms_[i] >= TAG_HOLD_MS) {
          slot = i;
          break;
        }
      }
    }
    if (slot < 0) {
      continue;
    }
    this->debounced_[slot] = tag;
    this->present_[slot] = true;
    this->last_seen_ms_[slot] = now;
    seen[slot] = true;
  }

  for (int i = 0; i < 2; i++) {
    if (this->present_[i] && !seen[i] && now - this->last_seen_ms_[i] >= TAG_HOLD_MS) {
      this->debounced_[i].clear();
      this->present_[i] = false;
      this->last_seen_ms_[i] = 0;
    }
  }

  // Keep the first slot occupied when only the second tag remains, so tag1 is
  // always the first live tag.
  if (this->debounced_[0].empty() && !this->debounced_[1].empty()) {
    this->debounced_[0] = this->debounced_[1];
    this->last_seen_ms_[0] = this->last_seen_ms_[1];
    this->present_[0] = this->present_[1];
    this->debounced_[1].clear();
    this->present_[1] = false;
    this->last_seen_ms_[1] = 0;
  }
}

void PN532Multi::fire_tags_(const std::string &tag1, const std::string &tag2,
                            float poll_ms) {
  for (auto *trigger : this->on_tags_triggers_) {
    trigger->trigger(tag1, tag2, poll_ms);
  }
}

}  // namespace pn532_multi
}  // namespace esphome

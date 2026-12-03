#pragma once

#include "esphome/core/component.h"
#include "esphome/core/automation.h"
#include "esphome/components/spi/spi.h"

#include <string>
#include <vector>

namespace esphome {
namespace pn532_multi {

class PN532Multi;
class TagTrigger;

class PN532Multi final : public PollingComponent,
                         public spi::SPIDevice<spi::BIT_ORDER_LSB_FIRST,
                                                spi::CLOCK_POLARITY_LOW,
                                                spi::CLOCK_PHASE_LEADING,
                                                spi::DATA_RATE_1MHZ> {
 public:
  void setup() override;
  void update() override;
  void dump_config() override;
  float get_setup_priority() const override { return setup_priority::HARDWARE; }

  void add_on_tags_trigger(TagTrigger *trigger) {
    this->on_tags_triggers_.push_back(trigger);
  }

 protected:
  bool spi_write_(const uint8_t *data, size_t length);
  uint8_t spi_status_();
  bool wait_ready_(uint32_t timeout_ms);
  bool read_ack_();
  bool read_response_(uint8_t command, uint8_t *response, size_t *response_len,
                      size_t response_capacity);
  void spi_realign_();
  bool send_command_(uint8_t command, const uint8_t *data, size_t data_len,
                     uint8_t *response, size_t *response_len,
                     size_t response_capacity);
  bool parse_frame_(const uint8_t *buffer, size_t length, uint8_t expected_code,
                    uint8_t *response, size_t *response_len,
                    size_t response_capacity);
  bool sam_configuration_();
  bool get_firmware_version_();
  bool read_passive_targets_(std::vector<std::string> &tags);
  void format_uid_(const uint8_t *uid, size_t length, std::string &out);
  void apply_debounce_(const std::vector<std::string> &tags);
  void fire_tags_(const std::string &tag1, const std::string &tag2,
                  float poll_ms);
  void log_hex_(const char *label, const uint8_t *data, size_t length);

  std::vector<TagTrigger *> on_tags_triggers_;

  std::string debounced_[2];
  uint32_t last_seen_ms_[2]{0, 0};
  bool present_[2]{false, false};
  int last_count_{-1};

  // TEMPORARY DIAGNOSTIC: detailed logging for one GetFirmwareVersion.
  bool detailed_log_{false};
  bool detailed_pending_{true};
  bool detailed_sam_pending_{true};
  uint32_t detailed_poll_count_{0};
};

class TagTrigger : public Trigger<std::string, std::string, float> {
 public:
  explicit TagTrigger(PN532Multi *parent) { parent->add_on_tags_trigger(this); }
};

}  // namespace pn532_multi
}  // namespace esphome

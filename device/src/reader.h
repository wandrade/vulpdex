#pragma once

#include <Arduino.h>
#include <SPI.h>

#include <vector>

#include "json_util.h"

class LogService;
class SlotStore;








class ReaderService {
 public:
  using SightingCallback = void (*)(const String& uid, void* context);

  explicit ReaderService(LogService& log)
      : log_(log), spi_settings_(1000000, LSBFIRST, SPI_MODE0) {}

  void begin(SlotStore* slots);
  void loop();

  void setEnabled(bool enabled);
  bool enabled() const { return enabled_; }
  bool initialized() const { return initialized_; }
  bool initFailed() const { return !initialized_ && init_attempts_ > 0; }

  
  
  String tag1() const;
  String tag2() const;
  String kind1() const;
  String kind2() const;
  int count() const { return published_count_; }
  float pollMs() const { return poll_ms_; }
  uint32_t polls() const { return polls_; }
  
  
  
  uint32_t successes() const { return successes_; }
  uint32_t failures() const { return failures_; }
  uint32_t initAttempts() const { return init_attempts_; }
  
  
  
  uint32_t consecutiveFailures() const { return consecutive_failures_; }
  uint32_t recoveries() const { return recoveries_; }
  
  
  
  
  bool transactionActive() const { return state_ != State::Idle; }
  
  
  bool takePollFinished() {
    if (!poll_finished_) {
      return false;
    }
    poll_finished_ = false;
    return true;
  }
  uint32_t ackFailures() const { return ack_failures_; }
  uint32_t responseTimeouts() const { return response_timeouts_; }
  uint32_t parseFailures() const { return parse_failures_; }
  uint32_t maxAckMs() const { return max_ack_ms_; }
  uint32_t maxResponseMs() const { return max_response_ms_; }
  bool isPresent(const String& uid) const;
  
  
  uint32_t revision() const { return revision_; }

  
  
  
  void inject(const String& tag1, const String& tag2, uint32_t hold_ms);
  void clearInjected();
  
  
  void forcePollFailures(uint32_t count);

  void setSightingCallback(SightingCallback callback, void* context) {
    sighting_callback_ = callback;
    sighting_context_ = context;
  }

 private:
  static constexpr uint32_t kStallRecoveryThreshold = 5;
  enum class State : uint8_t { Idle, WaitAck, WaitResponse, RetryWait };

  
  bool spiWrite(const uint8_t* data, size_t length);
  uint8_t spiStatus();
  bool waitReadyBlocking(uint32_t timeout_ms);
  bool readAckBlocking();
  bool readWindow(uint8_t* buffer, size_t length);
  bool readResponseBlocking(uint8_t expected_code, uint8_t* response,
                            size_t capacity, size_t& response_len);
  bool sendCommandBlocking(uint8_t command, const uint8_t* data, size_t data_len,
                           uint8_t* response, size_t capacity,
                           size_t& response_len);
  bool parseFrame(const uint8_t* buffer, size_t length, uint8_t expected_code,
                  uint8_t* response, size_t capacity, size_t& response_len);
  void spiRealign();
  bool getFirmwareVersionBlocking();
  bool samConfigurationBlocking();
  bool initialize();
  static void formatUid(const uint8_t* uid, size_t length, String& out);

  
  void startPoll();
  void beginCommand();
  void failPoll();
  void finishPoll(bool ok);
  bool parseTargets(const uint8_t* response, size_t response_len);
  void applyDebounce(const std::vector<String>& tags);
  void publish();
  String kindOf(const String& uid) const;
  void logHex(const char* label, const uint8_t* data, size_t length);
  
  
  
  void recoverReader();

  LogService& log_;
  SlotStore* slots_ = nullptr;
  SPISettings spi_settings_;

  bool initialized_ = false;
  bool enabled_ = true;
  uint32_t init_attempts_ = 0;
  uint32_t next_init_ms_ = 0;

  State state_ = State::Idle;
  uint32_t next_poll_ms_ = 0;
  uint32_t poll_start_ms_ = 0;
  uint32_t state_deadline_ms_ = 0;
  
  
  
  
  uint32_t next_status_ms_ = 0;
  volatile bool poll_finished_ = false;
  uint32_t retry_at_ms_ = 0;
  uint32_t ack_deadline_ms_ = 0;
  uint8_t ack_attempt_ = 0;
  bool retried_ = false;
  uint32_t polls_ = 0;
  uint32_t successes_ = 0;
  uint32_t failures_ = 0;
  uint32_t consecutive_failures_ = 0;
  uint32_t recoveries_ = 0;
  uint32_t ack_failures_ = 0;
  uint32_t response_timeouts_ = 0;
  uint32_t parse_failures_ = 0;
  uint32_t max_ack_ms_ = 0;
  uint32_t max_response_ms_ = 0;
  uint32_t command_sent_ms_ = 0;
  uint32_t forced_failures_ = 0;
  float poll_ms_ = 0;

  std::vector<String> observed_;
  std::vector<String> newly_seen_;

  String debounced_[2];
  uint32_t last_seen_ms_[2] = {0, 0};
  bool present_[2] = {false, false};
  int last_count_ = -1;

  String injected_tag1_;
  String injected_tag2_;
  uint32_t injected_until_ = 0;

  String published_tag1_;
  String published_tag2_;
  String published_kind1_ = "none";
  String published_kind2_ = "none";
  int published_count_ = 0;
  uint32_t revision_ = 0;

  SightingCallback sighting_callback_ = nullptr;
  void* sighting_context_ = nullptr;
};

#pragma once

#include <Arduino.h>
#include <SPI.h>

#include <vector>

#include "json_util.h"

class LogService;
class SlotStore;

// PN532 SPI reader, ported from the proven ESPHome component
// firmware/components/pn532_multi. The protocol behaviour is kept exactly:
// frame LEN = data+3, DCS over TFI+CMD+DATA, 6-byte ACK (three 10 ms attempts),
// 150 ms response wait, 64-byte read window, InListPassiveTarget MaxTg=2 /
// BrTy 0x00, 4/7/10-byte uppercase hyphenated UIDs, 200 ms poll and a 1500 ms
// per-tag presence hold renewed on every sighting. The runtime transaction is a
// state machine so no wait blocks the cooperative loop.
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

  // Publish-state readers are value snapshots: the reader task owns the
  // strings and may publish while the loop task or a web handler reads them.
  String tag1() const;
  String tag2() const;
  String kind1() const;
  String kind2() const;
  int count() const { return published_count_; }
  float pollMs() const { return poll_ms_; }
  uint32_t polls() const { return polls_; }
  // Successful polls. The tag handler uses this to treat the first successful
  // publication as pre-existing state: state triggers must not fire for tags
  // already resting on the antenna at boot.
  uint32_t successes() const { return successes_; }
  uint32_t failures() const { return failures_; }
  uint32_t initAttempts() const { return init_attempts_; }
  // Phase 10 stall recovery counters. A failed poll already retries once; a
  // run of kStallRecoveryThreshold consecutive failures re-runs the PN532
  // wake/SAM sequence in place instead of waiting for a reboot.
  uint32_t consecutiveFailures() const { return consecutive_failures_; }
  uint32_t recoveries() const { return recoveries_; }
  // The reader task services the SPI state machine every 1 ms and runs the tag
  // layer only when no transaction is in flight. These counters identify
  // whether a failure came from the ACK phase, the response timeout or frame
  // parsing, and record the worst observed latencies.
  bool transactionActive() const { return state_ != State::Idle; }
  // True once after each completed poll. The reader task runs the tag layer
  // in that window, then starts the next continuous poll.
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
  // Monotonic change counter bumped when the published tag set or kinds
  // change. The MQTT bridge uses it as the state change hook (no REST polling).
  uint32_t revision() const { return revision_; }

  // Test hooks. inject() makes the reader behave as if those tags are on the
  // antenna for hold_ms; clearInjected() removes them. Both are exposed only
  // through the marked debug endpoints.
  void inject(const String& tag1, const String& tag2, uint32_t hold_ms);
  void clearInjected();
  // Force the next N polls to fail so the stall-recovery path can be tested
  // without unplugging the PN532.
  void forcePollFailures(uint32_t count);

  void setSightingCallback(SightingCallback callback, void* context) {
    sighting_callback_ = callback;
    sighting_context_ = context;
  }

 private:
  static constexpr uint32_t kStallRecoveryThreshold = 5;
  enum class State : uint8_t { Idle, WaitAck, WaitResponse, RetryWait };

  // Low-level protocol, ported from pn532_multi.cpp.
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

  // Runtime state machine.
  void startPoll();
  void beginCommand();
  void failPoll();
  void finishPoll(bool ok);
  bool parseTargets(const uint8_t* response, size_t response_len);
  void applyDebounce(const std::vector<String>& tags);
  void publish();
  String kindOf(const String& uid) const;
  void logHex(const char* label, const uint8_t* data, size_t length);
  // Phase 10: re-run the wake probe and SAM configuration in place after a
  // run of consecutive poll failures. Blocking for a few hundred ms; this is
  // a recovery path, not the steady-state loop.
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
  // Status polls are spaced like the proven blocking wait_ready_ (delay(5)),
  // not hammered every loop pass. Reading the PN532 status every 1 ms while
  // it is running the RF command delayed or lost the InListPassiveTarget
  // response on the 0.13 reader task.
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

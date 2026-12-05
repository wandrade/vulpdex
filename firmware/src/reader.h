#pragma once

#include <Arduino.h>
#include <SPI.h>

#include <vector>

#include "json_util.h"

class LogService;
class SlotStore;








// pn532 spi tag reader
class ReaderService {
 public:
  using SightingCallback = void (*)(const String& uid, void* context);

  // keep a logger reference and spi settings
  explicit ReaderService(LogService& log)
      : log_(log), spi_settings_(1000000, LSBFIRST, SPI_MODE0) {}

  // attach the slot store and bring up spi
  void begin(SlotStore* slots);
  // advance the non blocking poll state machine
  void loop();

  // test hook: enable or disable polling
  void setEnabled(bool enabled);
  bool enabled() const { return enabled_; }
  bool initialized() const { return initialized_; }

  
  
  // latest debounced tags
  String tag1() const;
  String tag2() const;
  String kind1() const;
  String kind2() const;
  // poll statistics
  int count() const { return published_count_; }
  float pollMs() const { return poll_ms_; }
  uint32_t polls() const { return polls_; }
  // full MaxTg=2 scans issued by the single-target fast path
  uint32_t fullScans() const { return full_scans_; }
  uint32_t fastPolls() const { return fast_polls_; }
  
  
  
  // success and failure counters
  uint32_t successes() const { return successes_; }
  uint32_t failures() const { return failures_; }
  uint32_t initAttempts() const { return init_attempts_; }
  
  
  
  // stall recovery counters
  uint32_t consecutiveFailures() const { return consecutive_failures_; }
  uint32_t recoveries() const { return recoveries_; }
  
  
  
  
  // true while a command exchange is in flight
  bool transactionActive() const { return state_ != State::Idle; }
  
  
  // consume the poll finished flag once
  bool takePollFinished() {
    if (!poll_finished_) {
      return false;
    }
    poll_finished_ = false;
    return true;
  }
  // protocol counters
  uint32_t ackFailures() const { return ack_failures_; }
  uint32_t responseTimeouts() const { return response_timeouts_; }
  uint32_t parseFailures() const { return parse_failures_; }
  uint32_t maxAckMs() const { return max_ack_ms_; }
  uint32_t maxResponseMs() const { return max_response_ms_; }
  // true when the tag is currently debounced
  bool isPresent(const String& uid) const;
  
  
  // bumped whenever the published tags change
  uint32_t revision() const { return revision_; }
  // uptime of the last published tag change, for latency instrumentation
  uint32_t lastChangeMs() const { return last_change_ms_; }

  
  
  
  // test hooks for injected tags and failures
  void inject(const String& tag1, const String& tag2, uint32_t hold_ms);
  void clearInjected();

  // supervisor hook: ask the reader task to re-run wake/SAM safely
  void requestRecovery(const char* reason);
  uint32_t recoveryRequests() const { return recovery_requests_; }
  // fault test: stop starting polls for a bounded window
  void debugStallPolls(uint32_t ms);
  
  
  void forcePollFailures(uint32_t count);

  // callback for each newly seen tag
  void setSightingCallback(SightingCallback callback, void* context) {
    sighting_callback_ = callback;
    sighting_context_ = context;
  }

 private:
  // give up after this many poll failures
  static constexpr uint32_t kStallRecoveryThreshold = 5;
  enum class State : uint8_t { Idle, WaitAck, WaitResponse, RetryWait };

  
  // low level spi and frame helpers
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

  
  // poll lifecycle
  void startPoll();
  uint8_t choosePollTargets();
  void beginCommand();
  void failPoll();
  void finishPoll(bool ok);
  // target parsing and publishing
  bool parseTargets(const uint8_t* response, size_t response_len);
  void applyDebounce(const std::vector<String>& tags);
  void publish();
  String kindOf(const String& uid) const;
  
  
  
  // reinitialize after a stall
  void recoverReader();

  // dependencies
  LogService& log_;
  SlotStore* slots_ = nullptr;
  SPISettings spi_settings_;

  // init state
  bool initialized_ = false;
  bool enabled_ = true;
  uint32_t init_attempts_ = 0;
  uint32_t next_init_ms_ = 0;

  // poll state machine
  State state_ = State::Idle;
  uint32_t next_poll_ms_ = 0;
  uint32_t poll_start_ms_ = 0;
  uint32_t state_deadline_ms_ = 0;
  // fast single-target poll with periodic MaxTg=2 full scans
  uint8_t poll_targets_ = 2;
  uint32_t last_full_scan_ms_ = 0;
  bool full_scan_next_ = false;
  bool poll_timed_out_ = false;
  uint8_t full_scan_retries_ = 0;
  uint32_t full_scans_ = 0;
  uint32_t fast_polls_ = 0;
  
  
  
  
  uint32_t next_status_ms_ = 0;
  volatile bool poll_finished_ = false;
  uint32_t retry_at_ms_ = 0;
  uint32_t ack_deadline_ms_ = 0;
  uint8_t ack_attempt_ = 0;
  bool retried_ = false;
  // poll and protocol counters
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
  volatile bool recovery_requested_ = false;
  volatile uint32_t recovery_requests_ = 0;
  volatile uint32_t debug_stall_until_ = 0;
  float poll_ms_ = 0;

  // observations collected this poll
  std::vector<String> observed_;
  std::vector<String> newly_seen_;

  // debounce buffers
  String debounced_[2];
  uint32_t last_seen_ms_[2] = {0, 0};
  bool present_[2] = {false, false};
  int last_count_ = -1;

  // test injection
  String injected_tag1_;
  String injected_tag2_;
  uint32_t injected_until_ = 0;

  // published state
  String published_tag1_;
  String published_tag2_;
  String published_kind1_ = "none";
  String published_kind2_ = "none";
  int published_count_ = 0;
  uint32_t revision_ = 0;
  volatile uint32_t last_change_ms_ = 0;

  // sighting callback
  SightingCallback sighting_callback_ = nullptr;
  void* sighting_context_ = nullptr;
};

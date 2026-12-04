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

  const String& tag1() const { return published_tag1_; }
  const String& tag2() const { return published_tag2_; }
  const String& kind1() const { return published_kind1_; }
  const String& kind2() const { return published_kind2_; }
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
  // Phase 12: recovery rate limiting and poll timing. recoveriesBlocked counts
  // recovery attempts suppressed by the backoff gate, which is what an extra
  // tag on the antenna must never be able to accumulate.
  uint32_t recoveriesBlocked() const { return recoveries_blocked_; }
  uint32_t pollMaxMs() const { return poll_max_ms_; }
  // Phase 12 diagnostics: why polls fail and how many in-flight transactions
  // were abandoned after a long cooperative stall.
  uint32_t ackFailures() const { return ack_failures_; }
  uint32_t responseTimeouts() const { return response_timeouts_; }
  uint32_t frameErrors() const { return frame_errors_; }
  uint32_t gapsAbandoned() const { return gaps_abandoned_; }
  // Polls where the PN532 ACKed but never returned a target frame. These are
  // completed as successful zero-target reads so a silent controller cannot
  // wedge the reader.
  uint32_t silentPolls() const { return silent_polls_; }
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
  // Drain any response frame left pending by an interrupted transaction. A
  // host pause (an ArduinoOTA connect timeout, a flash erase) can leave the
  // PN532 with a response the old state machine never read; the next command
  // then reads that stale frame instead of its ACK. Draining before a new
  // command is what lets the reader come back without a power cycle.
  void drainPending();
  // Send InRelease (0x52) to stop a stuck InListPassiveTarget. See the
  // implementation for why this is the only command-level recovery.
  void abortPollCommand();
  bool getFirmwareVersionBlocking();
  bool samConfigurationBlocking();
  // Stage the wake/SAM sequence. Boot uses three attempts; an in-place
  // recovery uses one quick attempt so a stuck PN532 cannot hold the loop.
  bool initialize(bool quick = false);
  static void formatUid(const uint8_t* uid, size_t length, String& out);

  // Runtime state machine.
  void startPoll();
  void beginCommand();
  // transport_failure is true only when the PN532 stopped answering (no ACK or
  // no response). A malformed or unexpected frame proves the chip is alive and
  // must not advance the stall-recovery counter: extra RF tags can produce
  // such frames, and they must never trigger a recovery storm.
  void failPoll(bool transport_failure = true);
  void finishPoll(bool ok, bool transport_failure = true);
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
  // Last time loop() was entered. A cooperative stall elsewhere in the main
  // loop (a long HTTP send, a Spotify operation) must not be charged to the
  // PN532 as a poll timeout: doing so churns tags and fires tag events.
  uint32_t last_service_ms_ = 0;
  // Hard per-poll deadline. The state machine normally advances or fails well
  // before this, but the bound guarantees one poll cannot monopolise loop().
  uint32_t poll_deadline_ms_ = 0;
  uint32_t state_deadline_ms_ = 0;
  uint32_t retry_at_ms_ = 0;
  uint32_t ack_deadline_ms_ = 0;
  uint8_t ack_attempt_ = 0;
  bool retried_ = false;
  uint32_t polls_ = 0;
  uint32_t successes_ = 0;
  uint32_t failures_ = 0;
  uint32_t consecutive_failures_ = 0;
  uint32_t recoveries_ = 0;
  uint32_t recoveries_blocked_ = 0;
  uint32_t next_recovery_ms_ = 0;
  uint32_t recovery_backoff_ms_ = 15000;
  uint32_t forced_failures_ = 0;
  float poll_ms_ = 0;
  uint32_t poll_max_ms_ = 0;
  uint32_t ack_failures_ = 0;
  uint32_t response_timeouts_ = 0;
  uint32_t frame_errors_ = 0;
  uint32_t gaps_abandoned_ = 0;
  uint32_t silent_polls_ = 0;
  bool silent_state_ = false;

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

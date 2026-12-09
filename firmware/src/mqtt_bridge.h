#pragma once

#include <Arduino.h>
#include <IPAddress.h>
#include <PubSubClient.h>
#include <WiFiClient.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include "config_store.h"

class Identity;
class LedService;
class LogService;
class NetworkService;
class NotificationService;
class PlaybackController;
class ReaderService;
class Registries;
class SelectionStore;
class SlotStore;
class SpotifyClient;
class TagHandler;

// mqtt bridge for retained state and commands
class MqttBridge {
 public:
  // client buffer and retry timing
  static constexpr uint16_t kBufferSize = 4096;
  static constexpr uint32_t kMinBackoffMs = 1000;
  static constexpr uint32_t kMaxBackoffMs = 30000;
  static constexpr uint32_t kChangeCheckMs = 200;
  static constexpr uint16_t kKeepAliveSec = 15;
  static constexpr uint32_t kBrokerCacheMs = 600000;
  static constexpr uint32_t kTaskStack = 12288;
  static constexpr UBaseType_t kTaskPriority = 1;
  // do not start a publish below this heap floor. The gate is deliberately
  // stricter than MemoryGuard's low threshold so a large state payload never
  // consumes the last block a TLS handshake needs.
  static constexpr uint32_t kPublishMinFree = 28672;
  static constexpr uint32_t kPublishMinLargest = 20480;

  void begin(LogService& log, ConfigStore& config, NetworkService& network,
             Identity& identity, NotificationService& notifications,
             ReaderService& reader, SlotStore& slots, Registries& registries,
             SelectionStore& selections, PlaybackController& playback,
             TagHandler& tag_handler, LedService& led,
             SpotifyClient& spotify);
  // main-loop entry point; all socket work runs in the bridge task
  void loop();

  // report connection state
  const char* stateName() const;

  // react to settings changes without blocking the caller
  void onConfigChanged();

  // release the publish buffer when Spotify needs a TLS handshake; called
  // from the Spotify worker and serviced by the MQTT task
  bool releaseForMemory(uint32_t wait_ms);

  String statusJson();

 private:
  // connection states
  enum class State : uint8_t {
    Disabled = 0,
    WaitingWifi,
    Connecting,
    Connected,
    Backoff,
  };

  // cross-task snapshot read by the web task
  struct Snapshot {
    State state = State::Disabled;
    bool connected = false;
    uint32_t connects = 0;
    uint32_t reconnects = 0;
    uint32_t publishes = 0;
    uint32_t commands = 0;
    uint32_t failures = 0;
    uint32_t last_payload_bytes = 0;
    uint32_t max_payload_bytes = 0;
    uint32_t oversized_skips = 0;
    uint32_t deferred_publishes = 0;
    uint32_t backoff_ms = kMinBackoffMs;
    uint16_t buffer_size = 0;
    String last_error;
  };

  // worker and lifecycle
  static void taskThunk(void* argument);
  void taskLoop();
  void lock();
  void unlock();
  bool ensureTask();
  bool ensureClient();
  void releaseClient();
  void applyConfig(const MqttConfig& cfg);

  // connection and dispatch internals
  bool resolveBroker(const MqttConfig& cfg);
  bool attemptConnect(const MqttConfig& cfg);
  bool subscribeCommands();
  void clearRetainedCommands();
  void handleMessage(char* topic, uint8_t* payload, unsigned int length);
  static void callbackThunk(char* topic, uint8_t* payload,
                            unsigned int length);

  String topicId() const;
  String topic(const char* suffix) const;
  String clientId() const;
  String& stateJson();
  bool canPublishNow();
  void noteDeferredPublish();
  void logHeapSample(const char* phase, size_t bytes);
  bool publish(const String& topic, const String& payload, bool retained);
  bool publishBytes(const String& topic, const uint8_t* payload, size_t length,
                    bool retained);
  bool publishTable(const char* suffix, const String& payload);
  void publishAll();
  void publishState();
  void publishSlots();
  void publishTables();
  bool publishDiscovery();
  void clearDiscovery();
  void snapshotBaselines();
  void checkChanges();
  void flushChanges();
  void scheduleRetry(uint32_t now);
  void schedulePublishRetry();
  void setState(State state);
  void setLastError(const String& error);
  void refreshSnapshot();
  bool handleCommand(const String& command, const String& payload,
                     String& message);
  bool handleSlotCommand(const String& payload, String& message);

  // service dependencies
  LogService* log_ = nullptr;
  ConfigStore* config_ = nullptr;
  NetworkService* network_ = nullptr;
  Identity* identity_ = nullptr;
  NotificationService* notifications_ = nullptr;
  ReaderService* reader_ = nullptr;
  SlotStore* slots_ = nullptr;
  Registries* registries_ = nullptr;
  SelectionStore* selections_ = nullptr;
  PlaybackController* playback_ = nullptr;
  TagHandler* tag_handler_ = nullptr;
  LedService* led_ = nullptr;
  SpotifyClient* spotify_ = nullptr;

  // transport and lazily allocated mqtt client
  WiFiClient wifi_;
  PubSubClient* client_ = nullptr;
  TaskHandle_t task_ = nullptr;
  SemaphoreHandle_t lock_ = nullptr;
  SemaphoreHandle_t release_sem_ = nullptr;
  volatile bool release_requested_ = false;

  // last applied configuration and dirty marker
  MqttConfig cfg_;
  uint32_t last_config_rev_seen_ = 0xFFFFFFFF;
  volatile bool cfg_dirty_ = true;

  // resolved broker address cache
  IPAddress broker_ip_;
  bool broker_ip_valid_ = false;
  char broker_host_[64] = "";
  uint16_t broker_port_ = 0;
  uint32_t broker_resolved_ms_ = 0;

  // connection state and retry timing
  bool begun_ = false;
  State state_ = State::Disabled;
  String last_error_;

  uint32_t retry_ms_ = 0;
  uint32_t backoff_ms_ = kMinBackoffMs;
  uint32_t last_check_ms_ = 0;
  uint32_t publish_backoff_ms_ = kMinBackoffMs;
  uint32_t next_publish_ms_ = 0;
  uint32_t next_subscribe_ms_ = 0;
  bool subscriptions_ok_ = false;
  bool discovery_published_ = false;
  bool discovery_dirty_ = false;

  // last seen revisions for change detection
  uint32_t last_reader_rev_ = 0;
  uint32_t last_slots_rev_ = 0;
  uint32_t last_registries_rev_ = 0;
  uint32_t last_selections_rev_ = 0;
  uint32_t last_config_rev_ = 0;
  uint32_t last_playback_rev_ = 0;
  uint8_t last_led_family_ = 0xFF;
  bool last_led_ack_ = false;
  bool last_led_reject_ = false;

  // topics waiting to be published
  bool state_dirty_ = true;
  bool slots_dirty_ = true;
  bool tables_dirty_ = true;

  // runtime counters
  uint32_t connects_ = 0;
  uint32_t reconnects_ = 0;
  uint32_t publishes_ = 0;
  uint32_t commands_ = 0;
  uint32_t failures_ = 0;
  uint32_t last_payload_bytes_ = 0;
  uint32_t max_payload_bytes_ = 0;
  uint32_t oversized_skips_ = 0;
  uint32_t deferred_publishes_ = 0;
  uint32_t last_heap_log_ms_ = 0;

  // reused state payload buffer; keeping it alive avoids a multi-kilobyte
  // alloc/free cycle on every retained state publish
  String state_buffer_;

  // snapshot guarded by lock_
  Snapshot snapshot_;
};

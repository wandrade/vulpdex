#pragma once

#include <Arduino.h>
#include <PubSubClient.h>
#include <WiFiClient.h>

class ConfigStore;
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
class TagHandler;

// Phase 9: optional MQTT bridge (plan section 4).
//
// Off by default. Settings live in the ConfigStore "mqtt" namespace. The
// bridge publishes state and the three tables from in-process change hooks
// (revision counters bumped by the services), never by polling the REST API.
// Commands call the real service paths: the tag handler's command path for
// user/device, the playback controller for play/pause/next/previous/volume,
// and SlotStore::putSlots for a validated slot write plus re-pack.
class MqttBridge {
 public:
  // The largest retained table is the 32-slot table with all fields at their
  // plan limits (rfid 64, name 64, playlist 255). Worst case with JSON
  // escaping is about 15.6 KB plus topic and packet framing; 20 KB leaves
  // margin and still leaves >100 KB free heap on this board.
  static constexpr uint16_t kBufferSize = 20480;
  static constexpr uint32_t kMinBackoffMs = 1000;
  static constexpr uint32_t kMaxBackoffMs = 30000;
  static constexpr uint32_t kChangeCheckMs = 200;
  static constexpr uint16_t kKeepAliveSec = 15;

  void begin(LogService& log, ConfigStore& config, NetworkService& network,
             Identity& identity, NotificationService& notifications,
             ReaderService& reader, SlotStore& slots, Registries& registries,
             SelectionStore& selections, PlaybackController& playback,
             TagHandler& tag_handler, LedService& led);
  void loop();

  bool enabled() const;
  bool connected();
  const char* stateName() const;

  // Called after PUT /api/mqtt: drop the current session (if any) so the next
  // loop connects with the new settings, or leaves it off when disabled.
  void onConfigChanged();

  // Compact connection state for /api/status and GET /api/mqtt. No secrets.
  String statusJson();

 private:
  enum class State : uint8_t {
    Disabled = 0,
    WaitingWifi,
    Connecting,
    Connected,
    Backoff,
  };

  void attemptConnect();
  void handleMessage(char* topic, uint8_t* payload, unsigned int length);
  static void callbackThunk(char* topic, uint8_t* payload,
                            unsigned int length);

  String topicId() const;
  String topic(const char* suffix) const;
  String clientId() const;
  String stateJson();
  bool publish(const String& topic, const String& payload, bool retained);
  void publishAll();
  void publishState();
  void publishSlots();
  void publishTables();
  void publishDiscovery();
  void clearDiscovery();
  void snapshotBaselines();
  void checkChanges();
  void flushChanges();
  void scheduleRetry(uint32_t now);
  bool handleCommand(const String& command, const String& payload,
                     String& message);
  bool handleSlotCommand(const String& payload, String& message);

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

  WiFiClient wifi_;
  PubSubClient client_{wifi_};

  bool begun_ = false;
  State state_ = State::Disabled;
  String last_error_;

  uint32_t retry_ms_ = 0;
  uint32_t backoff_ms_ = kMinBackoffMs;
  uint32_t last_check_ms_ = 0;

  uint32_t last_reader_rev_ = 0;
  uint32_t last_slots_rev_ = 0;
  uint32_t last_registries_rev_ = 0;
  uint32_t last_selections_rev_ = 0;
  uint32_t last_config_rev_ = 0;
  uint32_t last_playback_rev_ = 0;
  uint8_t last_led_family_ = 0xFF;
  bool last_led_ack_ = false;
  bool last_led_reject_ = false;

  bool state_dirty_ = true;
  bool slots_dirty_ = true;
  bool tables_dirty_ = true;

  uint32_t connects_ = 0;
  uint32_t reconnects_ = 0;
  uint32_t publishes_ = 0;
  uint32_t commands_ = 0;
  uint32_t failures_ = 0;
  uint32_t last_payload_bytes_ = 0;
  uint32_t max_payload_bytes_ = 0;
  uint32_t oversized_skips_ = 0;
};

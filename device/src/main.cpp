#include <Arduino.h>
#include <ArduinoOTA.h>
#include <ESPmDNS.h>
#include <LittleFS.h>
#include <Update.h>
#include <WebServer.h>
#include <WiFiClient.h>
#include <ctype.h>
#include <esp_ota_ops.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <string.h>
#include <time.h>

#include "buttons.h"
#include "config_store.h"
#include "counter_store.h"
#include "display.h"
#include "identity.h"
#include "json_util.h"
#include "led.h"
#include "log.h"
#include "mqtt_bridge.h"
#include "network.h"
#include "notification.h"
#include "playback.h"
#include "reader.h"
#include "registries.h"
#include "selections.h"
#include "slots.h"
#include "spotify.h"
#include "state_lock.h"
#include "tag_handler.h"
#include "tag_service.h"
#include "version.h"
#include "web_spa.h"

#if __has_include("../secrets.h")
#include "../secrets.h"
#else
#error "Missing device/secrets.h. Copy device/secrets.example.h to device/secrets.h and fill it in."
#endif

namespace {

Identity identity;
ConfigStore config(Log);
NetworkService network(Log, identity, config);
WebServer server(80);

NotificationService notifications;
SlotStore slots;
SelectionStore selections;
Registries registries;
TestDeviceSourceProvider test_provider;
ReaderService reader(Log);
TagService tag_service;
TagHandler tag_handler;
DisplayService display;
SpotifyClient spotify;
PlaybackController playback;
LedService led;
ButtonService buttons;
MqttBridge mqtt;

// Task plan for 0.13.0. The reader/tag path is the hard real-time work: the
// PN532 gives a target 150 ms to answer, so it must preempt HTTP, drawing and
// playback state machines. The loop task handles HTTP/display/buttons/OTA at
// 2. The Spotify worker already runs at 1 (spotify.cpp). The LED manager owns
// its own 50 ms animation task at 0 (tskIDLE_PRIORITY), the lowest FreeRTOS
// priority on this core. It shares the idle level but still gets scheduled
// because every higher-priority task yields (the reader task delays 1 tick and
// loopTask delays 1 ms per pass); its tick counter is the proof.
constexpr UBaseType_t kReaderTaskPriority = 3;
constexpr UBaseType_t kWebTaskPriority = 2;
constexpr UBaseType_t kMainTaskPriority = 2;
constexpr UBaseType_t kLedTaskPriority = 0;
// The Spotify worker is created in spotify.cpp at the same priority.
constexpr UBaseType_t kSpotifyTaskPriority = 1;
constexpr uint32_t kReaderTaskStack = 10240;
constexpr uint32_t kWebTaskStack = 10240;
constexpr uint32_t kLedTaskStack = 3072;

TaskHandle_t reader_task = nullptr;
TaskHandle_t web_task = nullptr;
TaskHandle_t led_task = nullptr;
volatile uint32_t reader_task_loops = 0;
volatile uint32_t web_task_loops = 0;

void httpWatchdog();

void readerTaskThunk(void*) {
  uint32_t last_tag_ms = 0;
  for (;;) {
    // Service the PN532 state machine every 1 ms and never put tag-layer work
    // between the command send and its ACK/response deadlines. The tag layer
    // runs in the idle window after each poll, at 10 ms granularity.
    reader.loop();
    if (reader.takePollFinished()) {
      // Run the tag layer in the post-poll window, then start the next
      // continuous poll in the same pass. The tag layer never sits between a
      // command send and its ACK/response deadlines.
      tag_service.loop();
      tag_handler.loop();
      last_tag_ms = millis();
      reader.loop();
    } else if (!reader.transactionActive()) {
      const uint32_t now = millis();
      if (static_cast<int32_t>(now - last_tag_ms) >= 10) {
        last_tag_ms = now;
        tag_service.loop();
        tag_handler.loop();
      }
    }
    ++reader_task_loops;
    vTaskDelay(1);
  }
}

void webTaskThunk(void*) {
  // The WebServer is single-client and every REST handler, the idle-client
  // reaper and the raw web-OTA upload path run here, not in the loop task.
  for (;;) {
    server.handleClient();
    httpWatchdog();
    ++web_task_loops;
    // 2 ms keeps accept/handler latency negligible while leaving CPU for the
    // priority-0 LED task. HTTP measured well under the 500 ms budget.
    vTaskDelay(2);
  }
}

void ledTaskThunk(void*) {
  TickType_t last = xTaskGetTickCount();
  for (;;) {
    led.loop();
    vTaskDelayUntil(&last, pdMS_TO_TICKS(LedService::kTickMs));
  }
}

bool services_started = false;
// Set by the web task and consumed by the loop task.
volatile bool restart_pending = false;
volatile uint32_t restart_at_ms = 0;

// Web OTA state. The raw upload callback streams the body straight into the
// Update library; the normal POST handler replies after the body is complete.
enum class OtaState : uint8_t { Idle, Active, Done, Failed, Denied };
OtaState ota_state = OtaState::Idle;
String ota_error;
int ota_http_code = 0;
size_t ota_total = 0;
size_t ota_written = 0;
bool ota_multipart = false;

volatile bool net_apply_pending = false;
volatile bool net_reset_pending = false;
volatile uint32_t net_action_at_ms = 0;
// Deferred Phase 9 link-drop test hook: let the HTTP response flush before the
// radio is switched off, because the client cannot be reached afterwards.
volatile bool link_action_pending = false;
volatile bool link_action_down = false;
volatile uint32_t link_action_at_ms = 0;
volatile uint32_t link_hold_ms = 45000;
volatile bool littlefs_mounted = false;

// Phase 10 HTTP watchdog. The ESP32 WebServer is single-client: a half-open
// request (headers or body never completed) can hold the only slot until its
// own 5 s socket read timeout. This reaper closes a client that has been
// connected with no readable data for kHttpIdleClientMs, so an aborted request
// cannot wedge the UI. It is suspended while an OTA body is streaming.
constexpr uint32_t kHttpIdleClientMs = 4000;
bool http_client_tracked = false;
uint32_t http_client_last_data_ms = 0;
uint32_t http_idle_kills = 0;

constexpr uint8_t kRandomPin = 3;             // plan 1.5, active low, pull-up
constexpr uint32_t kFactoryResetHoldMs = 10000;  // plan 1.8 / 5.4

const char* boolJson(bool value) { return value ? "true" : "false"; }

void tagSightedThunk(const String& uid, void* context) {
  static_cast<TagService*>(context)->onSighted(uid);
}

String jsonEscape(const char* text) {
  String out;
  if (text == nullptr) {
    return out;
  }
  for (const char* p = text; *p != '\0'; ++p) {
    unsigned char c = static_cast<unsigned char>(*p);
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (c < 0x20) {
          char esc[7];
          snprintf(esc, sizeof(esc), "\\u%04x", c);
          out += esc;
        } else {
          out += static_cast<char>(c);
        }
        break;
    }
  }
  return out;
}

void copyField(char* dst, size_t cap, const String& src) {
  snprintf(dst, cap, "%s", src.c_str());
}

bool validIpString(const String& text) {
  IPAddress addr;
  return text.length() > 0 && addr.fromString(text.c_str());
}

bool jsonExtractString(const String& doc, const char* key, String& out,
                       bool& found) {
  found = false;
  String needle = "\"";
  needle += key;
  needle += "\"";
  int k = doc.indexOf(needle);
  if (k < 0) {
    return false;
  }
  int colon = doc.indexOf(':', k + static_cast<int>(needle.length()));
  if (colon < 0) {
    return false;
  }
  int i = colon + 1;
  while (i < static_cast<int>(doc.length()) &&
         isspace(static_cast<unsigned char>(doc[i]))) {
    ++i;
  }
  if (i >= static_cast<int>(doc.length()) || doc[i] != '"') {
    return false;
  }
  ++i;
  String value;
  while (i < static_cast<int>(doc.length())) {
    char c = doc[i++];
    if (c == '\\' && i < static_cast<int>(doc.length())) {
      char e = doc[i++];
      switch (e) {
        case 'n':
          value += '\n';
          break;
        case 'r':
          value += '\r';
          break;
        case 't':
          value += '\t';
          break;
        case '"':
          value += '"';
          break;
        case '\\':
          value += '\\';
          break;
        case '/':
          value += '/';
          break;
        default:
          value += e;
          break;
      }
    } else if (c == '"') {
      found = true;
      out = value;
      return true;
    } else {
      value += c;
    }
  }
  return false;
}

bool jsonExtractBool(const String& doc, const char* key, bool& out, bool& found) {
  found = false;
  String needle = "\"";
  needle += key;
  needle += "\"";
  int k = doc.indexOf(needle);
  if (k < 0) {
    return false;
  }
  int colon = doc.indexOf(':', k + static_cast<int>(needle.length()));
  if (colon < 0) {
    return false;
  }
  int i = colon + 1;
  while (i < static_cast<int>(doc.length()) &&
         isspace(static_cast<unsigned char>(doc[i]))) {
    ++i;
  }
  if (doc.startsWith("true", i)) {
    out = true;
    found = true;
    return true;
  }
  if (doc.startsWith("false", i)) {
    out = false;
    found = true;
    return true;
  }
  return false;
}

void sendJson(int code, const String& body) {
  server.send(code, "application/json", body);
}

void sendError(int code, const char* message) {
  String body = "{\"ok\":false,\"error\":\"";
  body += jsonEscape(message);
  body += "\"}";
  sendJson(code, body);
}

void sendPinError(int code, const char* message) {
  String body = "{\"ok\":false,\"error\":\"";
  body += jsonEscape(message);
  body += "\",\"pin_required\":true}";
  sendJson(code, body);
}

String suppliedPin() {
  String value;
  // X-Vulpdex-Pin is the current header. The legacy X-Jukeslot-Pin header is
  // accepted so an old client or script keeps working across the rebrand.
  if (server.hasHeader("X-Vulpdex-Pin")) {
    value = server.header("X-Vulpdex-Pin");
  } else if (server.hasHeader("X-Jukeslot-Pin")) {
    value = server.header("X-Jukeslot-Pin");
  } else if (server.hasArg("pin")) {
    value = server.arg("pin");
  }
  value.trim();
  return value;
}

// The PIN gate. /api/version, /api/pin/status, /api/pin/verify and the
// provisioning routes are the callers that do not invoke this. `allow_default`
// is only true for PUT /api/pin, because the factory PIN must be usable once to
// change itself and nothing else.
void appendSettingsFields(String& body);
void appendSelectionsFields(String& body);
bool readJsonObject(JsonDoc& doc, String& error);

bool requirePin(bool allow_default = false) {
  // The web PIN gate is opt-in and off by default. When it is disabled the PIN
  // is stored but inert and every route is open, with no login or forced
  // change. See the Phase 10.1 deviation note.
  if (!config.webPinEnabled()) {
    return true;
  }
  const String supplied = suppliedPin();
  if (supplied.length() == 0) {
    sendPinError(401, "PIN required");
    return false;
  }
  if (!config.verifyPin(supplied)) {
    sendPinError(401, "wrong PIN");
    return false;
  }
  if (!allow_default && config.pinIsDefault()) {
    sendJson(403,
             "{\"ok\":false,\"error\":\"PIN change required\","
             "\"must_change\":true}");
    return false;
  }
  return true;
}

String networkStateJson() {
  String body;
  body.reserve(320);
  body += "\"connected\":";
  body += boolJson(network.connected());
  body += ",\"ssid\":\"";
  body += jsonEscape(network.ssid());
  body += "\",\"ip\":\"";
  body += network.ip();
  body += "\",\"rssi\":";
  body += network.rssi();
  body += ",\"portal_open\":";
  body += boolJson(network.portalOpen());
  body += ",\"provisioning\":";
  body += boolJson(network.provisioning());
  body += ",\"joining\":";
  body += boolJson(!network.connected() && network.ssid()[0] != '\0');
  body += ",\"station_status\":";
  body += network.stationStatus();
  body += ",\"ap_ssid\":\"";
  body += jsonEscape(network.apSsid().c_str());
  body += "\",\"hostname\":\"";
  body += jsonEscape(identity.hostname());
  body += "\",\"ap_grace_ms\":";
  body += static_cast<unsigned long>(network.apGraceRemainingMs());
  body += ",\"ap_handoff\":";
  body += boolJson(network.portalOpen() && network.connected());
  body += ",\"ap_ip\":\"";
  body += network.apIp();
  body += "\",\"ap_ip_raw\":\"";
  body += network.apIpRaw();
  body += "\",\"wifi_mode\":";
  body += network.wifiMode();
  body += ",\"credential_source\":\"";
  body += network.credentialSource();
  body += "\",\"ntp_synced\":";
  body += boolJson(network.timeSynced());
  body += ",\"time\":";
  body += static_cast<long>(network.now());
  body += ",\"uptime_ms\":";
  body += static_cast<unsigned long>(network.uptimeMs());
  return body;
}

void handleVersion() {
  const DeviceConfig& cfg = config.config();
  const esp_partition_t* running = esp_ota_get_running_partition();
  const esp_partition_t* next = esp_ota_get_next_update_partition(nullptr);
  const char* running_label = running ? running->label : "none";
  const char* next_label = next ? next->label : "none";
  char body[3328];
  snprintf(body, sizeof(body),
           "{\"version\":\"%s\",\"id\":\"%s\",\"app_size\":%lu,"
           "\"free_heap\":%lu,\"uptime\":%lu,\"boot_count\":%lu,"
           "\"schema\":%u,\"defaults_written\":%s,"
           "\"ip\":\"%s\",\"ssid\":\"%s\",\"mac\":\"%s\",\"time\":%ld,"
           "\"network\":{\"connected\":%s,\"ssid\":\"%s\",\"ip\":\"%s\","
           "\"rssi\":%d,\"portal_open\":%s,\"provisioning\":%s,"
           "\"credential_source\":\"%s\","
           "\"ntp_synced\":%s},"
           "\"ota\":{\"running\":\"%s\",\"next\":\"%s\"},"
           "\"web_pin_enabled\":%s,"
           "\"settings\":{\"user\":\"%s\",\"device\":\"%s\","
           "\"play_mode\":%u,\"led_brightness\":%u,\"stored_volume\":%.2f,"
           "\"shuffle\":%s,\"repeat\":%u},"
           "\"littlefs\":{\"mounted\":%s,\"total\":%lu,\"used\":%lu},"
           "\"health\":{\"reader_polls\":%lu,\"reader_failures\":%lu,"
           "\"reader_recoveries\":%lu,\"reader_consecutive\":%lu,"
           "\"reader_ack_failures\":%lu,\"reader_response_timeouts\":%lu,"
           "\"reader_parse_failures\":%lu,\"reader_max_ack_ms\":%lu,"
           "\"reader_max_response_ms\":%lu,"
           "\"playing\":%s,\"tags\":%d,\"mqtt_enabled\":%s,"
           "\"http_idle_kills\":%lu,"
           "\"task_reader_prio\":%u,\"task_web_prio\":%u,"
           "\"task_main_prio\":%u,\"task_led_prio\":%u,"
           "\"task_spotify_prio\":%u,"
           "\"reader_stack_free\":%u,\"web_stack_free\":%u,"
           "\"led_stack_free\":%u,\"spotify_stack_free\":%u,"
           "\"reader_loops\":%lu,\"web_loops\":%lu,"
           "\"lock_wait_max_us\":%lu,\"lock_hold_max_us\":%lu,"
           "\"lock_contention\":%lu,"
           "\"lock_hold_file\":\"%s\",\"lock_hold_line\":%lu}}",
           VULPDEX_VERSION, identity.deviceName(),
           static_cast<unsigned long>(ESP.getSketchSize()),
           static_cast<unsigned long>(ESP.getFreeHeap()),
           static_cast<unsigned long>(millis() / 1000),
           static_cast<unsigned long>(config.bootCount()),
           static_cast<unsigned>(cfg.schema), boolJson(config.defaultsWritten()),
           network.ip().c_str(), network.ssid(), identity.macString(),
           static_cast<long>(time(nullptr)),
           boolJson(network.connected()), network.ssid(), network.ip().c_str(),
           network.rssi(), boolJson(network.portalOpen()),
           boolJson(network.provisioning()),
           network.credentialSource(), boolJson(network.timeSynced()),
           running_label, next_label,
           boolJson(config.webPinEnabled()),
           selections.user().c_str(), selections.device().c_str(),
           static_cast<unsigned>(cfg.play_mode),
           static_cast<unsigned>(cfg.led_brightness),
           static_cast<double>(cfg.stored_volume), boolJson(cfg.shuffle),
           static_cast<unsigned>(cfg.repeat), boolJson(littlefs_mounted),
           static_cast<unsigned long>(littlefs_mounted ? LittleFS.totalBytes() : 0),
           static_cast<unsigned long>(littlefs_mounted ? LittleFS.usedBytes() : 0),
           static_cast<unsigned long>(reader.polls()),
           static_cast<unsigned long>(reader.failures()),
           static_cast<unsigned long>(reader.recoveries()),
           static_cast<unsigned long>(reader.consecutiveFailures()),
           static_cast<unsigned long>(reader.ackFailures()),
           static_cast<unsigned long>(reader.responseTimeouts()),
           static_cast<unsigned long>(reader.parseFailures()),
           static_cast<unsigned long>(reader.maxAckMs()),
           static_cast<unsigned long>(reader.maxResponseMs()),
           boolJson(playback.playing()), reader.count(),
           boolJson(config.mqtt().enabled),
           static_cast<unsigned long>(http_idle_kills),
           static_cast<unsigned>(kReaderTaskPriority),
           static_cast<unsigned>(kWebTaskPriority),
           static_cast<unsigned>(kMainTaskPriority),
           static_cast<unsigned>(kLedTaskPriority),
           static_cast<unsigned>(kSpotifyTaskPriority),
           static_cast<unsigned>(reader_task != nullptr
                                      ? uxTaskGetStackHighWaterMark(reader_task)
                                      : 0),
           static_cast<unsigned>(web_task != nullptr
                                      ? uxTaskGetStackHighWaterMark(web_task)
                                      : 0),
           static_cast<unsigned>(led_task != nullptr
                                      ? uxTaskGetStackHighWaterMark(led_task)
                                      : 0),
           static_cast<unsigned>(spotify.workerStackFree()),
           static_cast<unsigned long>(reader_task_loops),
           static_cast<unsigned long>(web_task_loops),
           static_cast<unsigned long>(stateLockWaitMaxUs()),
           static_cast<unsigned long>(stateLockHoldMaxUs()),
           static_cast<unsigned long>(stateLockContentionCount()),
           stateLockMaxHoldFile(),
           static_cast<unsigned long>(stateLockMaxHoldLine()));
  sendJson(200, body);
}

void handleStatus() {
  if (!requirePin()) {
    return;
  }
  // The Dashboard's fast poll only needs the live tag/player/like state. The
  // full registries, Spotify, button, LED and counter blocks are left for the
  // periodic full refresh, which keeps the single-client WebServer snappy.
  const bool fast = server.hasArg("fast");
  String body;
  body.reserve(fast ? 2600 : 4600);
  body += "{\"version\":\"";
  body += VULPDEX_VERSION;
  body += "\",\"id\":\"";
  body += identity.deviceName();
  body += "\",\"uptime\":";
  body += static_cast<unsigned long>(millis() / 1000);
  body += ",\"network\":{";
  body += networkStateJson();
  body += "}";

  // Reader and tag publication (plan feature 9).
  body += ",\"reader\":{\"enabled\":";
  body += boolJson(reader.enabled());
  body += ",\"initialized\":";
  body += boolJson(reader.initialized());
  body += ",\"polls\":";
  body += static_cast<unsigned long>(reader.polls());
  body += ",\"failures\":";
  body += static_cast<unsigned long>(reader.failures());
  body += ",\"init_attempts\":";
  body += static_cast<unsigned long>(reader.initAttempts());
  body += "}";

  body += ",\"tag1\":\"";
  body += jsonEscape(reader.tag1().c_str());
  body += "\",\"tag2\":\"";
  body += jsonEscape(reader.tag2().c_str());
  body += "\",\"kind1\":\"";
  body += jsonEscape(reader.kind1().c_str());
  body += "\",\"kind2\":\"";
  body += jsonEscape(reader.kind2().c_str());
  body += "\",\"count\":";
  body += reader.count();
  char poll[24];
  snprintf(poll, sizeof(poll), "%.1f", reader.pollMs());
  body += ",\"poll_ms\":";
  body += poll;

  body += ",\"selections\":{\"user\":\"";
  body += jsonEscape(selections.user().c_str());
  body += "\",\"device\":\"";
  body += jsonEscape(selections.device().c_str());
  body += "\"}";

  body += ",\"slots\":{\"count\":";
  body += SlotStore::kCount;
  body += ",\"with_rfid\":";
  body += slots.usedRfidCount();
  body += ",\"free_rfid\":";
  body += (SlotStore::kCount - slots.usedRfidCount());
  body += ",\"pending_repack\":";
  body += boolJson(slots.repackPending());
  body += ",\"repacks\":";
  body += static_cast<unsigned long>(slots.repackCount());
  body += ",\"boot_window_ms\":";
  body += slots.bootWindow() ? static_cast<unsigned long>(5000 - millis()) : 0UL;
  body += "}";

  if (fast) {
    body += ",\"tag_handler\":";
    body += tag_handler.statusJson();
    body += ",\"notifications\":{\"count\":";
    body += static_cast<unsigned long>(notifications.count());
    body += "},\"mqtt\":";
    body += mqtt.statusJson();
    body += ",\"playback\":";
    body += playback.statusJson();
    body += '}';
    sendJson(200, body);
    return;
  }

  body += ",\"registries\":{\"users\":";
  body += registries.usersSummaryJson();
  body += ",\"devices\":";
  body += registries.devicesSummaryJson();
  body += "}";

  body += ",\"onboarding\":{\"credentials_configured\":";
  body += boolJson(spotify.appCredentialsSet());
  body += ",\"users_count\":";
  body += registries.userCount();
  body += ",\"user_slots_free\":";
  body += Registries::kUserCount - registries.userCount();
  body += ",\"provisioning\":";
  body += boolJson(network.provisioning());
  body += "}";

  body += ",\"reject\":{\"tag\":\"";
  body += jsonEscape(tag_service.rejectTag().c_str());
  body += "\",\"until_ms\":";
  body += static_cast<unsigned long>(tag_service.rejectUntil());
  body += ",\"adds\":";
  body += static_cast<unsigned long>(tag_service.adds());
  body += ",\"rejections\":";
  body += static_cast<unsigned long>(tag_service.rejects());
  body += ",\"verifies_failed\":";
  body += static_cast<unsigned long>(tag_service.verifiesFailed());
  body += "}";

  body += ",\"tag_handler\":";
  body += tag_handler.statusJson();

  body += ",\"notifications\":{\"count\":";
  body += static_cast<unsigned long>(notifications.count());
  body += ",\"ring\":";
  body += static_cast<unsigned long>(NotificationService::kMax);
  body += ",\"catalogue\":";
  body += static_cast<unsigned long>(NotificationService::catalogueCount());
  body += ",\"last\":";
  body += notifications.lastJson();
  body += "}";

  body += ',';
  appendSettingsFields(body);

  body += ",\"spotify\":";
  body += spotify.stateJson();
  body += ",\"playback\":";
  body += playback.statusJson();

  body += ",\"buttons\":";
  body += buttons.statusJson();

  body += ",\"led\":";
  body += led.statusJson();

  body += ",\"mqtt\":";
  body += mqtt.statusJson();

  int configured_slots = 0;
  for (int i = 0; i < SlotStore::kCount; ++i) {
    if (!slots.slotEmpty(i)) {
      ++configured_slots;
    }
  }
  body += ",\"config\":{\"format\":\"vulpdex-config\",\"version\":1,"
          "\"slots_configured\":";
  body += configured_slots;
  body += ",\"users\":";
  body += registries.userCount();
  body += ",\"devices\":";
  body += registries.deviceCount();
  body += ",\"pin_default\":";
  body += boolJson(config.pinIsDefault());
  body += ",\"web_pin_enabled\":";
  body += boolJson(config.webPinEnabled());
  body += "}";

  body += ",\"counters\":";
  body += Counters.json();
  body += "}";
  sendJson(200, body);
}

void handleNetworkGet() {
  const NetworkConfig& nc = config.network();
  String body;
  body.reserve(640);
  body += "{\"network\":{\"ssid\":\"";
  body += jsonEscape(nc.ssid);
  body += "\",\"password\":\"\",\"password_set\":";
  body += boolJson(nc.password[0] != '\0');
  body += ",\"static\":";
  body += boolJson(nc.static_ip);
  body += ",\"ip\":\"";
  body += jsonEscape(nc.ip);
  body += "\",\"mask\":\"";
  body += jsonEscape(nc.mask);
  body += "\",\"gw\":\"";
  body += jsonEscape(nc.gw);
  body += "\",\"dns\":\"";
  body += jsonEscape(nc.dns1);
  body += "\"},\"state\":{";
  body += networkStateJson();
  body += "}}";
  sendJson(200, body);
}

void handleNetworkPut() {
  if (!server.hasArg("plain")) {
    sendError(400, "JSON body required");
    return;
  }
  const String body = server.arg("plain");
  NetworkConfig nc = config.network();

  String value;
  bool found = false;

  if (jsonExtractString(body, "ssid", value, found) && found) {
    value.trim();
    if (value.length() == 0) {
      sendError(400, "ssid must not be empty (omit it to keep the stored one)");
      return;
    }
    if (value.length() > 32) {
      sendError(400, "ssid longer than 32 characters");
      return;
    }
    copyField(nc.ssid, sizeof(nc.ssid), value);
  } else if (nc.ssid[0] == '\0') {
    sendError(400, "ssid required");
    return;
  }

  // An empty password means "keep the stored one" (the GET never returns it).
  if (jsonExtractString(body, "password", value, found) && found &&
      value.length() > 0) {
    if (value.length() > 63) {
      sendError(400, "password longer than 63 characters");
      return;
    }
    copyField(nc.password, sizeof(nc.password), value);
  }

  bool flag = false;
  bool flag_found = false;
  if (jsonExtractBool(body, "static", flag, flag_found) && flag_found) {
    nc.static_ip = flag;
  }

  struct FieldSpec {
    const char* key;
    char* dst;
    size_t cap;
  };
  FieldSpec fields[] = {
      {"ip", nc.ip, sizeof(nc.ip)},
      {"mask", nc.mask, sizeof(nc.mask)},
      {"gw", nc.gw, sizeof(nc.gw)},
      {"dns", nc.dns1, sizeof(nc.dns1)},
  };

  for (const FieldSpec& field : fields) {
    if (!jsonExtractString(body, field.key, value, found) || !found) {
      continue;
    }
    value.trim();
    if (value.length() >= static_cast<int>(field.cap)) {
      String msg = String(field.key) + " is too long";
      sendError(400, msg.c_str());
      return;
    }
    if (value.length() > 0 && !validIpString(value)) {
      String msg = String(field.key) + " is not a valid IPv4 address";
      sendError(400, msg.c_str());
      return;
    }
    copyField(field.dst, field.cap, value);
  }

  // A stored static configuration is only ever applied if it is complete.
  if (nc.static_ip) {
    if (nc.ip[0] == '\0' || nc.mask[0] == '\0' || nc.gw[0] == '\0') {
      sendError(400, "static addressing requires ip, mask and gw");
      return;
    }
    if (!validIpString(String(nc.ip)) || !validIpString(String(nc.mask)) ||
        !validIpString(String(nc.gw))) {
      sendError(400, "static addressing fields must be valid IPv4 addresses");
      return;
    }
  }
  if (nc.dns1[0] != '\0' && !validIpString(String(nc.dns1))) {
    sendError(400, "dns is not a valid IPv4 address");
    return;
  }
  // dns2 is kept for the plan's data model; the API exposes a single dns.
  snprintf(nc.dns2, sizeof(nc.dns2), "%s", nc.dns1);

  if (!config.saveNetwork(nc)) {
    sendError(500, "failed to save network settings");
    return;
  }

  String resp;
  resp.reserve(360);
  resp += "{\"ok\":true,\"applied\":{\"ssid\":\"";
  resp += jsonEscape(nc.ssid);
  resp += "\",\"password_set\":";
  resp += boolJson(nc.password[0] != '\0');
  resp += ",\"static\":";
  resp += boolJson(nc.static_ip);
  resp += ",\"ip\":\"";
  resp += jsonEscape(nc.ip);
  resp += "\",\"mask\":\"";
  resp += jsonEscape(nc.mask);
  resp += "\",\"gw\":\"";
  resp += jsonEscape(nc.gw);
  resp += "\",\"dns\":\"";
  resp += jsonEscape(nc.dns1);
  resp += "\"},\"reconnect\":true,"
          "\"message\":\"network settings applied, reconnecting\"}";
  sendJson(200, resp);

  // Let the HTTP response leave the socket before the station is torn down.
  net_apply_pending = true;
  net_reset_pending = false;
  net_action_at_ms = millis() + 300;
}

void handleNetworkPortalClose() {
  network.closePortal();
  sendJson(200, "{\"ok\":true,\"portal_open\":false}");
}

void handleNetworkPortal() {
  network.openPortal(true);
  String body = "{\"ok\":true,\"portal_open\":";
  body += boolJson(network.portalOpen());
  body += ",\"ssid\":\"";
  body += jsonEscape(identity.apSsid());
  body += "\",\"ap_ip\":\"";
  body += network.apIp();
  body += "\"}";
  sendJson(200, body);
}

void handleNetworkFactoryReset() {
  // Same clear function used by the physical Random hold at boot.
  bool ok = config.clearNetwork();
  if (!ok) {
    sendError(500, "failed to clear the net namespace");
    return;
  }
  sendJson(200,
           "{\"ok\":true,\"namespace\":\"net\",\"scope\":\"network\","
           "\"message\":\"network settings cleared only (cartridges, users, "
           "devices and PIN kept), reconnecting with compiled "
           "credentials\"}");
  net_reset_pending = true;
  net_apply_pending = false;
  net_action_at_ms = millis() + 300;
}

// Phase 10 feature 93: full factory reset. Clears every namespace and reboots
// so the next boot writes compiled defaults with the factory PIN 000000. This
// is also the PIN recovery path. The network-only reset stays separate above.
void handleFactoryReset() {
  if (!requirePin()) {
    return;
  }
  bool ok = config.factoryResetAll();
  if (!ok) {
    sendError(500, "factory reset completed with errors; see the log");
    return;
  }
  sendJson(200,
           "{\"ok\":true,\"scope\":\"factory\",\"namespaces_cleared\":true,"
           "\"message\":\"all settings and tables cleared; rebooting into "
           "compiled defaults with PIN 000000 (web PIN off)\"}");
  restart_pending = true;
  restart_at_ms = millis() + 1500;
}

// ---------------------------------------------------------------------------
// Phase 9: optional MQTT bridge settings.
// ---------------------------------------------------------------------------

String mqttConfigJson() {
  const MqttConfig& cfg = config.mqtt();
  String body;
  body.reserve(360);
  body += "{\"enabled\":";
  body += boolJson(cfg.enabled);
  body += ",\"host\":\"";
  body += jsonEscape(cfg.host);
  body += "\",\"port\":";
  body += static_cast<unsigned>(cfg.port);
  body += ",\"username\":\"";
  body += jsonEscape(cfg.user);
  body += "\",\"password\":\"\",\"password_set\":";
  body += boolJson(cfg.password[0] != '\0');
  body += ",\"client_id\":\"";
  body += jsonEscape(cfg.client_id);
  body += "\",\"discovery\":";
  body += boolJson(cfg.discovery);
  body += '}';
  return body;
}

void appendMqttResponse(String& body) {
  body += "{\"ok\":true,\"mqtt\":";
  body += mqttConfigJson();
  body += ",\"state\":";
  body += mqtt.statusJson();
  body += '}';
}

void handleMqttGet() {
  if (!requirePin()) {
    return;
  }
  String body;
  appendMqttResponse(body);
  sendJson(200, body);
}

void handleMqttPut() {
  if (!requirePin()) {
    return;
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }
  const JsonValue* node = doc.root()->get("mqtt");
  if (node != nullptr && !node->isObject()) {
    sendError(400, "mqtt must be an object");
    return;
  }
  const JsonValue* body_node = node != nullptr ? node : doc.root();

  MqttConfig cfg = config.mqtt();
  const JsonValue* value = nullptr;

  value = body_node->get("enabled");
  if (value != nullptr) {
    if (value->type != JsonValue::kBool) {
      sendError(400, "enabled must be true or false");
      return;
    }
    cfg.enabled = value->boolean;
  }

  value = body_node->get("discovery");
  if (value != nullptr) {
    if (value->type != JsonValue::kBool) {
      sendError(400, "discovery must be true or false");
      return;
    }
    cfg.discovery = value->boolean;
  }

  value = body_node->get("host");
  if (value != nullptr) {
    if (!value->isString()) {
      sendError(400, "host must be a string");
      return;
    }
    String host = value->text;
    host.trim();
    if (host.length() > 63) {
      sendError(400, "host longer than 63 characters");
      return;
    }
    snprintf(cfg.host, sizeof(cfg.host), "%s", host.c_str());
  }

  value = body_node->get("port");
  if (value != nullptr) {
    if (!value->isNumber()) {
      sendError(400, "port must be a number 1-65535");
      return;
    }
    long port = jsonLong(value, -1);
    if (port < 1 || port > 65535) {
      sendError(400, "port must be 1-65535");
      return;
    }
    cfg.port = static_cast<uint16_t>(port);
  }

  value = body_node->get("username");
  if (value != nullptr) {
    if (!value->isString()) {
      sendError(400, "username must be a string");
      return;
    }
    if (value->text.length() > 63) {
      sendError(400, "username longer than 63 characters");
      return;
    }
    snprintf(cfg.user, sizeof(cfg.user), "%s", value->text.c_str());
  }

  value = body_node->get("password");
  if (value != nullptr) {
    if (!value->isString()) {
      sendError(400, "password must be a string");
      return;
    }
    if (value->text.length() > 63) {
      sendError(400, "password longer than 63 characters");
      return;
    }
    // An empty password keeps the stored one, like the network page.
    if (value->text.length() > 0) {
      snprintf(cfg.password, sizeof(cfg.password), "%s", value->text.c_str());
    }
  }

  value = body_node->get("client_id");
  if (value != nullptr) {
    if (!value->isString()) {
      sendError(400, "client_id must be a string");
      return;
    }
    if (value->text.length() > 63) {
      sendError(400, "client_id longer than 63 characters");
      return;
    }
    snprintf(cfg.client_id, sizeof(cfg.client_id), "%s",
             value->text.c_str());
  }

  if (cfg.enabled && cfg.host[0] == '\0') {
    sendError(400, "host is required when MQTT is enabled");
    return;
  }
  if (!config.saveMqtt(cfg)) {
    sendError(500, "failed to save MQTT settings");
    return;
  }
  mqtt.onConfigChanged();

  String response;
  appendMqttResponse(response);
  sendJson(200, response);
}

// Marked Phase 9 test hook: drop and hold the station link, then restore it.
// The hold is bounded because HTTP is unreachable while the link is down.
void handleDebugNetworkLink() {
  if (!requirePin()) {
    return;
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }
  String action = jsonString(doc.root()->get("action"), "");
  long hold = jsonLong(doc.root()->get("hold_ms"), 45000);
  if (action == "drop" || action == "down") {
    if (hold < 5000) {
      hold = 5000;
    }
    if (hold > 300000) {
      hold = 300000;
    }
    link_action_pending = true;
    link_action_down = true;
    link_hold_ms = static_cast<uint32_t>(hold);
    link_action_at_ms = millis() + 300;
  } else if (action == "restore" || action == "up") {
    link_action_pending = true;
    link_action_down = false;
    link_action_at_ms = millis() + 300;
  } else {
    sendError(400, "action must be drop or restore");
    return;
  }
  String body = "{\"ok\":true,\"scheduled\":\"";
  body += link_action_down ? "drop" : "restore";
  body += "\",\"hold_ms\":";
  body += static_cast<unsigned long>(link_action_down ? link_hold_ms : 0);
  body += ",\"forced_down\":";
  body += boolJson(network.forcedDown());
  body += '}';
  sendJson(200, body);
}

void handleLog() {
  if (!requirePin()) {
    return;
  }
  uint32_t since = 0;
  if (server.hasArg("since")) {
    since = static_cast<uint32_t>(strtoul(server.arg("since").c_str(), nullptr, 10));
  }
  server.send(200, "application/json", Log.json(since));
}

void handleNvsGet() {
  if (!requirePin()) {
    return;
  }
  String key = server.hasArg("key") ? server.arg("key") : "probe";
  if (key != "probe") {
    sendError(400, "unknown key");
    return;
  }
  String body = "{\"ok\":true,\"key\":\"probe\",\"value\":\"";
  body += jsonEscape(config.probe().c_str());
  body += "\"}";
  sendJson(200, body);
}

void handleNvsPost() {
  if (!requirePin()) {
    return;
  }
  if (!server.hasArg("value")) {
    sendError(400, "value required");
    return;
  }
  bool ok = config.setProbe(server.arg("value").c_str());
  if (ok) {
    Log.info("NVS", "probe written: %s", server.arg("value").c_str());
  }
  sendJson(ok ? 200 : 500, ok ? "{\"ok\":true}" : "{\"ok\":false}");
}

void handleRestart() {
  if (!requirePin()) {
    return;
  }
  sendJson(200, "{\"ok\":true,\"message\":\"restarting\"}");
  restart_pending = true;
  // Give the HTTP response time to flush before the reboot.
  restart_at_ms = millis() + 750;
}

// ---------------------------------------------------------------------------
// Phase 2 REST: slots, users, devices, selections and reader test hooks.
// ---------------------------------------------------------------------------

bool readJsonObject(JsonDoc& doc, String& error) {
  error = "";
  if (!server.hasArg("plain")) {
    error = "JSON body required";
    return false;
  }
  const String body = server.arg("plain");
  if (body.length() > 60000) {
    error = "request body too large";
    return false;
  }
  if (!doc.parse(body, error)) {
    return false;
  }
  if (doc.root() == nullptr || !doc.root()->isObject()) {
    error = "JSON object required";
    return false;
  }
  return true;
}

void appendSlotApplied(String& out, const std::vector<SlotFieldResult>& results) {
  out += "\"applied\":[";
  for (size_t i = 0; i < results.size(); ++i) {
    const SlotFieldResult& result = results[i];
    if (i != 0) {
      out += ',';
    }
    out += "{\"slot\":\"";
    if (result.slot < 10) {
      out += '0';
    }
    out += String(result.slot);
    out += "\",\"field\":\"";
    out += result.field == SlotStore::kRfid
               ? "rfid"
               : (result.field == SlotStore::kName ? "name" : "playlist");
    out += "\",\"value\":\"";
    out += jsonEscape(result.value.c_str());
    out += "\"}";
  }
  out += ']';
}

void appendSlotRejected(String& out,
                        const std::vector<SlotFieldResult>& results) {
  out += "\"rejected\":[";
  for (size_t i = 0; i < results.size(); ++i) {
    const SlotFieldResult& result = results[i];
    if (i != 0) {
      out += ',';
    }
    out += "{\"slot\":\"";
    if (result.slot < 10) {
      out += '0';
    }
    out += String(result.slot);
    out += "\",\"field\":\"";
    out += result.field == SlotStore::kRfid
               ? "rfid"
               : (result.field == SlotStore::kName ? "name" : "playlist");
    out += "\",\"value\":\"";
    out += jsonEscape(result.value.c_str());
    out += "\",\"reason\":\"";
    out += jsonEscape(result.reason.c_str());
    out += "\"}";
  }
  out += ']';
}

void appendRegistryApplied(String& out,
                           const std::vector<RegistryFieldResult>& results) {
  out += "\"applied\":[";
  for (size_t i = 0; i < results.size(); ++i) {
    const RegistryFieldResult& result = results[i];
    if (i != 0) {
      out += ',';
    }
    out += "{\"entry\":\"";
    if (result.index < 10) {
      out += '0';
    }
    out += String(result.index);
    out += "\",\"field\":\"";
    out += result.field;
    out += "\",\"value\":\"";
    out += jsonEscape(result.value.c_str());
    out += "\"}";
  }
  out += ']';
}

void appendRegistryRejected(String& out,
                            const std::vector<RegistryFieldResult>& results) {
  out += "\"rejected\":[";
  for (size_t i = 0; i < results.size(); ++i) {
    const RegistryFieldResult& result = results[i];
    if (i != 0) {
      out += ',';
    }
    out += "{\"entry\":\"";
    if (result.index < 10) {
      out += '0';
    }
    out += String(result.index);
    out += "\",\"field\":\"";
    out += result.field;
    out += "\",\"value\":\"";
    out += jsonEscape(result.value.c_str());
    out += "\",\"reason\":\"";
    out += jsonEscape(result.reason.c_str());
    out += "\"}";
  }
  out += ']';
}

void handleSlotsGet() {
  if (!requirePin()) {
    return;
  }
  sendJson(200, slots.tableJson());
}

void handleSlotsPut() {
  if (!requirePin()) {
    return;
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }
  std::vector<SlotFieldResult> applied;
  std::vector<SlotFieldResult> rejected;
  if (!slots.putSlots(doc.root()->get("slots"), applied, rejected, error)) {
    sendError(400, error.c_str());
    return;
  }
  String body;
  body.reserve(512 + (applied.size() + rejected.size()) * 160);
  body += "{\"ok\":";
  body += boolJson(rejected.empty());
  body += ',';
  appendSlotApplied(body, applied);
  body += ',';
  appendSlotRejected(body, rejected);
  body += '}';
  sendJson(200, body);
}

void handleSlotRemove() {
  if (!requirePin()) {
    return;
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }
  int slot = static_cast<int>(jsonLong(doc.root()->get("slot"), 0));
  bool ok = false;
  String message;
  slots.removeSlot(slot, ok, message);
  String body = "{\"ok\":";
  body += boolJson(ok);
  body += ",\"message\":\"";
  body += jsonEscape(message.c_str());
  body += "\"}";
  sendJson(200, body);
}

void handleSlotMove() {
  if (!requirePin()) {
    return;
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }
  int from = static_cast<int>(jsonLong(doc.root()->get("from"), 0));
  int to = static_cast<int>(jsonLong(doc.root()->get("to"), 0));
  bool ok = false;
  String message;
  slots.moveSlot(from, to, ok, message);
  String body = "{\"ok\":";
  body += boolJson(ok);
  body += ",\"message\":\"";
  body += jsonEscape(message.c_str());
  body += "\"}";
  sendJson(200, body);
}

void handleUsersGet() {
  if (!requirePin()) {
    return;
  }
  sendJson(200, registries.usersTableJson());
}

void handleUsersPut() {
  if (!requirePin()) {
    return;
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }
  std::vector<RegistryFieldResult> applied;
  std::vector<RegistryFieldResult> rejected;
  if (!registries.putUsers(doc.root()->get("users"), applied, rejected, error)) {
    sendError(400, error.c_str());
    return;
  }
  String body;
  body.reserve(512 + (applied.size() + rejected.size()) * 160);
  body += "{\"ok\":";
  body += boolJson(rejected.empty());
  body += ',';
  appendRegistryApplied(body, applied);
  body += ',';
  appendRegistryRejected(body, rejected);
  body += ",\"users\":";
  body += registries.usersSummaryJson();
  body += '}';
  sendJson(200, body);
}

void handleUserRemove() {
  if (!requirePin()) {
    return;
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }
  int user = static_cast<int>(jsonLong(doc.root()->get("user"), 0));
  bool ok = false;
  String message;
  registries.removeUser(user, ok, message);
  String body = "{\"ok\":";
  body += boolJson(ok);
  body += ",\"message\":\"";
  body += jsonEscape(message.c_str());
  body += "\",\"selection\":{\"user\":\"";
  body += jsonEscape(selections.user().c_str());
  body += "\",\"device\":\"";
  body += jsonEscape(selections.device().c_str());
  body += "\"}}";
  sendJson(200, body);
}

void handleDevicesGet() {
  if (!requirePin()) {
    return;
  }
  sendJson(200, registries.devicesTableJson());
}

void handleDevicesPut() {
  if (!requirePin()) {
    return;
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }
  std::vector<RegistryFieldResult> applied;
  std::vector<RegistryFieldResult> rejected;
  if (!registries.putDevices(doc.root()->get("devices"), applied, rejected,
                             error)) {
    sendError(400, error.c_str());
    return;
  }
  String body;
  body.reserve(512 + (applied.size() + rejected.size()) * 160);
  body += "{\"ok\":";
  body += boolJson(rejected.empty());
  body += ',';
  appendRegistryApplied(body, applied);
  body += ',';
  appendRegistryRejected(body, rejected);
  body += ",\"devices\":";
  body += registries.devicesSummaryJson();
  body += '}';
  sendJson(200, body);
}

// Phase 10 test hook: make the loop's daily-prune branch run now, so the
// once-per-day retry guard can be verified outside the 03:00 UTC hour.
void handleDebugPruneHour() {
  if (!requirePin()) {
    return;
  }
  bool enabled = true;
  if (server.hasArg("enabled")) {
    enabled = server.arg("enabled") != "0";
  }
  registries.setForcePruneHour(enabled);
  String body = "{\"ok\":true,\"force_hour\":";
  body += boolJson(enabled);
  body += ",\"attempts\":";
  body += static_cast<unsigned long>(registries.pruneAttempts());
  body += '}';
  sendJson(200, body);
}

void handleDeviceRemove() {
  if (!requirePin()) {
    return;
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }
  int device = static_cast<int>(jsonLong(doc.root()->get("device"), 0));
  bool ok = false;
  String message;
  registries.removeDevice(device, ok, message);
  String body = "{\"ok\":";
  body += boolJson(ok);
  body += ",\"message\":\"";
  body += jsonEscape(message.c_str());
  body += "\",\"selection\":{\"user\":\"";
  body += jsonEscape(selections.user().c_str());
  body += "\",\"device\":\"";
  body += jsonEscape(selections.device().c_str());
  body += "\"}}";
  sendJson(200, body);
}

void handleDevicesRefresh() {
  if (!requirePin()) {
    return;
  }
  int added = 0;
  std::vector<String> unmapped;
  String status;
  bool ok = registries.refreshDevices(true, added, unmapped, status);
  String body = "{\"ok\":";
  body += boolJson(ok);
  body += ",\"status\":\"";
  body += jsonEscape(status.c_str());
  body += "\",\"added\":";
  body += added;
  body += ",\"unmapped\":[";
  for (size_t i = 0; i < unmapped.size(); ++i) {
    if (i != 0) {
      body += ',';
    }
    body += "\"";
    body += jsonEscape(unmapped[i].c_str());
    body += "\"";
  }
  body += "],\"devices\":";
  body += registries.devicesSummaryJson();
  body += '}';
  sendJson(200, body);
}

// ---------------------------------------------------------------------------
// Phase 7: Spotify credentials and playback.
// ---------------------------------------------------------------------------

String spotifyDeviceBase() {
  String host = server.hostHeader();
  if (host.length() == 0) {
    host = network.ip();
  }
  if (host.length() == 0) {
    host = "192.168.4.1";
  }
  return String("http://") + host;
}

void sendSpotifyRedirect(const String& base, const String& query) {
  String target = base;
  while (target.endsWith("/")) {
    target.remove(target.length() - 1);
  }
  target += "/#spotify?";
  target += query;
  server.sendHeader("Location", target);
  server.send(302, "text/plain", "");
}

void handleSpotifyLogin() {
  if (!requirePin()) {
    return;
  }
  String url;
  String error;
  if (!spotify.beginAuthorization(spotifyDeviceBase(), url, error)) {
    sendError(400, error.c_str());
    return;
  }
  String body;
  body.reserve(url.length() + 160);
  body += "{\"ok\":true,\"url\":\"";
  body += jsonEscape(url.c_str());
  body += "\",\"redirect_uri\":\"";
  body += jsonEscape(SpotifyClient::kRedirectUri);
  body += "\",\"expires_in\":600}";
  sendJson(200, body);
}

void handleSpotifyCallback() {
  const String base = spotifyDeviceBase();
  const String code = server.arg("code");
  const String state = server.arg("state");
  if (code.length() == 0 || state.length() == 0) {
    sendSpotifyRedirect(base, "login=error&code=missing_code");
    return;
  }
  String device_url;
  String error;
  if (!spotify.validateAuthorizationState(state, device_url, error)) {
    Log.warn("SPOT", "authorization callback rejected: %s", error.c_str());
    sendSpotifyRedirect(base, "login=error&code=state_invalid");
    return;
  }
  const String verifier = spotify.authorizationVerifier();
  if (verifier.length() == 0) {
    sendSpotifyRedirect(base, "login=error&code=verifier_missing");
    return;
  }
  // A background player/device poll can be in flight. Give it a moment to
  // finish instead of failing a login the user just completed in the browser.
  const uint32_t wait_start = millis();
  while (spotify.busy() && millis() - wait_start < 10000) {
    delay(50);
  }
  if (spotify.busy()) {
    sendSpotifyRedirect(base, "login=error&code=busy");
    return;
  }
  if (!spotify.startAuthorize(code, verifier, SpotifyClient::kRedirectUri)) {
    spotify.clearAuthorization();
    sendSpotifyRedirect(base, "login=error&code=busy");
    return;
  }
  SpotifyResult result;
  if (!spotify.takeAuthorizationResult(result, 30000)) {
    spotify.clearAuthorization();
    sendSpotifyRedirect(base, "login=error&code=timeout");
    return;
  }
  spotify.clearAuthorization();
  if (!result.ok) {
    Log.warn("SPOT", "authorization exchange failed");
    sendSpotifyRedirect(base, "login=error&code=exchange_failed");
    return;
  }

  int slot = registries.userIndexForSpotifyAccount(result.account);
  if (slot == 0) {
    slot = registries.userIndexForLabel(result.display_name);
  }
  String user_error;
  if (slot > 0) {
    if (!registries.setSpotifyUserIdentity(slot, result.account,
                                           result.display_name,
                                           user_error)) {
      sendSpotifyRedirect(base, "login=error&code=user_store");
      return;
    }
  } else {
    String message;
    if (!registries.appendUser(result.account, result.display_name, slot,
                               message)) {
      sendSpotifyRedirect(base,
                          message.indexOf("full") >= 0
                              ? "login=error&code=user_slots_full"
                              : "login=error&code=user_store");
      return;
    }
  }
  if (!registries.setUserRefreshToken(slot, result.refresh_token)) {
    sendSpotifyRedirect(base, "login=error&code=token_store");
    return;
  }
  selections.setUser(SelectionStore::canonical(slot));
  char query[64];
  snprintf(query, sizeof(query), "login=ok&slot=%02d", slot);
  sendSpotifyRedirect(base, query);
}

void handleSpotifyGet() {
  if (!requirePin()) {
    return;
  }
  // configJson masks the client id and never includes the secret or refresh
  // token. The onboarding flags let the SPA expand the right section.
  String body = spotify.configJson();
  if (body.endsWith("}")) {
    body.remove(body.length() - 1);
  }
  body += ",\"credentials_configured\":";
  body += boolJson(spotify.appCredentialsSet());
  body += ",\"users_count\":";
  body += registries.userCount();
  body += ",\"user_slots_free\":";
  body += Registries::kUserCount - registries.userCount();
  body += ",\"provisioning\":";
  body += boolJson(network.provisioning());
  body += '}';
  sendJson(200, body);
}

void handleSpotifyPut() {
  if (!requirePin()) {
    return;
  }
  // A background poll may be in flight. Let it finish instead of failing a
  // save the user just submitted.
  const uint32_t save_wait = millis();
  while (spotify.busy() && millis() - save_wait < 10000) {
    delay(50);
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }
  const JsonValue* root = doc.root();
  String client_id = jsonString(root->get("client_id"), "");
  String client_secret = jsonString(root->get("client_secret"), "");
  String refresh_token = jsonString(root->get("refresh_token"), "");
  if (!spotify.saveCredentials(client_id, client_secret, refresh_token, error)) {
    sendError(400, error.c_str());
    return;
  }
  String account;
  String scopes;
  String test_error;
  bool ok = spotify.testNow(test_error, account, scopes);
  String body = "{\"ok\":";
  body += boolJson(ok);
  body += ",\"saved\":true,\"account\":\"";
  body += jsonEscape(account.c_str());
  body += "\",\"scopes\":\"";
  body += jsonEscape(scopes.c_str());
  body += "\",\"error\":\"";
  body += jsonEscape(test_error.c_str());
  body += "\",\"spotify\":";
  body += spotify.configJson();
  body += '}';
  sendJson(200, body);
}

void handleSpotifyTest() {
  if (!requirePin()) {
    return;
  }
  const uint32_t test_wait = millis();
  while (spotify.busy() && millis() - test_wait < 10000) {
    delay(50);
  }
  String error;
  String account;
  String scopes;
  bool ok = spotify.testNow(error, account, scopes);
  String body = "{\"ok\":";
  body += boolJson(ok);
  body += ",\"error\":\"";
  body += jsonEscape(error.c_str());
  body += "\",\"account\":\"";
  body += jsonEscape(account.c_str());
  body += "\",\"scopes\":\"";
  body += jsonEscape(scopes.c_str());
  body += "\",\"spotify\":";
  body += spotify.configJson();
  body += '}';
  sendJson(200, body);
}

void handleDebugPlaybackGet() {
  if (!requirePin()) {
    return;
  }
  sendJson(200, playback.statusJson());
}

void handleDebugPlaybackPost() {
  if (!requirePin()) {
    return;
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }
  String message;
  bool ok = playback.debugCommand(doc.root(), message);
  String body = "{\"ok\":";
  body += boolJson(ok);
  body += ",\"message\":\"";
  body += jsonEscape(message.c_str());
  body += "\",\"playback\":";
  body += playback.statusJson();
  body += ",\"spotify\":";
  body += spotify.stateJson();
  body += '}';
  sendJson(200, body);
}

void handleLikeToggle() {
  if (!requirePin()) {
    return;
  }
  String error;
  const bool ok = playback.toggleLike(error);
  String body = "{\"ok\":";
  body += boolJson(ok);
  body += ",\"liked\":";
  body += boolJson(playback.liked());
  body += ",\"track\":\"";
  body += jsonEscape(playback.trackName().c_str());
  body += "\",\"track_id\":\"";
  body += jsonEscape(playback.trackId().c_str());
  body += "\",\"known\":";
  body += boolJson(playback.likeKnown());
  body += ",\"supported\":";
  body += boolJson(playback.likeSupported());
  body += ",\"error\":\"";
  body += jsonEscape(ok ? "" : error.c_str());
  body += "\",\"spotify\":";
  body += spotify.stateJson();
  body += '}';
  sendJson(200, body);
}

void appendSettingsFields(String& body) {
  const DeviceConfig& cfg = config.config();
  body += "\"settings\":{\"user\":\"";
  body += jsonEscape(selections.user().c_str());
  body += "\",\"device\":\"";
  body += jsonEscape(selections.device().c_str());
  body += "\",\"play_mode\":";
  body += static_cast<unsigned>(cfg.play_mode);
  body += ",\"led_brightness\":";
  body += static_cast<unsigned>(cfg.led_brightness);
  body += ",\"stored_volume\":";
  body += String(cfg.stored_volume, 2);
  body += ",\"shuffle\":";
  body += boolJson(cfg.shuffle);
  body += ",\"repeat\":";
  body += static_cast<unsigned>(cfg.repeat);
  body += ",\"web_pin_enabled\":";
  body += boolJson(cfg.web_pin_enabled);
  body += '}';
}

void appendSelectionsFields(String& body) {
  body += "\"selections\":{\"user\":\"";
  body += jsonEscape(selections.user().c_str());
  body += "\",\"device\":\"";
  body += jsonEscape(selections.device().c_str());
  body += "\"}";
}

void appendSettingsBody(String& body) {
  appendSettingsFields(body);
  body += ',';
  appendSelectionsFields(body);
}

struct SettingsValues {
  bool has_user = false;
  String user;
  bool user_repaired = false;
  bool has_device = false;
  String device;
  bool device_repaired = false;
  bool has_play_mode = false;
  long play_mode = 0;
  bool has_led_brightness = false;
  long led_brightness = 0;
  bool has_stored_volume = false;
  double stored_volume = 0;
  bool has_shuffle = false;
  bool shuffle = false;
  bool has_repeat = false;
  long repeat = 0;
  bool has_web_pin_enabled = false;
  bool web_pin_enabled = false;
};

bool parseJsonIntegerField(const JsonValue* node, long min_value, long max_value,
                           long& out) {
  if (node == nullptr || !node->isNumber()) {
    return false;
  }
  if (node->number < static_cast<double>(min_value) ||
      node->number > static_cast<double>(max_value)) {
    return false;
  }
  long value = static_cast<long>(node->number);
  if (static_cast<double>(value) != node->number) {
    return false;
  }
  out = value;
  return true;
}

// Validate a settings object without touching NVS. The caller applies the
// result only when this returns true, which is what guarantees no partial
// write on PUT /api/settings and on a whole-document import.
bool parseSettingsValues(const JsonValue* node, SettingsValues& values,
                         String& field, String& reason) {
  field = "";
  reason = "";
  if (node == nullptr || !node->isObject()) {
    reason = "settings must be an object";
    return false;
  }

  const JsonValue* user = node->get("user");
  if (user != nullptr) {
    if (!user->isString()) {
      field = "user";
      reason = "must be a string";
      return false;
    }
    String value = user->text;
    value.trim();
    if (value.length() > 0) {
      int number = 0;
      bool needs = false;
      if (!SelectionStore::parseNumber(value, 12, number, needs)) {
        field = "user";
        reason = "must be 01-12";
        return false;
      }
      value = SelectionStore::canonical(number);
      values.user_repaired = needs;
    }
    values.has_user = true;
    values.user = value;
  }

  const JsonValue* device = node->get("device");
  if (device != nullptr) {
    if (!device->isString()) {
      field = "device";
      reason = "must be a string";
      return false;
    }
    String value = device->text;
    value.trim();
    if (value.length() > 0) {
      int number = 0;
      bool needs = false;
      if (!SelectionStore::parseNumber(value, 24, number, needs)) {
        field = "device";
        reason = "must be 01-24";
        return false;
      }
      value = SelectionStore::canonical(number);
      values.device_repaired = needs;
    }
    values.has_device = true;
    values.device = value;
  }

  const JsonValue* play_mode = node->get("play_mode");
  if (play_mode != nullptr) {
    long value = 0;
    if (!parseJsonIntegerField(play_mode, 0, 2, value)) {
      field = "play_mode";
      reason = "must be 0, 1 or 2";
      return false;
    }
    values.has_play_mode = true;
    values.play_mode = value;
  }

  const JsonValue* led = node->get("led_brightness");
  if (led != nullptr) {
    long value = 0;
    if (!parseJsonIntegerField(led, 0, 100, value)) {
      field = "led_brightness";
      reason = "must be an integer 0-100";
      return false;
    }
    values.has_led_brightness = true;
    values.led_brightness = value;
  }

  const JsonValue* volume = node->get("stored_volume");
  if (volume != nullptr) {
    if (!volume->isNumber() || volume->number < 0.0 ||
        volume->number > 1.0) {
      field = "stored_volume";
      reason = "must be a number 0-1";
      return false;
    }
    values.has_stored_volume = true;
    values.stored_volume = volume->number;
  }

  const JsonValue* shuffle = node->get("shuffle");
  if (shuffle != nullptr) {
    if (shuffle->type != JsonValue::kBool) {
      field = "shuffle";
      reason = "must be true or false";
      return false;
    }
    values.has_shuffle = true;
    values.shuffle = shuffle->boolean;
  }

  const JsonValue* repeat = node->get("repeat");
  if (repeat != nullptr) {
    long value = 0;
    if (!parseJsonIntegerField(repeat, 0, 2, value)) {
      field = "repeat";
      reason = "must be 0, 1 or 2";
      return false;
    }
    values.has_repeat = true;
    values.repeat = value;
  }

  const JsonValue* web_pin = node->get("web_pin_enabled");
  if (web_pin != nullptr) {
    if (web_pin->type != JsonValue::kBool) {
      field = "web_pin_enabled";
      reason = "must be true or false";
      return false;
    }
    values.has_web_pin_enabled = true;
    values.web_pin_enabled = web_pin->boolean;
  }

  return true;
}

bool applySettingsValues(const SettingsValues& values) {
  bool ok = true;
  if (values.has_user) {
    ok = selections.setUser(values.user) && ok;
  }
  if (values.has_device) {
    ok = selections.setDevice(values.device) && ok;
  }
  if (values.has_play_mode) {
    ok = config.setPlayMode(static_cast<uint8_t>(values.play_mode)) && ok;
  }
  if (values.has_led_brightness) {
    ok = config.setLedBrightness(static_cast<uint8_t>(values.led_brightness)) &&
         ok;
  }
  if (values.has_stored_volume) {
    ok = config.setStoredVolume(static_cast<float>(values.stored_volume)) && ok;
  }
  if (values.has_shuffle) {
    ok = config.setShuffle(values.shuffle) && ok;
  }
  if (values.has_repeat) {
    ok = config.setRepeat(static_cast<uint8_t>(values.repeat)) && ok;
  }
  if (values.has_web_pin_enabled) {
    ok = config.setWebPinEnabled(values.web_pin_enabled) && ok;
  }
  return ok;
}

void appendAppliedString(String& body, bool& first, const char* key,
                         const String& value) {
  if (!first) {
    body += ',';
  }
  first = false;
  body += '"';
  body += key;
  body += "\":\"";
  body += jsonEscape(value.c_str());
  body += '"';
}

void appendAppliedNumber(String& body, bool& first, const char* key, long value) {
  if (!first) {
    body += ',';
  }
  first = false;
  body += '"';
  body += key;
  body += "\":";
  body += value;
}

void appendAppliedBool(String& body, bool& first, const char* key, bool value) {
  if (!first) {
    body += ',';
  }
  first = false;
  body += '"';
  body += key;
  body += "\":";
  body += boolJson(value);
}

void handleSettingsGet() {
  if (!requirePin()) {
    return;
  }
  String body = "{";
  appendSettingsBody(body);
  body += '}';
  sendJson(200, body);
}

void handleSettingsPut() {
  if (!requirePin()) {
    return;
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }

  // Accept { settings: {...} } (plan section 3) and a flat object (the Phase 2
  // shape). Validate every supplied field before applying any of them.
  const JsonValue* settings_node = doc.root()->get("settings");
  if (settings_node != nullptr && !settings_node->isObject()) {
    sendError(400, "settings must be an object");
    return;
  }
  const JsonValue* node = settings_node != nullptr ? settings_node : doc.root();
  SettingsValues values;
  String field;
  String reason;
  if (!parseSettingsValues(node, values, field, reason)) {
    String message = field.length() > 0 ? field + ": " + reason : reason;
    sendError(400, message.c_str());
    return;
  }
  if (!applySettingsValues(values)) {
    sendError(500, "failed to save settings");
    return;
  }

  String body = "{\"ok\":true,\"applied\":{";
  bool first = true;
  if (values.has_user) {
    appendAppliedString(body, first, "user", selections.user());
  }
  if (values.has_device) {
    appendAppliedString(body, first, "device", selections.device());
  }
  if (values.has_play_mode) {
    appendAppliedNumber(body, first, "play_mode",
                        static_cast<long>(config.config().play_mode));
  }
  if (values.has_led_brightness) {
    appendAppliedNumber(body, first, "led_brightness",
                        static_cast<long>(config.config().led_brightness));
  }
  if (values.has_stored_volume) {
    appendAppliedString(body, first, "stored_volume",
                        String(config.config().stored_volume, 2));
  }
  if (values.has_shuffle) {
    appendAppliedBool(body, first, "shuffle", config.config().shuffle);
  }
  if (values.has_repeat) {
    appendAppliedNumber(body, first, "repeat",
                        static_cast<long>(config.config().repeat));
  }
  if (values.has_web_pin_enabled) {
    appendAppliedBool(body, first, "web_pin_enabled",
                      config.webPinEnabled());
  }
  body += "},\"repaired\":{\"user\":";
  body += boolJson(values.user_repaired);
  body += ",\"device\":";
  body += boolJson(values.device_repaired);
  body += "},";
  appendSettingsBody(body);
  body += '}';
  sendJson(200, body);
}

// ---------------------------------------------------------------------------
// Phase 3: PIN, notifications, configuration export/import and web OTA.
// ---------------------------------------------------------------------------

void handlePinStatus() {
  String body = "{\"ok\":true,\"pin_set\":true,\"is_default\":";
  body += boolJson(config.pinIsDefault());
  body += ",\"web_pin_enabled\":";
  body += boolJson(config.webPinEnabled());
  body += ",\"must_change\":";
  body += boolJson(config.pinIsDefault() && config.webPinEnabled());
  body += '}';
  sendJson(200, body);
}

void handlePinVerify() {
  // With the gate disabled there is nothing to verify; report success so an
  // old client that probes it does not see a spurious failure.
  if (!config.webPinEnabled()) {
    sendJson(200, "{\"ok\":true,\"must_change\":false}");
    return;
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }
  const JsonValue* node = doc.root()->get("pin");
  if (node == nullptr || !node->isString()) {
    sendError(400, "pin must be a string");
    return;
  }
  String candidate = node->text;
  candidate.trim();
  if (!config.verifyPin(candidate)) {
    // Never log the supplied value.
    sendPinError(401, "wrong PIN");
    return;
  }
  String body = "{\"ok\":true,\"must_change\":";
  body += boolJson(config.pinIsDefault());
  body += '}';
  sendJson(200, body);
}

void handlePinPut() {
  // The factory PIN may change itself and nothing else.
  if (!requirePin(true)) {
    return;
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }
  const JsonValue* node = doc.root()->get("new");
  if (node == nullptr) {
    node = doc.root()->get("pin");
  }
  if (node == nullptr || !node->isString()) {
    sendError(400, "new must be a six-digit string");
    return;
  }
  String value = node->text;
  value.trim();
  if (value.length() != 6) {
    sendError(400, "new must be exactly six digits");
    return;
  }
  for (size_t i = 0; i < value.length(); ++i) {
    if (value[i] < '0' || value[i] > '9') {
      sendError(400, "new must be exactly six digits");
      return;
    }
  }
  if (config.verifyPin(value)) {
    sendError(400, "new PIN must differ from the current PIN");
    return;
  }
  if (!config.setPin(value)) {
    sendError(500, "failed to save the PIN");
    return;
  }
  Log.warn("PIN", "web PIN changed (value not logged)");
  sendJson(200, "{\"ok\":true,\"must_change\":false}");
}

void handleNotifications() {
  if (!requirePin()) {
    return;
  }
  sendJson(200, notifications.json());
}

void handleNotificationsCatalogue() {
  if (!requirePin()) {
    return;
  }
  sendJson(200, notifications.catalogueJson());
}

void handleDebugNotification() {
  if (!requirePin()) {
    return;
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }
  const JsonValue* code = doc.root()->get("code");
  if (code == nullptr || !code->isString()) {
    sendError(400, "code must be a string");
    return;
  }
  if (!notifications.emitDemo(code->text.c_str())) {
    sendError(404, "unknown notification code");
    return;
  }
  String body = "{\"ok\":true,\"code\":\"";
  body += jsonEscape(code->text.c_str());
  body += "\"}";
  sendJson(200, body);
}

String twoDigitKey(int number);

void appendIsoTime(String& out) {
  time_t now = time(nullptr);
  if (now < static_cast<time_t>(1600000000)) {
    return;
  }
  struct tm tm_value;
  if (gmtime_r(&now, &tm_value) == nullptr) {
    return;
  }
  char buffer[32];
  if (strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &tm_value) > 0) {
    out += buffer;
  }
}

String buildConfigDocument() {
  const DeviceConfig& cfg = config.config();
  String out;
  out.reserve(14000);
  out += "{\"format\":\"vulpdex-config\",\"version\":1,\"captured_at\":\"";
  appendIsoTime(out);
  out += "\",\"slots\":{";
  bool first = true;
  for (int i = 0; i < SlotStore::kCount; ++i) {
    if (slots.slotEmpty(i)) {
      continue;
    }
    const SlotRecord& record = slots.at(i);
    if (!first) {
      out += ',';
    }
    first = false;
    out += '"';
    out += twoDigitKey(i + 1);
    out += "\":{\"rfid\":\"";
    out += jsonEscape(record.rfid);
    out += "\",\"name\":\"";
    out += jsonEscape(record.name);
    out += "\",\"playlist\":\"";
    out += jsonEscape(record.playlist);
    out += "\"}";
  }

  out += "},\"users\":{";
  first = true;
  for (int i = 0; i < Registries::kUserCount; ++i) {
    const UserRecord& record = registries.userAt(i);
    if (!record.used()) {
      continue;
    }
    if (!first) {
      out += ',';
    }
    first = false;
    out += '"';
    out += twoDigitKey(i + 1);
    out += "\":{\"account\":\"";
    out += jsonEscape(record.account);
    out += "\",\"label\":\"";
    out += jsonEscape(record.label);
    out += "\"}";
  }

  out += "},\"devices\":{";
  first = true;
  for (int i = 0; i < Registries::kDeviceCount; ++i) {
    const DeviceRecord& record = registries.deviceAt(i);
    if (!record.used()) {
      continue;
    }
    if (!first) {
      out += ',';
    }
    first = false;
    out += '"';
    out += twoDigitKey(i + 1);
    out += "\":{\"source\":\"";
    out += jsonEscape(record.source);
    out += "\",\"alias\":\"";
    out += jsonEscape(record.alias);
    out += "\",\"last_seen_day\":";
    out += static_cast<unsigned long>(record.last_seen_day);
    out += '}';
  }

  out += "},\"settings\":{\"user\":\"";
  out += jsonEscape(selections.user().c_str());
  out += "\",\"device\":\"";
  out += jsonEscape(selections.device().c_str());
  out += "\",\"play_mode\":";
  out += static_cast<unsigned>(cfg.play_mode);
  out += ",\"led_brightness\":";
  out += static_cast<unsigned>(cfg.led_brightness);
  out += ",\"stored_volume\":";
  out += String(cfg.stored_volume, 2);
  out += ",\"shuffle\":";
  out += boolJson(cfg.shuffle);
  out += ",\"repeat\":";
  out += static_cast<unsigned>(cfg.repeat);
  out += ",\"web_pin_enabled\":";
  out += boolJson(cfg.web_pin_enabled);
  out += "}}";
  return out;
}

void handleConfigExport() {
  if (!requirePin()) {
    return;
  }
  String body = buildConfigDocument();
  server.sendHeader("Content-Disposition",
                    "attachment; filename=vulpdex-config.json");
  sendJson(200, body);
}

struct ImportReject {
  String table;
  String entry;
  String field;
  String value;
  String reason;
};

void addImportReject(std::vector<ImportReject>& rejects, const char* table,
                     const String& entry, const char* field,
                     const String& value, const String& reason) {
  ImportReject reject;
  reject.table = table;
  reject.entry = entry;
  reject.field = field;
  reject.value = value;
  reject.reason = reason;
  rejects.push_back(reject);
}

String twoDigitKey(int number) {
  char buffer[3];
  snprintf(buffer, sizeof(buffer), "%02d", number);
  return String(buffer);
}

bool parseImportKey(const String& key, int max, int& out) {
  String trimmed = key;
  trimmed.trim();
  if (trimmed.length() == 0 || trimmed.length() > 2) {
    return false;
  }
  for (size_t i = 0; i < trimmed.length(); ++i) {
    if (trimmed[i] < '0' || trimmed[i] > '9') {
      return false;
    }
  }
  int value = trimmed.toInt();
  if (value < 1 || value > max) {
    return false;
  }
  out = value;
  return true;
}

void importSlots(const JsonValue* node, std::vector<SlotRecord>& out,
                 std::vector<ImportReject>& rejects) {
  out.assign(SlotStore::kCount, SlotRecord());
  if (node == nullptr || !node->isObject()) {
    addImportReject(rejects, "slots", "-", "-", "",
                    "slots must be an object");
    return;
  }
  for (const auto& member : node->members) {
    int slot = 0;
    if (!parseImportKey(member.first, SlotStore::kCount, slot)) {
      addImportReject(rejects, "slots", member.first, "-", "",
                      "invalid slot key");
      continue;
    }
    const JsonValue* fields = member.second;
    if (fields == nullptr || !fields->isObject()) {
      addImportReject(rejects, "slots", member.first, "-", "",
                      "slot must be an object");
      continue;
    }
    SlotRecord record;
    bool ok = true;

    const JsonValue* rfid = fields->get("rfid");
    if (rfid != nullptr) {
      if (!rfid->isString()) {
        addImportReject(rejects, "slots", member.first, "rfid", "",
                        "rfid must be a string");
        ok = false;
      } else {
        String value = rfid->text;
        value.trim();
        if (value.length() > 64) {
          addImportReject(rejects, "slots", member.first, "rfid", value,
                          "rfid longer than 64 characters");
          ok = false;
        } else {
          copyField(record.rfid, sizeof(record.rfid), value);
        }
      }
    }

    const JsonValue* name = fields->get("name");
    if (name != nullptr) {
      if (!name->isString()) {
        addImportReject(rejects, "slots", member.first, "name", "",
                        "name must be a string");
        ok = false;
      } else {
        String value = name->text;
        value.trim();
        if (value.length() > 64) {
          addImportReject(rejects, "slots", member.first, "name", value,
                          "name longer than 64 characters");
          ok = false;
        } else {
          copyField(record.name, sizeof(record.name), value);
        }
      }
    }

    const JsonValue* playlist = fields->get("playlist");
    if (playlist != nullptr) {
      if (!playlist->isString()) {
        addImportReject(rejects, "slots", member.first, "playlist", "",
                        "playlist must be a string");
        ok = false;
      } else {
        String value = playlist->text;
        value.trim();
        if (value.length() > 255) {
          addImportReject(rejects, "slots", member.first, "playlist", value,
                          "playlist longer than 255 characters");
          ok = false;
        } else {
          String canonical;
          String reason;
          if (!SlotStore::normalizePlaylist(value, canonical, reason)) {
            addImportReject(rejects, "slots", member.first, "playlist", value,
                            String("invalid playlist: ") + reason);
            ok = false;
          } else {
            copyField(record.playlist, sizeof(record.playlist), canonical);
          }
        }
      }
    }

    if (ok) {
      out[slot - 1] = record;
    }
  }

  for (int i = 0; i < SlotStore::kCount; ++i) {
    if (out[i].rfid[0] == '\0') {
      continue;
    }
    for (int j = i + 1; j < SlotStore::kCount; ++j) {
      if (out[j].rfid[0] == '\0') {
        continue;
      }
      if (strcmp(out[i].rfid, out[j].rfid) == 0) {
        addImportReject(rejects, "slots", twoDigitKey(j + 1), "rfid",
                        String(out[j].rfid),
                        String("duplicate RFID (also in slot ") +
                            twoDigitKey(i + 1) + ")");
      }
    }
  }
}

void importUsers(const JsonValue* node, std::vector<UserRecord>& out,
                 std::vector<ImportReject>& rejects) {
  out.assign(Registries::kUserCount, UserRecord());
  if (node == nullptr || !node->isObject()) {
    addImportReject(rejects, "users", "-", "-", "",
                    "users must be an object");
    return;
  }
  for (const auto& member : node->members) {
    int user = 0;
    if (!parseImportKey(member.first, Registries::kUserCount, user)) {
      addImportReject(rejects, "users", member.first, "-", "",
                      "invalid user key");
      continue;
    }
    const JsonValue* entry = member.second;
    if (entry == nullptr || !entry->isObject()) {
      addImportReject(rejects, "users", member.first, "-", "",
                      "user must be an object");
      continue;
    }
    UserRecord record;
    bool ok = true;

    const JsonValue* account = entry->get("account");
    if (account != nullptr) {
      if (!account->isString()) {
        addImportReject(rejects, "users", member.first, "account", "",
                        "account must be a string");
        ok = false;
      } else {
        String value = account->text;
        value.trim();
        if (value.length() > 64) {
          addImportReject(rejects, "users", member.first, "account", value,
                          "account longer than 64 characters");
          ok = false;
        } else {
          copyField(record.account, sizeof(record.account), value);
        }
      }
    }

    const JsonValue* label = entry->get("label");
    if (label != nullptr) {
      if (!label->isString()) {
        addImportReject(rejects, "users", member.first, "label", "",
                        "label must be a string");
        ok = false;
      } else {
        String value = label->text;
        value.trim();
        if (value.length() > 64) {
          addImportReject(rejects, "users", member.first, "label", value,
                          "label longer than 64 characters");
          ok = false;
        } else {
          copyField(record.label, sizeof(record.label), value);
        }
      }
    }

    if (ok && record.account[0] == '\0' && record.label[0] != '\0') {
      addImportReject(rejects, "users", member.first, "account", "",
                      "account required when a label is set");
      ok = false;
    }
    if (ok) {
      out[user - 1] = record;
    }
  }
}

void importDevices(const JsonValue* node, std::vector<DeviceRecord>& out,
                   std::vector<ImportReject>& rejects) {
  out.assign(Registries::kDeviceCount, DeviceRecord());
  if (node == nullptr || !node->isObject()) {
    addImportReject(rejects, "devices", "-", "-", "",
                    "devices must be an object");
    return;
  }
  for (const auto& member : node->members) {
    int device = 0;
    if (!parseImportKey(member.first, Registries::kDeviceCount, device)) {
      addImportReject(rejects, "devices", member.first, "-", "",
                      "invalid device key");
      continue;
    }
    const JsonValue* entry = member.second;
    if (entry == nullptr || !entry->isObject()) {
      addImportReject(rejects, "devices", member.first, "-", "",
                      "device must be an object");
      continue;
    }
    const JsonValue* source = entry->get("source");
    if (source == nullptr || !source->isString()) {
      addImportReject(rejects, "devices", member.first, "source", "",
                      "source must be a string");
      continue;
    }
    String value = source->text;
    value.trim();
    if (value.length() > 128) {
      addImportReject(rejects, "devices", member.first, "source", value,
                      "source longer than 128 characters");
      continue;
    }
    DeviceRecord record;
    copyField(record.source, sizeof(record.source), value);

    const JsonValue* alias = entry->get("alias");
    if (alias != nullptr) {
      if (!alias->isString()) {
        addImportReject(rejects, "devices", member.first, "alias", "",
                        "alias must be a string");
        continue;
      }
      String alias_value = alias->text;
      alias_value.trim();
      if (alias_value.length() > 128) {
        addImportReject(rejects, "devices", member.first, "alias", alias_value,
                        "alias longer than 128 characters");
        continue;
      }
      copyField(record.alias, sizeof(record.alias), alias_value);
    }

    const JsonValue* day = entry->get("last_seen_day");
    if (day != nullptr) {
      long parsed = 0;
      if (!parseJsonIntegerField(day, 0, 2147483647L, parsed)) {
        addImportReject(rejects, "devices", member.first, "last_seen_day", "",
                        "last_seen_day must be a non-negative integer");
        continue;
      }
      record.last_seen_day = static_cast<uint32_t>(parsed);
    }
    if (record.source[0] == '\0') {
      record = DeviceRecord();
    }
    out[device - 1] = record;
  }
}

void appendImportRejected(String& out,
                          const std::vector<ImportReject>& rejects) {
  out += "\"rejected\":[";
  for (size_t i = 0; i < rejects.size(); ++i) {
    if (i != 0) {
      out += ',';
    }
    const ImportReject& reject = rejects[i];
    out += "{\"table\":\"";
    out += jsonEscape(reject.table.c_str());
    out += "\",\"entry\":\"";
    out += jsonEscape(reject.entry.c_str());
    out += "\",\"field\":\"";
    out += jsonEscape(reject.field.c_str());
    out += "\",\"value\":\"";
    out += jsonEscape(reject.value.c_str());
    out += "\",\"reason\":\"";
    out += jsonEscape(reject.reason.c_str());
    out += "\"}";
  }
  out += ']';
}

void handleConfigImport() {
  if (!requirePin()) {
    return;
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }
  const JsonValue* root = doc.root();
  std::vector<ImportReject> rejects;

  const JsonValue* format = root->get("format");
  // Accept both the current format and the pre-0.12.0 "jukeslot-config" one,
  // so an existing export imports unchanged.
  if (format == nullptr || !format->isString() ||
      (format->text != "vulpdex-config" &&
       format->text != "jukeslot-config")) {
    addImportReject(rejects, "document", "-", "format",
                    format != nullptr && format->isString() ? format->text : "",
                    "format must be vulpdex-config");
  }
  const JsonValue* version = root->get("version");
  long version_value = 0;
  if (!parseJsonIntegerField(version, 1, 1, version_value)) {
    addImportReject(rejects, "document", "-", "version", "",
                    "version must be 1");
  }

  std::vector<SlotRecord> next_slots;
  std::vector<UserRecord> next_users;
  std::vector<DeviceRecord> next_devices;
  importSlots(root->get("slots"), next_slots, rejects);
  importUsers(root->get("users"), next_users, rejects);
  importDevices(root->get("devices"), next_devices, rejects);

  SettingsValues settings;
  const JsonValue* settings_node = root->get("settings");
  bool has_settings = settings_node != nullptr;
  if (has_settings) {
    String field;
    String reason;
    if (!parseSettingsValues(settings_node, settings, field, reason)) {
      addImportReject(rejects, "settings", "-", field.c_str(), "",
                      reason);
    }
  }

  if (!rejects.empty()) {
    String body = "{\"ok\":false,\"applied\":{},";
    appendImportRejected(body, rejects);
    body += ",\"message\":\"document rejected; no changes applied\"}";
    Log.warn("CONFIG", "import rejected: %d field(s), nothing applied",
             static_cast<int>(rejects.size()));
    sendJson(200, body);
    return;
  }

  if (!slots.replaceAll(next_slots) ||
      !registries.replaceUsers(next_users) ||
      !registries.replaceDevices(next_devices)) {
    sendError(500, "failed to apply the configuration");
    return;
  }
  if (has_settings && !applySettingsValues(settings)) {
    sendError(500, "failed to apply imported settings");
    return;
  }
  registries.healUserSelection("import");

  int slot_count = 0;
  for (const SlotRecord& record : next_slots) {
    if (record.rfid[0] != '\0' || record.name[0] != '\0' ||
        record.playlist[0] != '\0') {
      ++slot_count;
    }
  }
  int user_count = 0;
  for (const UserRecord& record : next_users) {
    if (record.used()) {
      ++user_count;
    }
  }
  int device_count = 0;
  for (const DeviceRecord& record : next_devices) {
    if (record.used()) {
      ++device_count;
    }
  }

  String body = "{\"ok\":true,\"applied\":{\"slots\":";
  body += slot_count;
  body += ",\"users\":";
  body += user_count;
  body += ",\"devices\":";
  body += device_count;
  body += ",\"settings\":";
  body += boolJson(has_settings);
  body += "},\"rejected\":[]}";
  Log.warn("CONFIG",
           "import applied: %d slots, %d users, %d devices, settings=%d",
           slot_count, user_count, device_count, has_settings ? 1 : 0);
  sendJson(200, body);
}

bool otaAuthorized(String& message, int& code, bool& must_change) {
  must_change = false;
  if (!config.webPinEnabled()) {
    return true;
  }
  const String supplied = suppliedPin();
  if (supplied.length() == 0) {
    message = "PIN required";
    code = 401;
    return false;
  }
  if (!config.verifyPin(supplied)) {
    message = "wrong PIN";
    code = 401;
    return false;
  }
  if (config.pinIsDefault()) {
    message = "PIN change required";
    code = 403;
    must_change = true;
    return false;
  }
  return true;
}

void resetOtaState() {
  ota_state = OtaState::Idle;
  ota_error = "";
  ota_http_code = 0;
  ota_total = 0;
  ota_written = 0;
  ota_multipart = false;
}

String updateErrorMessage() {
  const char* message = Update.errorString();
  return message != nullptr ? String(message) : String("update failed");
}

// Streaming raw-body callback. WebServer calls this for a non-multipart POST
// registered with an upload handler, so the firmware never lands in RAM.
void handleOtaRaw() {
  const String content_type = server.header("Content-Type");
  if (content_type.startsWith("multipart/")) {
    ota_multipart = true;
    return;
  }
  if (ota_multipart) {
    return;
  }

  // server.raw() is only valid on the raw path; the multipart guard above
  // keeps this callback from touching it during an unsupported form upload.
  HTTPRaw& raw = server.raw();
  switch (raw.status) {
    case RAW_START: {
      resetOtaState();
      String message;
      int code = 0;
      bool must_change = false;
      if (!otaAuthorized(message, code, must_change)) {
        ota_state = OtaState::Denied;
        ota_error = message;
        ota_http_code = code;
        Log.warn("OTA", "web update refused: %s", message.c_str());
        return;
      }
      size_t total = static_cast<size_t>(server.clientContentLength());
      if (total == 0 || total > 0x1A0000UL) {
        ota_state = OtaState::Denied;
        ota_error = "invalid firmware size";
        ota_http_code = 400;
        Log.warn("OTA", "web update refused: invalid size %lu",
                 static_cast<unsigned long>(total));
        return;
      }
      if (!Update.begin(total, U_FLASH)) {
        ota_state = OtaState::Denied;
        ota_error = updateErrorMessage();
        ota_http_code = 500;
        Log.error("OTA", "Update.begin failed: %s", ota_error.c_str());
        return;
      }
      ota_state = OtaState::Active;
      ota_total = total;
      ota_written = 0;
      Log.warn("OTA", "web update start, %lu bytes",
               static_cast<unsigned long>(total));
      break;
    }
    case RAW_WRITE: {
      if (ota_state != OtaState::Active) {
        return;
      }
      size_t written = Update.write(raw.buf, raw.currentSize);
      if (written != raw.currentSize) {
        ota_error = updateErrorMessage();
        Update.abort();
        ota_state = OtaState::Failed;
        ota_http_code = 500;
        Log.error("OTA", "web update write failed: %s", ota_error.c_str());
        return;
      }
      ota_written += written;
      yield();
      break;
    }
    case RAW_END: {
      if (ota_state != OtaState::Active) {
        return;
      }
      if (ota_written != ota_total) {
        ota_error = "short upload";
        Update.abort();
        ota_state = OtaState::Failed;
        ota_http_code = 400;
        Log.error("OTA", "web update short: %lu of %lu bytes",
                  static_cast<unsigned long>(ota_written),
                  static_cast<unsigned long>(ota_total));
        return;
      }
      if (!Update.end(true)) {
        ota_error = updateErrorMessage();
        ota_state = OtaState::Failed;
        ota_http_code = 500;
        Log.error("OTA", "Update.end failed: %s", ota_error.c_str());
        return;
      }
      ota_state = OtaState::Done;
      Log.warn("OTA", "web update complete, %lu bytes, rebooting",
               static_cast<unsigned long>(ota_written));
      break;
    }
    case RAW_ABORTED: {
      if (ota_state == OtaState::Active) {
        Update.abort();
        ota_state = OtaState::Failed;
        ota_error = "upload aborted";
        ota_http_code = 400;
        Log.warn("OTA", "web update aborted");
      }
      break;
    }
  }
}

void handleOta() {
  if (ota_multipart) {
    resetOtaState();
    sendError(400,
              "multipart upload is not supported; send the binary as a raw "
              "body with Content-Type: application/octet-stream");
    return;
  }
  if (ota_state == OtaState::Done) {
    String body = "{\"ok\":true,\"size\":";
    body += static_cast<unsigned long>(ota_written);
    body += ",\"reboot\":true}";
    sendJson(200, body);
    restart_pending = true;
    restart_at_ms = millis() + 1200;
    resetOtaState();
    return;
  }
  if (ota_state == OtaState::Denied || ota_state == OtaState::Failed) {
    const int code = ota_http_code != 0 ? ota_http_code : 400;
    String body = "{\"ok\":false,\"error\":\"";
    body += jsonEscape(ota_error.c_str());
    body += '"';
    if (code == 403) {
      body += ",\"must_change\":true";
    }
    body += '}';
    resetOtaState();
    sendJson(code, body);
    return;
  }

  // No raw stream happened: this is a POST with no body or an unsupported
  // form. Report the PIN state first, then the missing body.
  resetOtaState();
  if (!requirePin()) {
    return;
  }
  sendError(400,
            "firmware body required (send Content-Type: application/octet-stream)");
}

// True when the request's Accept-Encoding names gzip with a non-zero quality.
// A plain curl or an old client sends no gzip token and gets the raw page.
bool clientAcceptsGzip() {
  if (!server.hasHeader("Accept-Encoding")) {
    return false;
  }
  String header = server.header("Accept-Encoding");
  header.toLowerCase();
  int start = 0;
  while (start < static_cast<int>(header.length())) {
    int comma = header.indexOf(',', start);
    String token = comma < 0 ? header.substring(start)
                             : header.substring(start, comma);
    token.trim();
    if (token.startsWith("gzip")) {
      int quality = token.indexOf("q=");
      if (quality < 0 || token.substring(quality + 2).toFloat() > 0.0f) {
        return true;
      }
    }
    if (comma < 0) {
      break;
    }
    start = comma + 1;
  }
  return false;
}

void handleSpa() {
  // Serve the gzip image when the client accepts it, the plain page otherwise.
  // Both carry an exact Content-Length and go out in small chunks so one giant
  // TCP write cannot be cut short on the lossy hotspot. The compressed body is
  // about 12 KB instead of 47 KB, which is what this link carries reliably.
  const bool gzip = clientAcceptsGzip() && kSpaPageGzLen > 0;
  const char* body = gzip ? reinterpret_cast<const char*>(kSpaPageGz)
                          : kSpaPage;
  const size_t total = gzip ? kSpaPageGzLen : kSpaPageLen;
  server.sendHeader("Cache-Control", "no-store");
  server.sendHeader("X-Content-Type-Options", "nosniff");
  server.sendHeader("Vary", "Accept-Encoding");
  if (gzip) {
    server.sendHeader("Content-Encoding", "gzip");
  }
  server.setContentLength(total);
  server.send(200, "text/html", "");
  constexpr size_t kChunk = 2048;
  for (size_t offset = 0; offset < total; offset += kChunk) {
    size_t length = total - offset;
    if (length > kChunk) {
      length = kChunk;
    }
    server.sendContent_P(body + offset, length);
    yield();
    delay(1);
  }
}

void handleDebugReader() {
  if (!requirePin()) {
    return;
  }
  String body = "{\"enabled\":";
  body += boolJson(reader.enabled());
  body += ",\"initialized\":";
  body += boolJson(reader.initialized());
  body += ",\"polls\":";
  body += static_cast<unsigned long>(reader.polls());
  body += ",\"failures\":";
  body += static_cast<unsigned long>(reader.failures());
  body += ",\"consecutive_failures\":";
  body += static_cast<unsigned long>(reader.consecutiveFailures());
  body += ",\"recoveries\":";
  body += static_cast<unsigned long>(reader.recoveries());
  body += ",\"tag1\":\"";
  body += jsonEscape(reader.tag1().c_str());
  body += "\",\"tag2\":\"";
  body += jsonEscape(reader.tag2().c_str());
  body += "\",\"count\":";
  body += reader.count();
  body += ",\"transaction_active\":";
  body += boolJson(reader.transactionActive());
  body += ",\"ack_failures\":";
  body += static_cast<unsigned long>(reader.ackFailures());
  body += ",\"response_timeouts\":";
  body += static_cast<unsigned long>(reader.responseTimeouts());
  body += ",\"parse_failures\":";
  body += static_cast<unsigned long>(reader.parseFailures());
  body += ",\"max_ack_ms\":";
  body += static_cast<unsigned long>(reader.maxAckMs());
  body += ",\"max_response_ms\":";
  body += static_cast<unsigned long>(reader.maxResponseMs());
  body += "}";
  sendJson(200, body);
}

void handleDebugReaderStop() {
  if (!requirePin()) {
    return;
  }
  reader.setEnabled(false);
  sendJson(200, "{\"ok\":true,\"enabled\":false}");
}

// Phase 10 test hook: force N consecutive poll failures (query ?count=N,
// default 5) to exercise the in-place stall recovery without unplugging the
// PN532.
void handleDebugReaderFail() {
  if (!requirePin()) {
    return;
  }
  long count = 5;
  if (server.hasArg("count")) {
    count = server.arg("count").toInt();
  }
  if (count < 1) {
    count = 1;
  }
  if (count > 64) {
    count = 64;
  }
  reader.forcePollFailures(static_cast<uint32_t>(count));
  String body = "{\"ok\":true,\"forced\":";
  body += count;
  body += "}";
  sendJson(200, body);
}

void handleDebugReaderStart() {
  if (!requirePin()) {
    return;
  }
  reader.setEnabled(true);
  sendJson(200, "{\"ok\":true,\"enabled\":true}");
}

void handleDebugReaderInject() {
  if (!requirePin()) {
    return;
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }
  const JsonValue* clear = doc.root()->get("clear");
  if (clear != nullptr && clear->type == JsonValue::kBool && clear->boolean) {
    reader.clearInjected();
    sendJson(200, "{\"ok\":true,\"injected\":false}");
    return;
  }
  const JsonValue* tag = doc.root()->get("tag");
  if (tag == nullptr || !tag->isString() || tag->text.length() == 0) {
    sendError(400, "tag required (or clear=true)");
    return;
  }
  String tag2;
  const JsonValue* second = doc.root()->get("tag2");
  if (second != nullptr && second->isString()) {
    tag2 = second->text;
  }
  int hold = static_cast<int>(jsonLong(doc.root()->get("hold_ms"), 3000));
  reader.inject(tag->text, tag2, hold > 0 ? static_cast<uint32_t>(hold) : 3000);
  String body = "{\"ok\":true,\"tag\":\"";
  body += jsonEscape(tag->text.c_str());
  body += "\",\"tag2\":\"";
  body += jsonEscape(tag2.c_str());
  body += "\",\"hold_ms\":";
  body += hold;
  body += '}';
  sendJson(200, body);
}

void handleDebugNotifications() {
  if (!requirePin()) {
    return;
  }
  sendJson(200, notifications.json());
}

// Phase 8: tag handler mirror and a marked command hook. The hook runs the
// same command path as a cartridge placement; it exists so commands can be
// exercised without writing temporary slot records.
void handleDebugTagsGet() {
  if (!requirePin()) {
    return;
  }
  sendJson(200, tag_handler.statusJson());
}

void handleDebugTagsPost() {
  if (!requirePin()) {
    return;
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }
  String op = jsonString(doc.root()->get("op"), "");
  if (op.length() == 0) {
    sendError(400, "op is required");
    return;
  }
  String arg = jsonString(doc.root()->get("arg"), "");
  String message;
  bool ok = tag_handler.debugCommand(op, arg, message);
  String body = "{\"ok\":";
  body += boolJson(ok);
  body += ",\"message\":\"";
  body += jsonEscape(message.c_str());
  body += "\",\"tag_handler\":";
  body += tag_handler.statusJson();
  body += '}';
  sendJson(ok ? 200 : 400, body);
}

void handleDebugProvider() {
  if (!requirePin()) {
    return;
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }
  const JsonValue* clear = doc.root()->get("clear");
  if (clear != nullptr && clear->type == JsonValue::kBool && clear->boolean) {
    test_provider.clear();
    // Phase 7: clearing the test hook returns the registry to the real
    // Spotify-backed provider.
    registries.setProvider(&playback);
    sendJson(200, "{\"ok\":true,\"available\":false,\"sources\":[]}");
    return;
  }
  const JsonValue* available_node = doc.root()->get("available");
  bool available = true;
  if (available_node != nullptr && available_node->type == JsonValue::kBool) {
    available = available_node->boolean;
  }
  std::vector<String> sources;
  const JsonValue* sources_node = doc.root()->get("sources");
  if (sources_node != nullptr) {
    if (!sources_node->isArray()) {
      sendError(400, "sources must be an array of strings");
      return;
    }
    for (const JsonValue* item : sources_node->items) {
      if (item == nullptr || !item->isString()) {
        sendError(400, "sources must be an array of strings");
        return;
      }
      sources.push_back(item->text);
    }
  }
  test_provider.set(available, sources);
  registries.setProvider(&test_provider);
  String body = "{\"ok\":true,\"available\":";
  body += boolJson(available);
  body += ",\"sources\":[";
  for (size_t i = 0; i < sources.size(); ++i) {
    if (i != 0) {
      body += ',';
    }
    body += "\"";
    body += jsonEscape(sources[i].c_str());
    body += "\"";
  }
  body += "]}";
  sendJson(200, body);
}

void handleDebugAgeDevice() {
  if (!requirePin()) {
    return;
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }
  int device = static_cast<int>(jsonLong(doc.root()->get("device"), 0));
  int days = static_cast<int>(jsonLong(doc.root()->get("days"), 0));
  if (days < 0) {
    days = 0;
  }
  String message;
  bool ok = registries.ageDevice(device, static_cast<uint32_t>(days), message);
  String body = "{\"ok\":";
  body += boolJson(ok);
  body += ",\"message\":\"";
  body += jsonEscape(message.c_str());
  body += "\",\"devices\":";
  body += registries.devicesSummaryJson();
  body += '}';
  sendJson(200, body);
}

void handleDebugPrune() {
  if (!requirePin()) {
    return;
  }
  int pruned = 0;
  String status;
  bool ran = registries.pruneDevices(true, pruned, status);
  String body = "{\"ok\":";
  body += boolJson(ran);
  body += ",\"status\":\"";
  body += jsonEscape(status.c_str());
  body += "\",\"pruned\":";
  body += pruned;
  body += ",\"selection\":{\"user\":\"";
  body += jsonEscape(selections.user().c_str());
  body += "\",\"device\":\"";
  body += jsonEscape(selections.device().c_str());
  body += "\"},\"devices\":";
  body += registries.devicesSummaryJson();
  body += '}';
  sendJson(200, body);
}

void handleDebugRefresh() {
  if (!requirePin()) {
    return;
  }
  int added = 0;
  std::vector<String> unmapped;
  String status;
  bool ran = registries.refreshDevices(true, added, unmapped, status);
  String body = "{\"ok\":";
  body += boolJson(ran);
  body += ",\"status\":\"";
  body += jsonEscape(status.c_str());
  body += "\",\"added\":";
  body += added;
  body += ",\"unmapped\":[";
  for (size_t i = 0; i < unmapped.size(); ++i) {
    if (i != 0) {
      body += ',';
    }
    body += "\"";
    body += jsonEscape(unmapped[i].c_str());
    body += "\"";
  }
  body += "],\"devices\":";
  body += registries.devicesSummaryJson();
  body += '}';
  sendJson(200, body);
}

void handleDebugHeal() {
  if (!requirePin()) {
    return;
  }
  registries.healUserSelection("debug");
  String body = "{\"ok\":true,\"selection\":{\"user\":\"";
  body += jsonEscape(selections.user().c_str());
  body += "\",\"device\":\"";
  body += jsonEscape(selections.device().c_str());
  body += "\"}}";
  sendJson(200, body);
}

void handleDebugAppendUser() {
  if (!requirePin()) {
    return;
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }
  const JsonValue* account = doc.root()->get("account");
  const JsonValue* label = doc.root()->get("label");
  if (account == nullptr || !account->isString()) {
    sendError(400, "account is required");
    return;
  }
  String label_value;
  if (label != nullptr && label->isString()) {
    label_value = label->text;
  }
  int slot = 0;
  String message;
  bool ok = registries.appendUser(account->text, label_value, slot, message);
  String body = "{\"ok\":";
  body += boolJson(ok);
  body += ",\"slot\":";
  body += slot;
  body += ",\"message\":\"";
  body += jsonEscape(message.c_str());
  body += "\",\"users\":";
  body += registries.usersSummaryJson();
  body += '}';
  sendJson(200, body);
}

void handleDebugRepack() {
  if (!requirePin()) {
    return;
  }
  slots.runRepack();
  String body = "{\"ok\":true,\"repacks\":";
  body += static_cast<unsigned long>(slots.repackCount());
  body += ",\"pending\":";
  body += boolJson(slots.repackPending());
  body += '}';
  sendJson(200, body);
}

void handleDebugSlotWrite() {
  if (!requirePin()) {
    return;
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }
  int slot = static_cast<int>(jsonLong(doc.root()->get("slot"), 0));
  const JsonValue* field_node = doc.root()->get("field");
  const JsonValue* value_node = doc.root()->get("value");
  if (field_node == nullptr || !field_node->isString() ||
      value_node == nullptr || !value_node->isString()) {
    sendError(400, "slot, field and value are required");
    return;
  }
  int field = -1;
  if (field_node->text == "rfid") {
    field = SlotStore::kRfid;
  } else if (field_node->text == "name") {
    field = SlotStore::kName;
  } else if (field_node->text == "playlist") {
    field = SlotStore::kPlaylist;
  } else {
    sendError(400, "field must be rfid, name or playlist");
    return;
  }
  String reason;
  bool ok = slots.simulateIncomingWrite(slot, field, value_node->text, reason);
  String body = "{\"ok\":";
  body += boolJson(ok);
  body += ",\"reason\":\"";
  body += jsonEscape(reason.c_str());
  body += "\",\"value\":\"";
  String readback;
  if (field == SlotStore::kRfid) {
    slots.readRfid(slot, readback);
  } else if (slot >= 1 && slot <= SlotStore::kCount) {
    readback = slots.at(slot - 1).name;
    if (field == SlotStore::kPlaylist) {
      readback = slots.at(slot - 1).playlist;
    }
  }
  body += jsonEscape(readback.c_str());
  body += "\"}";
  sendJson(200, body);
}

void handleDebugSlots() {
  if (!requirePin()) {
    return;
  }
  String body = "{\"repacks\":";
  body += static_cast<unsigned long>(slots.repackCount());
  body += ",\"pending_repack\":";
  body += boolJson(slots.repackPending());
  body += ",\"repack_due_ms\":";
  body += static_cast<unsigned long>(slots.repackDueMs());
  body += ",\"tag_read_hold_ms\":";
  body += static_cast<unsigned long>(slots.tagReadHoldMs());
  body += ",\"last_repack_delay_ms\":";
  body += static_cast<unsigned long>(slots.lastRepackDelayMs());
  body += ",\"boot_window_ms\":";
  body += slots.bootWindow() ? static_cast<unsigned long>(5000 - millis()) : 0UL;
  body += ",\"with_rfid\":";
  body += slots.usedRfidCount();
  body += ",\"free_rfid\":";
  body += (SlotStore::kCount - slots.usedRfidCount());
  body += ",\"counters\":";
  body += Counters.json();
  body += '}';
  sendJson(200, body);
}

void handleDebugRawSlot() {
  if (!requirePin()) {
    return;
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }
  int slot = static_cast<int>(jsonLong(doc.root()->get("slot"), 0));
  const JsonValue* field_node = doc.root()->get("field");
  const JsonValue* value_node = doc.root()->get("value");
  if (field_node == nullptr || !field_node->isString() ||
      value_node == nullptr || !value_node->isString()) {
    sendError(400, "slot, field and value are required");
    return;
  }
  int field = -1;
  if (field_node->text == "rfid") {
    field = SlotStore::kRfid;
  } else if (field_node->text == "name") {
    field = SlotStore::kName;
  } else if (field_node->text == "playlist") {
    field = SlotStore::kPlaylist;
  } else {
    sendError(400, "field must be rfid, name or playlist");
    return;
  }
  bool ok = slots.setRawField(slot, field, value_node->text);
  sendJson(ok ? 200 : 400,
           ok ? "{\"ok\":true,\"message\":\"raw value stored; reboot to test "
                "the boot canonicalisation\"}"
              : "{\"ok\":false,\"error\":\"invalid slot\"}");
}

void handleDebugDisplayGet() {
  if (!requirePin()) {
    return;
  }
  sendJson(200, display.mirrorJson(true));
}

bool jsonBoolMember(const JsonValue* root, const char* key, bool& out) {
  const JsonValue* node = root->get(key);
  if (node == nullptr || node->type != JsonValue::kBool) {
    return false;
  }
  out = node->boolean;
  return true;
}

void handleDebugDisplayPost() {
  if (!requirePin()) {
    return;
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }
  const JsonValue* root = doc.root();

  long ms = jsonLong(root->get("ms"), 4000);
  if (ms <= 0) {
    ms = 4000;
  }

  int activated = 0;
  const JsonValue* activate = root->get("activate");
  if (activate != nullptr) {
    if (activate->isString()) {
      DisplayService::State state;
      if (!DisplayService::stateFromName(activate->text, state)) {
        sendError(400, "unknown state name");
        return;
      }
      display.debugActivate(state, static_cast<uint32_t>(ms));
      ++activated;
    } else if (activate->isArray()) {
      for (const JsonValue* item : activate->items) {
        if (item == nullptr || !item->isString()) {
          sendError(400, "activate must be a state name or an array of them");
          return;
        }
        DisplayService::State state;
        if (!DisplayService::stateFromName(item->text, state)) {
          sendError(400, "unknown state name");
          return;
        }
        display.debugActivate(state, static_cast<uint32_t>(ms));
        ++activated;
      }
    } else {
      sendError(400, "activate must be a state name or an array of them");
      return;
    }
  }

  bool flag = false;
  if (jsonBoolMember(root, "clear_states", flag) && flag) {
    display.debugClearStates();
  }

  const JsonValue* warning = root->get("warning");
  if (warning != nullptr && warning->isNumber()) {
    bool force = false;
    jsonBoolMember(root, "force", force);
    display.showWarning(static_cast<int>(warning->number), force);
  }
  if (jsonBoolMember(root, "dismiss_warning", flag) && flag) {
    display.dismissWarning();
  }

  const JsonValue* reject = root->get("reject");
  if (reject != nullptr && reject->isString()) {
    long reject_ms = jsonLong(root->get("reject_ms"), 3000);
    display.debugSetRejection(reject->text,
                              static_cast<uint32_t>(reject_ms <= 0 ? 3000
                                                                   : reject_ms));
  }
  if (jsonBoolMember(root, "clear_reject", flag) && flag) {
    display.debugClearRejection();
  }

  const JsonValue* menu = root->get("menu");
  bool menu_opened = false;
  if (menu != nullptr && menu->isString()) {
    if (menu->text == "user") {
      menu_opened = display.openMenu(false);
    } else if (menu->text == "device") {
      menu_opened = display.openMenu(true);
    } else if (menu->text == "close") {
      display.closeMenu();
    } else {
      sendError(400, "menu must be user, device or close");
      return;
    }
  }
  long scroll = jsonLong(root->get("scroll"), 0);
  if (scroll != 0) {
    display.scrollMenu(scroll > 0 ? 1 : -1);
  }
  if (jsonBoolMember(root, "commit", flag) && flag) {
    display.commitMenu();
  }

  const JsonValue* brightness = root->get("brightness_ms");
  if (brightness != nullptr && brightness->isNumber()) {
    display.showBrightness(
        static_cast<uint32_t>(brightness->number > 0 ? brightness->number : 0));
  }
  const JsonValue* volume = root->get("volume_ms");
  if (volume != nullptr && volume->isNumber()) {
    display.showVolume(
        static_cast<uint32_t>(volume->number > 0 ? volume->number : 0));
  }
  if (jsonBoolMember(root, "volume_ramp", flag)) {
    display.setVolumeRampActive(flag);
  }
  const JsonValue* splash = root->get("splash_ms");
  if (splash != nullptr && splash->isNumber()) {
    display.showSplash(
        static_cast<uint32_t>(splash->number > 0 ? splash->number : 0));
  }

  if (jsonBoolMember(root, "link_down", flag)) {
    display.setDebugLinkDown(flag);
  }
  const JsonValue* spotify = root->get("spotify_unreachable");
  const JsonValue* token = root->get("spotify_token");
  if ((spotify != nullptr && spotify->type == JsonValue::kBool) ||
      (token != nullptr && token->type == JsonValue::kBool)) {
    bool unreachable = spotify != nullptr &&
                       spotify->type == JsonValue::kBool && spotify->boolean;
    bool token_present = false;
    jsonBoolMember(root, "spotify_token", token_present);
    display.setSpotifyUnreachable(unreachable, token_present);
  }
  long backdate = jsonLong(root->get("backdate_s"), -1);
  if (backdate > 0) {
    display.backdateSpotifyUnreachable(static_cast<uint32_t>(backdate));
  }

  const JsonValue* now_playing = root->get("now_playing");
  if (now_playing != nullptr && now_playing->isString()) {
    display.setNowPlaying(now_playing->text);
  }
  const JsonValue* random_pick = root->get("random_pick");
  if (random_pick != nullptr && random_pick->isString()) {
    display.setRandomPick(random_pick->text);
  }
  const JsonValue* resume = root->get("resume_context");
  if (resume != nullptr && resume->isString()) {
    display.setResumeContext(resume->text);
  }
  const JsonValue* playback = root->get("playback_state");
  if (playback != nullptr && playback->isString()) {
    display.setPlaybackState(playback->text);
  }

  const JsonValue* tag_mode = root->get("tag_mode");
  const JsonValue* tag = root->get("tag");
  if (tag_mode != nullptr && tag_mode->isString()) {
    display.debugSetTagMode(tag_mode->text,
                            tag != nullptr && tag->isString() ? tag->text
                                                              : String(""));
  } else if (tag != nullptr && tag->isString()) {
    display.debugSetTagMode("uid", tag->text);
  }
  const JsonValue* playlist_override = root->get("playlist_override");
  if (playlist_override != nullptr && playlist_override->isString()) {
    display.debugSetPlaylistOverride(playlist_override->text);
  }
  const JsonValue* cart_presence = root->get("cart_presence");
  if (cart_presence != nullptr && cart_presence->isString()) {
    display.debugSetCartridgePresence(cart_presence->text);
  }
  const JsonValue* cart_slide = root->get("cart_slide");
  if (cart_slide != nullptr && cart_slide->isNumber()) {
    display.debugSetCartridgeSlide(static_cast<int>(cart_slide->number));
  }
  const JsonValue* cart_kind = root->get("cart_kind");
  if (cart_kind != nullptr && cart_kind->isNumber()) {
    display.debugSetCartridgeKind(static_cast<int>(cart_kind->number));
  }
  if (jsonBoolMember(root, "tray", flag)) {
    display.debugSetTrayVisible(flag);
  }

  String body = "{\"ok\":true,\"activated\":";
  body += activated;
  body += ",\"menu_opened\":";
  body += boolJson(menu_opened);
  body += ",\"display\":";
  body += display.mirrorJson(false);
  body += '}';
  sendJson(200, body);
}

// ---------------------------------------------------------------------------
// Phase 5: button debug hooks. The injection merges a synthetic level into the
// raw input, so the normal 30 ms debounce and the hold/tap state machines run
// exactly as they do for a physical press.
// ---------------------------------------------------------------------------

void handleDebugButtonsGet() {
  if (!requirePin()) {
    return;
  }
  sendJson(200, buttons.debugJson());
}

void handleDebugButtonsPost() {
  if (!requirePin()) {
    return;
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }
  const JsonValue* root = doc.root();
  const String name = jsonString(root->get("button"));
  const String event = jsonString(root->get("event"));
  if (name.length() == 0 || event.length() == 0) {
    sendError(400, "button and event are required");
    return;
  }
  const JsonValue* press_node = root->get("press_ms");
  const bool has_press = press_node != nullptr && press_node->isNumber();
  const long press_ms = jsonLong(press_node, 0);
  const int repeat = static_cast<int>(jsonLong(root->get("repeat"), 1));
  const long gap_ms = jsonLong(root->get("gap_ms"), 0);
  String message;
  if (!buttons.inject(name, event, press_ms, has_press, repeat, gap_ms,
                      message)) {
    sendError(400, message.c_str());
    return;
  }
  String body = "{\"ok\":true,\"message\":\"";
  body += jsonEscape(message.c_str());
  body += "\",\"injected\":{\"button\":\"";
  body += jsonEscape(name.c_str());
  body += "\",\"event\":\"";
  body += jsonEscape(event.c_str());
  body += "\"},\"now_ms\":";
  body += static_cast<unsigned long>(millis());
  body += ",\"buttons\":";
  body += buttons.statusJson();
  body += '}';
  sendJson(200, body);
}

// ---------------------------------------------------------------------------
// Phase 6: LED debug hooks. The GET mirror reports the derived and effective
// family, the animation inputs, the per-pixel tables, the acknowledgement /
// rejection transition timestamps and the last written 15-pixel RGB buffer.
// POST drives acknowledgement, rejection, optimistic play, brightness and a
// debug real-playback state. There is no visual readback of WS2812 data, so
// these values are the test evidence.
// ---------------------------------------------------------------------------

void handleDebugLedGet() {
  if (!requirePin()) {
    return;
  }
  sendJson(200, led.debugJson());
}

void handleDebugLedPost() {
  if (!requirePin()) {
    return;
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }
  const JsonValue* root = doc.root();
  bool acted = false;

  bool flag = false;
  if (jsonBoolMember(root, "ack", flag) && flag) {
    led.acknowledge();
    acted = true;
  }
  if (jsonBoolMember(root, "reject", flag) && flag) {
    led.reject();
    acted = true;
  }
  if (jsonBoolMember(root, "clear", flag) && flag) {
    led.clearTagFeedback();
    acted = true;
  }
  if (jsonBoolMember(root, "clear_optimistic", flag) && flag) {
    led.clearOptimistic();
    acted = true;
  }

  const JsonValue* optimistic = root->get("optimistic");
  if (optimistic != nullptr) {
    if (optimistic->type == JsonValue::kBool) {
      if (optimistic->boolean) {
        const JsonValue* family_node = root->get("family");
        bool family_ok = false;
        const long family = jsonLong(family_node, 0, &family_ok);
        if (family_node != nullptr) {
          if (!family_ok || family < 1 || family > 4) {
            sendError(400, "family must be 1-4");
            return;
          }
          led.setOptimisticFamily(static_cast<uint8_t>(family));
        } else {
          led.onOptimisticPlay(true, config.config().play_mode);
        }
      } else {
        led.clearOptimistic();
      }
      acted = true;
    } else {
      sendError(400, "optimistic must be true or false");
      return;
    }
  }

  const JsonValue* playing_node = root->get("playing");
  if (playing_node != nullptr) {
    if (playing_node->type != JsonValue::kBool) {
      sendError(400, "playing must be true or false");
      return;
    }
    led.setPlaybackPlaying(playing_node->boolean);
    acted = true;
  }

  const JsonValue* brightness_node = root->get("brightness");
  if (brightness_node != nullptr) {
    bool brightness_ok = false;
    const long brightness =
        jsonLong(brightness_node, 0, &brightness_ok);
    if (!brightness_ok || brightness < 0 || brightness > 100) {
      sendError(400, "brightness must be an integer 0-100");
      return;
    }
    config.setLedBrightness(static_cast<uint8_t>(brightness));
    acted = true;
  }

  const JsonValue* mode_node = root->get("play_mode");
  if (mode_node != nullptr) {
    bool mode_ok = false;
    const long mode = jsonLong(mode_node, 0, &mode_ok);
    if (!mode_ok || mode < 0 || mode > 2) {
      sendError(400, "play_mode must be 0, 1 or 2");
      return;
    }
    config.setPlayMode(static_cast<uint8_t>(mode));
    acted = true;
  }

  if (!acted) {
    sendError(400, "no LED action supplied");
    return;
  }

  String body = "{\"ok\":true,\"now_ms\":";
  body += static_cast<unsigned long>(millis());
  body += ",\"led\":";
  body += led.statusJson();
  body += '}';
  sendJson(200, body);
}

void handleNotFound() {
  sendError(404, "not found");
}

const char kNetworkPage[] =
    "<!doctype html><html><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>Vulpdex network</title><style>"
    ":root{color-scheme:light dark}"
    "body{font-family:system-ui,sans-serif;max-width:660px;margin:24px auto;"
    "padding:0 16px;line-height:1.4}"
    "h1{font-size:1.3rem}table{border-collapse:collapse;width:100%}"
    "td{padding:2px 8px;border-bottom:1px solid #8884}"
    "td:first-child{color:#888;white-space:nowrap}"
    "form{display:grid;grid-template-columns:1fr 1fr;gap:8px;margin-top:16px}"
    "label{display:flex;flex-direction:column;font-size:.85rem;gap:2px}"
    "label.span2{grid-column:1/3}"
    "input[type=text],input[type=password]{padding:6px;font:inherit}"
    "button{padding:8px 12px;font:inherit;margin-top:12px;margin-right:8px}"
    "#msg{white-space:pre-wrap;background:#8881;padding:8px;min-height:1.4em}"
    "</style></head><body><h1>Vulpdex network</h1>"
    "<div id=\"state\">loading...</div>"
    "<form id=\"f\">"
    "<label class=\"span2\">SSID<input id=\"ssid\" type=\"text\" maxlength=\"32\"></label>"
    "<label class=\"span2\">Password (blank keeps the stored one)"
    "<input id=\"password\" type=\"password\" maxlength=\"63\" "
    "autocomplete=\"new-password\"></label>"
    "<label>IP<input id=\"ip\" type=\"text\" placeholder=\"10.55.41.199\"></label>"
    "<label>Mask<input id=\"mask\" type=\"text\" placeholder=\"255.255.255.0\"></label>"
    "<label>Gateway<input id=\"gw\" type=\"text\" placeholder=\"10.55.41.1\"></label>"
    "<label>DNS<input id=\"dns\" type=\"text\" placeholder=\"10.55.41.1\"></label>"
    "<label class=\"span2\" style=\"flex-direction:row;align-items:center;gap:8px\">"
    "<input id=\"static\" type=\"checkbox\">Use static addressing</label>"
    "<button type=\"submit\">Save and reconnect</button></form>"
    "<div><button type=\"button\" id=\"portal\">Open provisioning portal</button>"
    "<button type=\"button\" id=\"reset\">Clear network settings only</button>"
    "<button type=\"button\" id=\"fullreset\" style=\"background:#b00020;color:#fff\">"
    "FULL factory reset (everything)</button></div>"
    "<p class=\"span2\" style=\"font-size:.8rem;color:#888\">"
    "<b>Clear network settings only</b> forgets the Wi-Fi credentials and "
    "reconnects with the compiled ones. Cartridges, users, devices, Spotify, "
    "MQTT and the PIN are kept.<br>"
    "<b>FULL factory reset</b> erases every table and setting, including "
    "Spotify and MQTT credentials, and resets the PIN to 000000; the web PIN "
    "gate stays off unless it is enabled. It asks for the current web PIN only "
    "when the gate is on. Holding Random for 10 s at boot does the same.</p>"
    "<pre id=\"msg\"></pre><script>"
    "const $=id=>document.getElementById(id);let filled=false;"
    "function esc(v){return String(v==null?'':v).replace(/[&<>\\\"]/g,"
    "c=>({'&':'&amp;','<':'&lt;','>':'&gt;','\\\"':'&quot;'}[c]));}"
    "function row(k,v){return '<tr><td>'+esc(k)+'</td><td>'+esc(v)+'</td></tr>';}"
    "function show(j){$('msg').textContent=JSON.stringify(j,null,2);}"
    "async function refresh(){try{"
    "const r=await fetch('/api/network',{cache:'no-store'});const j=await r.json();"
    "const s=j.state,n=j.network;"
    "$('state').innerHTML='<table>'+row('connected',s.connected)+"
    "row('SSID',s.ssid)+row('IP',s.ip)+row('RSSI',s.rssi+' dBm')+"
    "row('credentials',s.credential_source)+"
    "row('portal',s.portal_open?('open at '+s.ap_ip):'closed')+"
    "row('NTP',s.ntp_synced?('synced '+new Date(s.time*1000).toISOString())"
    ":'not synced')+row('uptime',s.uptime_ms+' ms')+'</table>';"
    "if(!filled){filled=true;$('ssid').value=n.ssid||'';$('ip').value=n.ip||'';"
    "$('mask').value=n.mask||'';$('gw').value=n.gw||'';$('dns').value=n.dns||'';"
    "$('static').checked=!!n.static;}"
    "}catch(e){$('state').textContent='offline: '+e;}}"
    "$('f').addEventListener('submit',async e=>{e.preventDefault();"
    "const body={ssid:$('ssid').value.trim(),password:$('password').value,"
    "static:$('static').checked,ip:$('ip').value.trim(),"
    "mask:$('mask').value.trim(),gw:$('gw').value.trim(),"
    "dns:$('dns').value.trim()};"
    "try{const r=await fetch('/api/network',{method:'PUT',"
    "headers:{'Content-Type':'application/json'},body:JSON.stringify(body)});"
    "show(await r.json());}catch(err){$('msg').textContent='request failed: '+err;}"
    "setTimeout(refresh,1000);});"
    "$('portal').addEventListener('click',async()=>{try{"
    "const r=await fetch('/api/network/portal',{method:'POST'});"
    "show(await r.json());}catch(e){$('msg').textContent='request failed: '+e;}"
    "setTimeout(refresh,1000);});"
    "$('reset').addEventListener('click',async()=>{if(!confirm("
    "'Clear ONLY the stored network settings? Cartridges, users, devices, "
    "Spotify, MQTT and the PIN are kept. The device reconnects with the "
    "compiled credentials.'))return;try{const r=await fetch("
    "'/api/network/factory-reset',{method:'POST'});show(await r.json());}"
    "catch(e){$('msg').textContent='request failed: '+e;}"
    "setTimeout(refresh,1500);});"
    "$('fullreset').addEventListener('click',async()=>{"
    "if(!confirm('FULL FACTORY RESET: erase EVERYTHING?\\n\\nCartridges, users, "
    "devices, selections, counters, Spotify and MQTT credentials, all settings "
    "and the PIN are cleared. The device reboots and uses the compiled Wi-Fi "
    "credentials. This cannot be undone.'))return;"
    "if(!confirm('Last chance. Really erase all configuration and restart?'))return;"
    "let headers={};try{const s=await (await fetch('/api/pin/status',"
    "{cache:'no-store'})).json();if(s.web_pin_enabled){const pin=prompt("
    "'Enter the current six-digit web PIN to confirm the full factory reset:');"
    "if(!pin)return;headers={'X-Vulpdex-Pin':pin};}}catch(e){}"
    "try{const r=await fetch('/api/factory-reset',{method:'POST',headers});"
    "show(await r.json());}catch(e){$('msg').textContent="
    "'reset requested; the device is rebooting ('+e+')';}});"
    "refresh();setInterval(refresh,3000);"
    "</script></body></html>";

void handleNetworkScan() {
  // No PIN gate: the setup AP must be usable before any station link exists.
  std::vector<NetworkService::ScanEntry> entries;
  String error;
  if (!network.scanNetworks(entries, error)) {
    sendError(503, error.c_str());
    return;
  }
  String body;
  body.reserve(64 + entries.size() * 96);
  body += "{\"ok\":true,\"networks\":[";
  for (size_t i = 0; i < entries.size(); ++i) {
    if (i != 0) {
      body += ',';
    }
    body += "{\"ssid\":\"";
    body += jsonEscape(entries[i].ssid.c_str());
    body += "\",\"rssi\":";
    body += static_cast<long>(entries[i].rssi);
    body += ",\"channel\":";
    body += static_cast<long>(entries[i].channel);
    body += ",\"security\":\"";
    body += jsonEscape(entries[i].security.c_str());
    body += "\",\"secure\":";
    body += boolJson(entries[i].secure);
    body += '}';
  }
  body += "]}";
  sendJson(200, body);
}

void handleNetworkPage() {
  server.send(200, "text/html", kNetworkPage);
}

void checkFactoryResetHold() {
  pinMode(kRandomPin, INPUT_PULLUP);
  delay(20);
  int level = digitalRead(kRandomPin);
  Log.info("BTN", "Random GPIO3 level at boot %d (idle high; nothing holding it)",
           level);
  if (level != LOW) {
    return;
  }

  Log.warn("BTN",
           "Random held at boot; keep it for 10 s for a FULL factory reset "
           "(all settings, tables and the PIN)");
  uint32_t start = millis();
  while (millis() - start < kFactoryResetHoldMs) {
    delay(20);
    if (digitalRead(kRandomPin) != LOW) {
      Log.info("BTN", "Random released after %lu ms, no reset",
               static_cast<unsigned long>(millis() - start));
      return;
    }
  }

  Log.warn("BTN",
           "Random held 10 s during boot: FULL factory reset, clearing every "
           "namespace");
  bool ok = config.factoryResetAll();
  if (!ok) {
    Log.error("BTN", "factory reset reported errors; rebooting anyway");
  }
  Log.warn("BTN",
           "all namespaces cleared, rebooting into compiled defaults with PIN "
           "000000");
  delay(50);
  ESP.restart();
}

// Phase 10: close a client that holds the single WebServer slot without
// sending data. A streaming OTA body is exempt. Called once per loop pass.
void httpWatchdog() {
  WiFiClient client = server.client();
  const uint32_t now = millis();
  if (!client.connected()) {
    http_client_tracked = false;
    return;
  }
  if (!http_client_tracked) {
    http_client_tracked = true;
    http_client_last_data_ms = now;
  }
  if (client.available() > 0) {
    http_client_last_data_ms = now;
    return;
  }
  if (ota_state == OtaState::Active) {
    // A slow but legitimate upload can pause between TCP chunks.
    http_client_last_data_ms = now;
    return;
  }
  if (now - http_client_last_data_ms >= kHttpIdleClientMs) {
    Log.warn("HTTP", "closing idle/half-open client after %lu ms",
             static_cast<unsigned long>(now - http_client_last_data_ms));
    client.stop();
    ++http_idle_kills;
    http_client_tracked = false;
  }
}

void startNetworkServicesOnce() {
  if (MDNS.begin(identity.hostname())) {
    MDNS.addService("http", "tcp", 80);
    Log.info("MDNS", "http://%s.local/", identity.hostname());
  } else {
    Log.warn("MDNS", "mDNS start failed for %s.local", identity.hostname());
  }

  ArduinoOTA.setHostname(identity.hostname());
  ArduinoOTA.setPassword(OTA_PASSWORD);
  ArduinoOTA.setPort(3232);
  // The LAN link can stall for more than the 1 s default between packets.
  ArduinoOTA.setTimeout(10000);
  ArduinoOTA.onStart([]() { Log.warn("OTA", "update started"); });
  ArduinoOTA.onEnd([]() { Log.warn("OTA", "update finished, rebooting"); });
  ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
    if (total == 0) {
      return;
    }
    static unsigned int last_bucket = 999;
    unsigned int bucket = (progress * 10U) / total;
    if (bucket != last_bucket) {
      last_bucket = bucket;
      Log.info("OTA", "progress %u%%", bucket * 10U);
    }
  });
  ArduinoOTA.onError([](ota_error_t error) {
    Log.error("OTA", "error %u", static_cast<unsigned>(error));
  });
  ArduinoOTA.begin();

  Log.info("OTA", "ArduinoOTA ready on port 3232, hostname %s",
           identity.hostname());
  services_started = true;
}

}  // namespace

void setup() {
  stateLockBegin();
  // Arduino creates loopTask at priority 1. Raise it so HTTP/display/buttons/OTA
  // sit at 2, below the reader/tag task and above the Spotify/LED workers.
  vTaskPrioritySet(nullptr, kMainTaskPriority);
  Log.begin(115200);
  delay(10);
  if (!stateLockReady()) {
    Log.error("SYS", "shared-state mutex unavailable; cross-task state is unsafe");
  }

  Log.info("BOOT", "Vulpdex firmware %s", VULPDEX_VERSION);
  Log.info("BOOT", "reset reason %d", static_cast<int>(esp_reset_reason()));

  identity.begin(Log);

  if (!config.begin()) {
    Log.error("NVS", "ConfigStore failed to initialise");
  }

  Counters.begin(Log);

  checkFactoryResetHold();

  // Our data partition is labelled "littlefs", not Arduino's default "spiffs".
  // Mount without format-on-fail first, then format explicitly if needed.
  littlefs_mounted = LittleFS.begin(false, "/littlefs", 10, "littlefs");
  if (!littlefs_mounted) {
    Log.warn("FS", "LittleFS mount failed, formatting partition 'littlefs'");
    if (LittleFS.format()) {
      littlefs_mounted = LittleFS.begin(false, "/littlefs", 10, "littlefs");
    }
  }
  if (littlefs_mounted) {
    Log.info("FS", "LittleFS mounted total=%lu used=%lu",
             static_cast<unsigned long>(LittleFS.totalBytes()),
             static_cast<unsigned long>(LittleFS.usedBytes()));
  } else {
    Log.error("FS", "LittleFS unavailable");
  }

  // Phase 2 services. The tables live in their own NVS namespaces, so the
  // network factory reset never touches them.
  slots.begin(Log, notifications);
  selections.begin(Log);
  registries.begin(Log, notifications, selections);
  reader.begin(&slots);
  reader.setSightingCallback(tagSightedThunk, &tag_service);
  tag_service.begin(Log, reader, slots, notifications);

  // Phase 4 display. The service scans I2C before it initialises U8g2 and
  // logs whether the SSD1306 answered at 0x3C.
  display.begin(Log, identity, config, network, slots, registries, selections,
                reader, tag_service, AP_PASSWORD);

  // Phase 6 LED. GPIO21 only: GPIO8 belongs to Repeat and may drive the
  // SuperMini's onboard RGB LED, so it must not be reconfigured here.
  led.begin(Log, config);

  // Phase 7 Spotify and playback. The controller is both the registry source
  // provider and the button playback sink. Credentials come from NVS and are
  // configured through PUT /api/spotify.
  spotify.begin(Log);
  playback.begin(Log, notifications, config, registries, selections, display,
                 led, spotify);
  registries.setProvider(&playback);

  // Phase 5 buttons. checkFactoryResetHold() already ran above, so the Random
  // GPIO3 boot probe never races the button service's pull-up setup.
  buttons.begin(Log, config, display, registries, notifications, playback);
  buttons.setLedService(&led);
  playback.setButtonService(&buttons);
  tag_service.setLedService(&led);

  // Phase 8: tag rules, commands, pair rule, auto-pause, follow rules and
  // registration. Begun after playback so the handler can queue actions and
  // after the registries so the selection baseline is the restored value.
  tag_handler.begin(Log, reader, slots, registries, selections, playback, config,
                    notifications, display, led);
  buttons.setPlayStopHandler(&tag_handler);

  // Dedicated workers start only after every service has its final pointers.
  // Reader first: it is the highest priority and owns the physical poll.
  if (xTaskCreate(readerTaskThunk, "reader", kReaderTaskStack, nullptr,
                  kReaderTaskPriority, &reader_task) != pdPASS) {
    reader_task = nullptr;
    Log.error("SYS", "cannot start the reader/tag task");
  }
  if (xTaskCreate(ledTaskThunk, "led", kLedTaskStack, nullptr, kLedTaskPriority,
                  &led_task) != pdPASS) {
    led_task = nullptr;
    Log.error("SYS", "cannot start the LED task");
  }

  // Phase 9: optional MQTT bridge. Off by default; it is begun after every
  // service it observes so the change hooks have their final pointers.
  mqtt.begin(Log, config, network, identity, notifications, reader, slots,
             registries, selections, playback, tag_handler, led);

  network.begin(WIFI_SSID, WIFI_PASSWORD, AP_PASSWORD);

  server.on("/", HTTP_GET, handleSpa);
  server.on("/index.html", HTTP_GET, handleSpa);
  server.on("/network", HTTP_GET, handleNetworkPage);
  server.on("/api/version", HTTP_GET, handleVersion);
  // PIN login endpoints: status and verify are reachable before a PIN is
  // stored. PUT /api/pin is gated but accepts the factory default once.
  server.on("/api/pin/status", HTTP_GET, handlePinStatus);
  server.on("/api/pin/verify", HTTP_POST, handlePinVerify);
  server.on("/api/pin", HTTP_PUT, handlePinPut);
  server.on("/api/status", HTTP_GET, handleStatus);
  server.on("/api/like/toggle", HTTP_POST, handleLikeToggle);
  server.on("/api/notifications", HTTP_GET, handleNotifications);
  server.on("/api/notifications/catalogue", HTTP_GET,
            handleNotificationsCatalogue);
  server.on("/api/config/export", HTTP_GET, handleConfigExport);
  server.on("/api/config/import", HTTP_POST, handleConfigImport);
  // The upload handler is the raw-body callback; WebServer streams the body
  // into it instead of allocating the firmware in RAM.
  server.on("/api/ota", HTTP_POST, handleOta, handleOtaRaw);
  server.on("/api/network", HTTP_GET, handleNetworkGet);
  server.on("/api/network", HTTP_PUT, handleNetworkPut);
  server.on("/api/network/scan", HTTP_GET, handleNetworkScan);
  server.on("/api/network/portal", HTTP_POST, handleNetworkPortal);
  server.on("/api/network/portal/close", HTTP_POST, handleNetworkPortalClose);
  server.on("/api/network/factory-reset", HTTP_POST,
            handleNetworkFactoryReset);
  // Phase 10 feature 93: full factory reset (all namespaces, PIN recovery).
  server.on("/api/factory-reset", HTTP_POST, handleFactoryReset);
  server.on("/api/mqtt", HTTP_GET, handleMqttGet);
  server.on("/api/mqtt", HTTP_PUT, handleMqttPut);
  server.on("/api/log", HTTP_GET, handleLog);
  server.on("/api/slots", HTTP_GET, handleSlotsGet);
  server.on("/api/slots", HTTP_PUT, handleSlotsPut);
  server.on("/api/slots/remove", HTTP_POST, handleSlotRemove);
  server.on("/api/slots/move", HTTP_POST, handleSlotMove);
  server.on("/api/users", HTTP_GET, handleUsersGet);
  server.on("/api/users", HTTP_PUT, handleUsersPut);
  server.on("/api/users/remove", HTTP_POST, handleUserRemove);
  server.on("/api/devices", HTTP_GET, handleDevicesGet);
  server.on("/api/devices", HTTP_PUT, handleDevicesPut);
  server.on("/api/devices/remove", HTTP_POST, handleDeviceRemove);
  server.on("/api/devices/refresh", HTTP_POST, handleDevicesRefresh);
  server.on("/api/spotify", HTTP_GET, handleSpotifyGet);
  server.on("/api/spotify", HTTP_PUT, handleSpotifyPut);
  server.on("/api/spotify/test", HTTP_POST, handleSpotifyTest);
  server.on("/api/spotify/login", HTTP_GET, handleSpotifyLogin);
  server.on("/api/spotify/callback", HTTP_GET, handleSpotifyCallback);
  server.on("/api/debug/playback", HTTP_GET, handleDebugPlaybackGet);
  server.on("/api/debug/playback", HTTP_POST, handleDebugPlaybackPost);
  server.on("/api/settings", HTTP_GET, handleSettingsGet);
  server.on("/api/settings", HTTP_PUT, handleSettingsPut);
  // Marked test hooks for Phase 2. The reader stop/start and tag injection
  // exercise removal, add and duplicate suppression without moving hardware.
  server.on("/api/debug/reader", HTTP_GET, handleDebugReader);
  server.on("/api/debug/reader/stop", HTTP_POST, handleDebugReaderStop);
  server.on("/api/debug/reader/start", HTTP_POST, handleDebugReaderStart);
  server.on("/api/debug/reader/inject", HTTP_POST, handleDebugReaderInject);
  server.on("/api/debug/reader/fail", HTTP_POST, handleDebugReaderFail);
  server.on("/api/debug/notifications", HTTP_GET, handleDebugNotifications);
  server.on("/api/debug/notification", HTTP_POST, handleDebugNotification);
  server.on("/api/debug/tags", HTTP_GET, handleDebugTagsGet);
  server.on("/api/debug/tags", HTTP_POST, handleDebugTagsPost);
  server.on("/api/debug/devices/provider", HTTP_POST, handleDebugProvider);
  server.on("/api/debug/devices/age", HTTP_POST, handleDebugAgeDevice);
  server.on("/api/debug/registry/prune", HTTP_POST, handleDebugPrune);
  server.on("/api/debug/registry/prune-hour", HTTP_POST, handleDebugPruneHour);
  server.on("/api/debug/registry/refresh", HTTP_POST, handleDebugRefresh);
  server.on("/api/debug/registry/heal", HTTP_POST, handleDebugHeal);
  server.on("/api/debug/users/append", HTTP_POST, handleDebugAppendUser);
  server.on("/api/debug/slots", HTTP_GET, handleDebugSlots);
  server.on("/api/debug/slots/repack", HTTP_POST, handleDebugRepack);
  server.on("/api/debug/slots/write", HTTP_POST, handleDebugSlotWrite);
  server.on("/api/debug/slots/raw", HTTP_POST, handleDebugRawSlot);
  server.on("/api/debug/nvs", HTTP_GET, handleNvsGet);
  server.on("/api/debug/nvs", HTTP_POST, handleNvsPost);
  // Phase 9 marked test hook: drop and hold the station link for the MQTT
  // last-will test, then restore it automatically.
  server.on("/api/debug/network/link", HTTP_POST, handleDebugNetworkLink);
  // Phase 4 marked test hooks: state pre-emption, line model, menu model,
  // icon slide and the raw 128x64 framebuffer.
  server.on("/api/debug/display", HTTP_GET, handleDebugDisplayGet);
  server.on("/api/debug/display", HTTP_POST, handleDebugDisplayPost);
  // Phase 5 marked button hooks. Injection passes through the debounce.
  server.on("/api/debug/buttons", HTTP_GET, handleDebugButtonsGet);
  server.on("/api/debug/buttons", HTTP_POST, handleDebugButtonsPost);
  // Phase 6 marked LED hooks: family/brightness inspection, optimistic play,
  // acknowledgement and rejection patterns.
  server.on("/api/debug/led", HTTP_GET, handleDebugLedGet);
  server.on("/api/debug/led", HTTP_POST, handleDebugLedPost);
  server.on("/api/restart", HTTP_POST, handleRestart);
  server.onNotFound(handleNotFound);
  // Required so header() can read the PIN and the OTA content type.
  const char* header_keys[] = {"X-Vulpdex-Pin", "X-Jukeslot-Pin",
                               "Content-Type", "Accept-Encoding"};
  server.collectHeaders(header_keys, 4);
  server.begin();

  // Web task: priority 2, same as the loop task, after the server and every
  // route exist. Its stack is measured at runtime via the health block.
  if (xTaskCreate(webTaskThunk, "web", kWebTaskStack, nullptr, kWebTaskPriority,
                  &web_task) != pdPASS) {
    web_task = nullptr;
    Log.error("SYS", "cannot start the web task");
  }

  Log.info("HTTP", "server listening on port 80");
  Log.info("SYS", "setup complete, free heap %lu",
           static_cast<unsigned long>(ESP.getFreeHeap()));
}

void loop() {
  network.loop();

  // The reader/tag path and the LED animation run in their own tasks. What is
  // left here is the loop task: HTTP, display, buttons, OTA, the slot re-pack
  // timer, Spotify state machines and MQTT (publish only from this task).
  slots.loop();
  // Spotify first so the registry refresh sees the current device union in
  // the same pass.
  playback.loop();
  registries.loop();
  buttons.loop();
  Counters.loop();
  display.loop();
  // MQTT runs after the services so the revision-counter change hooks see this
  // pass's reader, selection, settings, playback and table writes.
  mqtt.loop();

  if (!services_started && network.connected()) {
    startNetworkServicesOnce();
  }

  ArduinoOTA.handle();

  if (link_action_pending &&
      static_cast<int32_t>(millis() - link_action_at_ms) >= 0) {
    link_action_pending = false;
    if (link_action_down) {
      network.setForcedDownFor(link_hold_ms);
    } else {
      network.setForcedDown(false);
    }
  }

  if ((net_apply_pending || net_reset_pending) &&
      static_cast<int32_t>(millis() - net_action_at_ms) >= 0) {
    const bool reset = net_reset_pending;
    net_apply_pending = false;
    net_reset_pending = false;
    if (reset) {
      // ConfigStore::clearNetwork already ran in the request handler; this
      // reloads the (now empty) net namespace and rejoins with compiled
      // credentials. It is the same path the physical Random hold uses.
      network.factoryReset();
    } else {
      network.applyStoredConfig();
    }
  }

  if (restart_pending && static_cast<int32_t>(millis() - restart_at_ms) >= 0) {
    Log.warn("SYS", "restart requested, rebooting");
    delay(10);
    ESP.restart();
  }

  // Leave CPU for the priority-0 LED task. Display refresh is 50 ms, buttons
  // debounce in tens of ms; a 2 ms loop period changes neither.
  delay(2);
}

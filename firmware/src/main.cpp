#include <Arduino.h>
#include <ArduinoOTA.h>
#include <ESPmDNS.h>
#include <LittleFS.h>
#include <Update.h>
#include <WebServer.h>
#include <WiFiClient.h>
#include <ctype.h>
#include <errno.h>
#include <esp_ota_ops.h>
#include <esp_heap_caps.h>
#include <esp_system.h>
#include <esp_task_wdt.h>
#include <sdkconfig.h>
#include <lwip/sockets.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <string.h>
#include <time.h>

#include "boot_guard.h"
#include "buttons.h"
#include "config_store.h"
#include "counter_store.h"
#include "crash_breadcrumb.h"
#include "display.h"
#include "identity.h"
#include "json_util.h"
#include "led.h"
#include "log.h"
#include "memory_guard.h"
#include "mqtt_bridge.h"
#include "nvs_guard.h"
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
#include "tls_arena.h"
#include "version.h"
#include "web_spa.h"

#if __has_include("../secrets.h")
#include "../secrets.h"
#else
#error "Missing device/secrets.h. Copy device/secrets.example.h to device/secrets.h and fill it in."
#endif

#ifndef CONFIG_ARDUINO_LOOP_STACK_SIZE
#define CONFIG_ARDUINO_LOOP_STACK_SIZE 8192
#endif

#ifdef CONFIG_APP_ROLLBACK_ENABLE
// Arduino's initArduino() marks a pending-verify image valid immediately
// unless this weak hook says otherwise. We verify Wi-Fi, NTP, the reader and
// the web first, so the bootloader can roll back an image that never becomes
// healthy.
extern "C" bool verifyRollbackLater() { return true; }
#endif

namespace {

// Bounded-send web server.
//
// The stock WebServer ignores short writes, so a slow client can block the
// web task for up to ten seconds and a truncated body is silently accepted.
// This subclass checks every write, aborts the real member socket on a short
// write or deadline, and exposes the live client for the idle reaper.
class HardenedWebServer : public WebServer {
 public:
  explicit HardenedWebServer(uint16_t port = 80) : WebServer(port) {}

  bool activeClientConnected() { return _currentClient.connected(); }
  int activeClientAvailable() { return _currentClient.available(); }

  void closeActiveClient() {
    _currentClient.stop();
    _currentClient = WiFiClient();
    _currentStatus = HC_NONE;
  }

  bool clientAborted() const { return aborted_; }

  void handleClient() override {
    // a fresh connection starts with the abort flag cleared
    if (_currentStatus == HC_NONE) {
      aborted_ = false;
    }
    WebServer::handleClient();
  }

 protected:
  size_t _currentClientWrite(const char* data, size_t length) override {
    if (length == 0) {
      return 0;
    }
    const size_t sent = writeBounded(data, length);
    if (sent != length) {
      aborted_ = true;
      closeActiveClient();
    }
    return sent;
  }

  size_t _currentClientWrite_P(PGM_P data, size_t length) override {
    if (length == 0) {
      return 0;
    }
    const size_t sent =
        writeBounded(reinterpret_cast<const char*>(data), length);
    if (sent != length) {
      aborted_ = true;
      closeActiveClient();
    }
    return sent;
  }

 private:
  static constexpr uint32_t kWriteDeadlineMs = 2000;

  // write with a hard per-call deadline instead of the driver's 10 s retry
  size_t writeBounded(const char* data, size_t length) {
    const int fd = _currentClient.fd();
    if (fd < 0 || !_currentClient.connected()) {
      return 0;
    }
    size_t sent = 0;
    const uint32_t started = millis();
    while (sent < length) {
      const uint32_t elapsed = millis() - started;
      if (elapsed >= kWriteDeadlineMs) {
        break;
      }
      uint32_t slice_ms = kWriteDeadlineMs - elapsed;
      if (slice_ms > 50) {
        slice_ms = 50;
      }
      fd_set set;
      FD_ZERO(&set);
      FD_SET(fd, &set);
      timeval timeout;
      timeout.tv_sec = 0;
      timeout.tv_usec = static_cast<long>(slice_ms) * 1000;
      const int ready = select(fd + 1, nullptr, &set, nullptr, &timeout);
      if (ready < 0) {
        break;
      }
      if (ready == 0) {
        continue;
      }
      const int result =
          static_cast<int>(::send(fd, data + sent, length - sent,
                                  MSG_DONTWAIT));
      if (result > 0) {
        sent += static_cast<size_t>(result);
        continue;
      }
      if (result < 0 && errno == EAGAIN) {
        continue;
      }
      break;
    }
    return sent;
  }

  bool aborted_ = false;
};

// shared service instances
Identity identity;
ConfigStore config(Log);
NetworkService network(Log, identity, config);
HardenedWebServer server(80);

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

// hand the MQTT publish buffer back while a Spotify TLS handshake is tight
bool mqttMemoryReleaseThunk(uint32_t wait_ms, void* ctx) {
  return static_cast<MqttBridge*>(ctx)->releaseForMemory(wait_ms);
}









// task priorities and stack sizes
constexpr UBaseType_t kReaderTaskPriority = 3;
constexpr UBaseType_t kWebTaskPriority = 2;
constexpr UBaseType_t kMainTaskPriority = 2;
constexpr UBaseType_t kLedTaskPriority = 1;

constexpr UBaseType_t kSpotifyTaskPriority = 1;
// stack sizing rule: measured worst-case high-water plus at least
// max(2 KB, 25 percent of that high-water). Measured use:
// reader ~3.3 KB, web ~6.3 KB, spotify ~5.5 KB, led ~2.1 KB.
// reader 6144 -> ~2.8 KB headroom; web 9216 -> ~2.9 KB; spotify 8192 -> ~2.6 KB;
// led 4608 -> ~2.5 KB. These keep a real reserve instead of trimming to the
// measured high-water.
// sized to the estimated worst case plus 3%: reader 4 KB, web 10 KB, LED 3 KB
constexpr uint32_t kReaderTaskStack = 4224;
constexpr uint32_t kWebTaskStack = 10560;
constexpr uint32_t kLedTaskStack = 3168;

// task handles and loop counters
TaskHandle_t reader_task = nullptr;
TaskHandle_t web_task = nullptr;
TaskHandle_t led_task = nullptr;
volatile uint32_t reader_task_loops = 0;
volatile uint32_t web_task_loops = 0;

// measured loop and poll bounds. The watchdog timeout is set from the
// observed worst case, not from a guess. These are updated in place and
// exposed on /api/version so the final constants stay justifiable.
volatile uint32_t reader_loop_max_ms = 0;
uint32_t main_loop_last_ms = 0;
uint32_t main_loop_max_ms = 0;

// Watchdog budget from the on-device measurement: the worst main-loop
// iteration was 8.59 s (blocking WiFi scan), the worst reader iteration was
// 93 ms. 20 s leaves 2.3x headroom over the measured worst case while still
// catching a genuine stall promptly. The panic handler prints the offending
// task and backtrace before the reset.
constexpr uint32_t kTaskWatchdogSeconds = 20;

void httpWatchdog();
void supervisorLoop();
void maybeMarkImageValid();
void memoryEvictionThunk();

void readerTaskThunk(void*) {
  // subscribe the reader task to the ESP task watchdog and reset it every
  // iteration; a real poll transaction is bounded by the 600 ms window
  esp_task_wdt_add(nullptr);
  uint32_t last_tag_ms = 0;
  for (;;) {
    const uint32_t loop_started = millis();
    // poll the reader
    reader.loop();
    // drive the tag timers on a free-running cadence, independent of the
    // SPI transaction so the documented settles actually hold
    const uint32_t now = millis();
    if (static_cast<int32_t>(now - last_tag_ms) >= 10) {
      last_tag_ms = now;
      tag_service.loop();
      tag_handler.loop();
    }
    const uint32_t elapsed = millis() - loop_started;
    if (elapsed > reader_loop_max_ms) {
      reader_loop_max_ms = elapsed;
    }
    // step aside so other tasks get time
    ++reader_task_loops;
    esp_task_wdt_reset();
    vTaskDelay(1);
  }
}

void webTaskThunk(void*) {
  for (;;) {
    // never let an HTTP handler allocate while the heap is critical; requests
    // wait in lwIP and either time out or are served once memory recovers
    if (ESP.getFreeHeap() >= 6144 && ESP.getMaxAllocHeap() >= 4096) {
      // serve http requests and police idle clients
      server.handleClient();
    }
    httpWatchdog();
    ++web_task_loops;
    // yield to the rest of the system
    vTaskDelay(2);
  }
}

void ledTaskThunk(void*) {
  // drive the led on a fixed tick
  TickType_t last = xTaskGetTickCount();
  for (;;) {
    led.loop();
    vTaskDelayUntil(&last, pdMS_TO_TICKS(LedService::kTickMs));
  }
}

// startup and restart coordination
bool services_started = false;

volatile bool restart_pending = false;
volatile uint32_t restart_at_ms = 0;



// firmware upload state and counters
enum class OtaState : uint8_t { Idle, Active, Done, Failed, Denied };
OtaState ota_state = OtaState::Idle;
String ota_error;
int ota_http_code = 0;
size_t ota_total = 0;
size_t ota_written = 0;
bool ota_multipart = false;

// pending network changes
volatile bool net_apply_pending = false;
volatile bool net_reset_pending = false;
volatile uint32_t net_action_at_ms = 0;

// radio operations are serialized onto the main loop, never the web task
volatile bool portal_open_pending = false;
volatile bool portal_close_pending = false;
volatile bool net_scan_pending = false;
SemaphoreHandle_t net_scan_done = nullptr;
bool net_scan_ok = false;
String net_scan_error;
String net_scan_json;


// pending link drop and filesystem state
volatile bool link_action_pending = false;
volatile bool link_action_down = false;
volatile uint32_t link_action_at_ms = 0;
volatile uint32_t link_hold_ms = 45000;
volatile bool littlefs_mounted = false;






// http idle-client watchdog settings
constexpr uint32_t kHttpIdleClientMs = 4000;
bool http_client_tracked = false;
uint32_t http_client_last_data_ms = 0;
uint32_t http_idle_kills = 0;
// successful JSON responses prove the web task is serving, not just looping
volatile uint32_t http_requests_ok = 0;
// supervisor recovery attempts (reported by /api/status)
uint32_t supervisor_reader_attempts = 0;
uint32_t supervisor_spotify_attempts = 0;
bool ota_valid_marked = false;
uint32_t ota_health_since_ms = 0;
// fault test: block the main loop until this uptime without a WDT reset
volatile uint32_t debug_main_stall_until_ms = 0;

// boot button and factory reset constants
constexpr uint8_t kRandomPin = 3;             
constexpr uint32_t kFactoryResetHoldMs = 10000;  

// json helpers and a callback thunk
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

// pull a named string out of a json body
bool jsonBool(const JsonValue* value, bool fallback) {
  if (value == nullptr || value->type != JsonValue::kBool) {
    return fallback;
  }
  return value->boolean;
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

// pull a named boolean out of a json body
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
  if (code == 200) {
    ++http_requests_ok;
  }
}

// send a caller-owned buffer without first copying it into a heap String.
// Used by the frequently polled version endpoint to avoid a transient
// allocation on every dashboard tick.
void sendJsonBuffer(int code, const char* body, size_t length) {
  server.setContentLength(length);
  server.send(code, "application/json", "");
  if (length > 0) {
    server.sendContent(body, length);
  }
  if (code == 200) {
    ++http_requests_ok;
  }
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
  
  
  if (server.hasHeader("X-Jukify-Pin")) {
    value = server.header("X-Jukify-Pin");
  } else if (server.hasHeader("X-Jukeslot-Pin")) {
    value = server.header("X-Jukeslot-Pin");
  } else if (server.hasArg("pin")) {
    value = server.arg("pin");
  }
  value.trim();
  return value;
}





// shared helpers defined lower in the file
void appendSettingsFields(String& body);
void appendSelectionsFields(String& body);
bool readJsonObject(JsonDoc& doc, String& error);

bool requirePin(bool allow_default = false) {
  
  
  
  // skip the gate when the web pin is off
  if (!config.webPinEnabled()) {
    return true;
  }
  const String supplied = suppliedPin();
  // reject missing or wrong pins
  if (supplied.length() == 0) {
    sendPinError(401, "PIN required");
    return false;
  }
  if (!config.verifyPin(supplied)) {
    sendPinError(401, "wrong PIN");
    return false;
  }
  // force a pin change before anything else
  if (!allow_default && config.pinIsDefault()) {
    sendJson(403,
             "{\"ok\":false,\"error\":\"PIN change required\","
             "\"must_change\":true}");
    return false;
  }
  return true;
}

String networkStateJson() {
  // build the network status block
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
  // portal and provisioning state
  body += ",\"portal_open\":";
  body += boolJson(network.portalOpen());
  body += ",\"provisioning\":";
  body += boolJson(network.provisioning());
  body += ",\"joining\":";
  body += boolJson(!network.connected() && network.ssid()[0] != '\0');
  body += ",\"station_status\":";
  body += network.stationStatus();
  // access point and identity details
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
  // clock and uptime
  body += "\",\"ntp_synced\":";
  body += boolJson(network.timeSynced());
  body += ",\"time\":";
  body += static_cast<long>(network.now());
  body += ",\"uptime_ms\":";
  body += static_cast<unsigned long>(network.uptimeMs());
  return body;
}

void handleVersion() {
  // collect config and ota partition info
  const DeviceConfig& cfg = config.config();
  const esp_partition_t* running = esp_ota_get_running_partition();
  const esp_partition_t* next = esp_ota_get_next_update_partition(nullptr);
  const char* running_label = running ? running->label : "none";
  const char* next_label = next ? next->label : "none";
  // build the version and health document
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
           "\"main_stack_free\":%u,"
           "\"reader_stack_size\":%lu,\"web_stack_size\":%lu,"
           "\"led_stack_size\":%lu,\"spotify_stack_size\":%lu,"
           "\"reader_loops\":%lu,\"web_loops\":%lu,"
           "\"lock_wait_max_us\":%lu,\"lock_hold_max_us\":%lu,"
           "\"lock_contention\":%lu,"
           "\"lock_hold_file\":\"%s\",\"lock_hold_line\":%lu},"
           "\"safe_mode\":%s,"
           "\"boot\":{\"reset_reason\":%u,\"reset_reason_name\":\"%s\","
           "\"crash_count\":%lu,\"abnormal_count\":%lu},"
           "\"memory\":{\"free\":%lu,\"largest\":%lu,"
           "\"min_free\":%lu,\"min_largest\":%lu,\"low\":%s,"
           "\"low_entries\":%lu,\"polls_deferred\":%lu},"
           "\"watchdog\":{\"timeout_s\":%lu,\"main_max_ms\":%lu,"
           "\"reader_max_ms\":%lu},"
           "\"supervisor\":{\"reader_attempts\":%lu,"
           "\"spotify_attempts\":%lu},"
           "\"ota_valid\":%s,\"ota_gate_since_ms\":%lu}",
           // firmware and network identity
           JUKIFY_VERSION, identity.deviceName(),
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
           static_cast<double>(cfg.storedVolumeLevel()), boolJson(cfg.shuffle),
           static_cast<unsigned>(cfg.repeat), boolJson(littlefs_mounted),
           static_cast<unsigned long>(littlefs_mounted ? LittleFS.totalBytes() : 0),
           static_cast<unsigned long>(littlefs_mounted ? LittleFS.usedBytes() : 0),
           // reader health counters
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
           // task priorities and stack headroom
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
           static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)),
           static_cast<unsigned long>(kReaderTaskStack),
           static_cast<unsigned long>(kWebTaskStack),
           static_cast<unsigned long>(kLedTaskStack),
           static_cast<unsigned long>(spotify.workerStackSize()),
           static_cast<unsigned long>(reader_task_loops),
           static_cast<unsigned long>(web_task_loops),
           // lock contention stats
           static_cast<unsigned long>(stateLockWaitMaxUs()),
           static_cast<unsigned long>(stateLockHoldMaxUs()),
           static_cast<unsigned long>(stateLockContentionCount()),
           stateLockMaxHoldFile(),
           static_cast<unsigned long>(stateLockMaxHoldLine()),
           boolJson(BootGuard::safeMode()),
           static_cast<unsigned>(BootGuard::status().reset_reason),
           BootGuard::resetReasonName(BootGuard::status().reset_reason),
           static_cast<unsigned long>(BootGuard::status().crash_count),
           static_cast<unsigned long>(BootGuard::status().abnormal_count),
           static_cast<unsigned long>(MemoryGuard::freeHeap()),
           static_cast<unsigned long>(MemoryGuard::largestBlock()),
           static_cast<unsigned long>(MemoryGuard::minFreeHeap()),
           static_cast<unsigned long>(MemoryGuard::minLargestBlock()),
           boolJson(MemoryGuard::low()),
           static_cast<unsigned long>(MemoryGuard::lowEntries()),
           static_cast<unsigned long>(MemoryGuard::pollsDeferred()),
           static_cast<unsigned long>(kTaskWatchdogSeconds),
           static_cast<unsigned long>(main_loop_max_ms),
           static_cast<unsigned long>(reader_loop_max_ms),
           static_cast<unsigned long>(supervisor_reader_attempts),
           static_cast<unsigned long>(supervisor_spotify_attempts),
           boolJson(ota_valid_marked),
           static_cast<unsigned long>(ota_health_since_ms));
  sendJsonBuffer(200, body, strnlen(body, sizeof(body)));
}

void handleStatus() {
  if (!requirePin()) {
    return;
  }
  CrashBreadcrumb::Guard status_crumb("web_status", "web");

  // under critical heap pressure answer with a tiny body instead of building
  // the full status document
  if (ESP.getFreeHeap() < 12288 || ESP.getMaxAllocHeap() < 9216) {
    String tiny = "{\"version\":\"";
    tiny += JUKIFY_VERSION;
    tiny += "\",\"id\":\"\",\"uptime\":";
    tiny += static_cast<unsigned long>(millis() / 1000UL);
    tiny += ",\"boot_count\":";
    tiny += static_cast<unsigned long>(BootGuard::status().boot_count);
    tiny += ",\"memory\":{\"free\":";
    tiny += static_cast<unsigned long>(ESP.getFreeHeap());
    tiny += ",\"largest\":";
    tiny += static_cast<unsigned long>(ESP.getMaxAllocHeap());
    tiny += ",\"low\":true},\"safe_mode\":true}";
    server.send(200, "application/json", tiny);
    return;
  }

  // fast mode trims the payload for dashboards. Reserve the measured body
  // sizes (about 3.9 KB fast, 7.5 KB full) so the String does not grow through
  // several heap moves while the device is under pressure.
  const bool fast = server.hasArg("fast");
  String body;
  body.reserve(fast ? 4300 : 8000);
  // identity and network block
  body += "{\"version\":\"";
  body += JUKIFY_VERSION;
  body += "\",\"id\":\"";
  body += identity.deviceName();
  body += "\",\"uptime\":";
  body += static_cast<unsigned long>(millis() / 1000);
  body += ",\"network\":{";
  body += networkStateJson();
  body += "}";

  // boot health, heap floor and supervisor counters
  body += ",\"safe_mode\":";
  body += boolJson(BootGuard::safeMode());
  body += ",\"boot\":{\"reset_reason\":";
  body += static_cast<unsigned>(BootGuard::status().reset_reason);
  body += ",\"reset_reason_name\":\"";
  body += BootGuard::resetReasonName(BootGuard::status().reset_reason);
  body += "\",\"crash_count\":";
  body += static_cast<unsigned long>(BootGuard::status().crash_count);
  body += ",\"abnormal_count\":";
  body += static_cast<unsigned long>(BootGuard::status().abnormal_count);
  body += "},\"memory\":{\"free\":";
  body += static_cast<unsigned long>(MemoryGuard::freeHeap());
  body += ",\"largest\":";
  body += static_cast<unsigned long>(MemoryGuard::largestBlock());
  body += ",\"min_free\":";
  body += static_cast<unsigned long>(MemoryGuard::minFreeHeap());
  body += ",\"min_largest\":";
  body += static_cast<unsigned long>(MemoryGuard::minLargestBlock());
  body += ",\"low\":";
  body += boolJson(MemoryGuard::low());
  body += ",\"low_entries\":";
  body += static_cast<unsigned long>(MemoryGuard::lowEntries());
  body += ",\"polls_deferred\":";
  body += static_cast<unsigned long>(MemoryGuard::pollsDeferred());
  CrashBreadcrumb::Marker crumb;
  if (CrashBreadcrumb::last(crumb)) {
    body += "},\"breadcrumb\":{\"seq\":";
    body += static_cast<unsigned long>(crumb.seq);
    body += ",\"running\":";
    body += boolJson(crumb.running);
    body += ",\"operation\":\"";
    body += jsonEscape(crumb.operation);
    body += "\",\"task\":\"";
    body += jsonEscape(crumb.task);
    body += "\",\"free\":";
    body += static_cast<unsigned long>(crumb.free_heap);
    body += ",\"largest\":";
    body += static_cast<unsigned long>(crumb.largest);
    body += ",\"writes\":";
    body += static_cast<unsigned long>(CrashBreadcrumb::writes());
    body += ",\"skipped\":";
    body += static_cast<unsigned long>(CrashBreadcrumb::skipped());
    body += ",\"write_failures\":";
    body += static_cast<unsigned long>(CrashBreadcrumb::writeFailures());
  }
  body += "},\"log\":{\"mask\":";
  body += static_cast<unsigned>(Log.mask());
  body += ",\"error\":";
  body += boolJson((Log.mask() & LogService::typeBit(LogLevel::Error)) != 0);
  body += ",\"warning\":";
  body += boolJson((Log.mask() & LogService::typeBit(LogLevel::Warn)) != 0);
  body += ",\"info\":";
  body += boolJson((Log.mask() & LogService::typeBit(LogLevel::Info)) != 0);
  body += ",\"debug\":";
  body += boolJson((Log.mask() & LogService::typeBit(LogLevel::Debug)) != 0);
  body += "},\"watchdog\":{\"timeout_s\":";
  body += static_cast<unsigned long>(kTaskWatchdogSeconds);
  body += ",\"main_max_ms\":";
  body += static_cast<unsigned long>(main_loop_max_ms);
  body += ",\"reader_max_ms\":";
  body += static_cast<unsigned long>(reader_loop_max_ms);
  body += "},\"supervisor\":{\"reader_attempts\":";
  body += static_cast<unsigned long>(supervisor_reader_attempts);
  body += ",\"spotify_attempts\":";
  body += static_cast<unsigned long>(supervisor_spotify_attempts);
  body += "}";

  // reader state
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

  // current tag details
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

  // selections
  body += ",\"selections\":{\"user\":\"";
  body += jsonEscape(selections.user().c_str());
  body += "\",\"device\":\"";
  body += jsonEscape(selections.device().c_str());
  body += "\"}";

  // slot usage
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

  // fast responses stop after the live state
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

  // registry summaries
  body += ",\"registries\":{\"users\":";
  body += registries.usersSummaryJson();
  body += ",\"devices\":";
  body += registries.devicesSummaryJson();
  body += "}";

  // onboarding state
  body += ",\"onboarding\":{\"credentials_configured\":";
  body += boolJson(spotify.appCredentialsSet());
  body += ",\"users_count\":";
  body += registries.userCount();
  body += ",\"user_slots_free\":";
  body += Registries::kUserCount - registries.userCount();
  body += ",\"provisioning\":";
  body += boolJson(network.provisioning());
  body += "}";

  // tag rejection stats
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

  // tag handler state
  body += ",\"tag_handler\":";
  body += tag_handler.statusJson();

  // notifications: no stored ring since the notification UI was removed
  body += ",\"notifications\":{\"count\":";
  body += static_cast<unsigned long>(notifications.count());
  body += ",\"catalogue\":";
  body += static_cast<unsigned long>(NotificationService::catalogueCount());
  body += "}";

  body += ',';
  // settings fields
  appendSettingsFields(body);

  // spotify and playback
  body += ",\"spotify\":";
  body += spotify.stateJson();
  body += ",\"playback\":";
  body += playback.statusJson();

  // buttons, led and mqtt
  body += ",\"buttons\":";
  body += buttons.statusJson();

  body += ",\"led\":";
  body += led.statusJson();

  body += ",\"mqtt\":";
  body += mqtt.statusJson();

  // count configured slots
  int configured_slots = 0;
  for (int i = 0; i < SlotStore::kCount; ++i) {
    if (!slots.slotEmpty(i)) {
      ++configured_slots;
    }
  }
  // config summary
  body += ",\"config\":{\"format\":\"jukify-config\",\"version\":1,"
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

  // counters
  body += ",\"counters\":";
  body += Counters.json();
  body += "}";
  sendJson(200, body);
}

void handleNetworkGet() {
  const NetworkConfig nc = config.network();
  // stored config plus live state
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
  // read the body and start from stored config
  const String body = server.arg("plain");
  NetworkConfig nc = config.network();

  String value;
  bool found = false;

  // ssid must be present and sane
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

  
  // a blank password keeps the stored one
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
  // static addressing flag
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

  // copy address fields with validation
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

  
  // static mode needs a full address set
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
  
  // keep dns2 in step with dns1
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

  
  net_apply_pending = true;
  net_reset_pending = false;
  net_action_at_ms = millis() + 300;
}

void handleNetworkPortalClose() {
  // schedule the radio change for the main loop
  portal_close_pending = true;
  portal_open_pending = false;
  const uint32_t started = millis();
  while (network.portalOpen() && millis() - started < 1500) {
    vTaskDelay(pdMS_TO_TICKS(20));
  }
  String body = "{\"ok\":true,\"scheduled\":true,\"portal_open\":";
  body += boolJson(network.portalOpen());
  body += "}";
  sendJson(200, body);
}

void handleNetworkPortal() {
  // schedule the radio change for the main loop
  portal_open_pending = true;
  portal_close_pending = false;
  const uint32_t started = millis();
  while (!network.portalOpen() && millis() - started < 1500) {
    vTaskDelay(pdMS_TO_TICKS(20));
  }
  const bool open = network.portalOpen();
  String body = "{\"ok\":";
  body += boolJson(open);
  body += ",\"scheduled\":true,\"portal_open\":";
  body += boolJson(open);
  body += ",\"ssid\":\"";
  body += jsonEscape(identity.apSsid());
  body += "\",\"ap_ip\":\"";
  body += open ? network.apIp() : String();
  body += "\"}";
  sendJson(200, body);
}

void handleNetworkFactoryReset() {
  
  // clear only the network namespace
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




void handleFactoryReset() {
  if (!requirePin()) {
    return;
  }
  // erase everything and reboot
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





String mqttConfigJson() {
  const MqttConfig cfg = config.mqtt();
  // build the mqtt config block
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
  // accept the mqtt object or a flat body
  const JsonValue* node = doc.root()->get("mqtt");
  if (node != nullptr && !node->isObject()) {
    sendError(400, "mqtt must be an object");
    return;
  }
  const JsonValue* body_node = node != nullptr ? node : doc.root();

  // apply each field that is present
  MqttConfig cfg = config.mqtt();
  const JsonValue* value = nullptr;

  // toggle flags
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

  // connection details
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

  // a blank password keeps the stored one
  value = body_node->get("password");
  if (value != nullptr) {
    if (!value->isString()) {
      sendError(400, "password must be a string");
      return;
    }
    if (value->text.length() > 127) {
      sendError(400, "password longer than 127 characters");
      return;
    }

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

  // enabled mqtt needs a host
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
  // restore the link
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
  // never build the log body under critical heap pressure
  if (ESP.getFreeHeap() < 8192 || ESP.getMaxAllocHeap() < 4096) {
    String body = "{\"lines\":[],\"next\":";
    body += static_cast<unsigned long>(Log.nextSeq());
    body += ",\"buffered\":0,\"seeded\":false,\"warnings\":0,\"errors\":0,"
            "\"mask\":0,\"truncated\":true}";
    server.send(200, "application/json", body);
    return;
  }
  uint32_t since = 0;
  if (server.hasArg("since")) {
    since = static_cast<uint32_t>(strtoul(server.arg("since").c_str(), nullptr, 10));
  }
  server.send(200, "application/json", Log.json(since));
}

// debug: honest split between RAM and flash consumers
void handleDebugMemoryGet() {
  if (!requirePin()) {
    return;
  }
  const unsigned reader_free =
      reader_task != nullptr ? uxTaskGetStackHighWaterMark(reader_task) : 0;
  const unsigned web_free =
      web_task != nullptr ? uxTaskGetStackHighWaterMark(web_task) : 0;
  const unsigned led_free =
      led_task != nullptr ? uxTaskGetStackHighWaterMark(led_task) : 0;
  const unsigned spotify_free = spotify.workerStackFree();
  const unsigned main_free = uxTaskGetStackHighWaterMark(nullptr);
  const unsigned long main_size =
      static_cast<unsigned long>(CONFIG_ARDUINO_LOOP_STACK_SIZE);
  String body;
  body.reserve(1800);
  body += "{\"heap\":{\"free\":";
  body += static_cast<unsigned long>(ESP.getFreeHeap());
  body += ",\"largest\":";
  body += static_cast<unsigned long>(
      heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
  body += ",\"api_tls\":";
  body += boolJson(spotify.apiTlsConnected());
  body += ",\"accounts_tls\":";
  body += boolJson(spotify.accountsTlsConnected());
  body += "},\"tls_arena\":{\"size\":";
  body += static_cast<unsigned long>(TlsArena::size());
  body += ",\"used\":";
  body += static_cast<unsigned long>(TlsArena::used());
  body += ",\"high_water\":";
  body += static_cast<unsigned long>(TlsArena::highWater());
  body += ",\"largest_free\":";
  body += static_cast<unsigned long>(TlsArena::largestFree());
  body += ",\"allocations\":";
  body += static_cast<unsigned long>(TlsArena::allocations());
  body += ",\"frees\":";
  body += static_cast<unsigned long>(TlsArena::frees());
  body += ",\"failures\":";
  body += static_cast<unsigned long>(TlsArena::failures());
  body += ",\"registered\":";
  body += boolJson(TlsArena::registered());
  body += "},\"tasks\":{\"reader\":{\"size\":";
  body += static_cast<unsigned long>(kReaderTaskStack);
  body += ",\"free\":";
  body += reader_free;
  body += ",\"used\":";
  body += static_cast<unsigned long>(kReaderTaskStack - reader_free);
  body += "},\"web\":{\"size\":";
  body += static_cast<unsigned long>(kWebTaskStack);
  body += ",\"free\":";
  body += web_free;
  body += ",\"used\":";
  body += static_cast<unsigned long>(kWebTaskStack - web_free);
  body += "},\"led\":{\"size\":";
  body += static_cast<unsigned long>(kLedTaskStack);
  body += ",\"free\":";
  body += led_free;
  body += ",\"used\":";
  body += static_cast<unsigned long>(kLedTaskStack - led_free);
  body += "},\"spotify\":{\"size\":";
  body += static_cast<unsigned long>(spotify.workerStackSize());
  body += ",\"free\":";
  body += spotify_free;
  body += ",\"used\":";
  body += static_cast<unsigned long>(spotify.workerStackSize() - spotify_free);
  body += "},\"main\":{\"size\":";
  body += main_size;
  body += ",\"free\":";
  body += main_free;
  body += ",\"used\":";
  body += static_cast<unsigned long>(main_size - main_free);
  body += "}},\"static_ram\":{\"log_service\":";
  body += static_cast<unsigned long>(sizeof(LogService));
  body += ",\"log_buffers\":";
  body += static_cast<unsigned long>(LogService::staticBytes());
  body += ",\"notifications\":";
  body += static_cast<unsigned long>(sizeof(NotificationService));
  body += ",\"slots\":";
  body += static_cast<unsigned long>(sizeof(SlotStore));
  body += ",\"registries\":";
  body += static_cast<unsigned long>(sizeof(Registries));
  body += ",\"selections\":";
  body += static_cast<unsigned long>(sizeof(SelectionStore));
  body += ",\"config\":";
  body += static_cast<unsigned long>(sizeof(ConfigStore));
  body += ",\"spotify\":";
  body += static_cast<unsigned long>(sizeof(SpotifyClient));
  body += ",\"playback\":";
  body += static_cast<unsigned long>(sizeof(PlaybackController));
  body += ",\"display\":";
  body += static_cast<unsigned long>(sizeof(DisplayService));
  body += ",\"led\":";
  body += static_cast<unsigned long>(sizeof(LedService));
  body += ",\"buttons\":";
  body += static_cast<unsigned long>(sizeof(ButtonService));
  body += ",\"network\":";
  body += static_cast<unsigned long>(sizeof(NetworkService));
  body += ",\"reader\":";
  body += static_cast<unsigned long>(sizeof(ReaderService));
  body += ",\"tag_handler\":";
  body += static_cast<unsigned long>(sizeof(TagHandler));
  body += ",\"mqtt\":";
  body += static_cast<unsigned long>(sizeof(MqttBridge));
  body += "},\"flash\":{\"spa_plain\":";
  body += static_cast<unsigned long>(kSpaPageLen);
  body += ",\"spa_gzip\":";
  body += static_cast<unsigned long>(kSpaPageGzLen);
  body += ",\"app\":";
  body += static_cast<unsigned long>(ESP.getSketchSize());
  body += "},\"log\":{\"live\":";
  body += static_cast<unsigned long>(LogService::kLiveSize);
  body += ",\"live_low\":";
  body += static_cast<unsigned long>(LogService::kLiveLowSize);
  body += ",\"warn_cache\":";
  body += static_cast<unsigned long>(LogService::kCacheCount *
                                     LogService::kCacheLine);
  body += ",\"error_cache\":";
  body += static_cast<unsigned long>(LogService::kCacheCount *
                                     LogService::kCacheLine);
  body += "}}";
  sendJson(200, body);
}

// set the persisted per-type log stream mask
void handleLogMask() {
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
  uint8_t mask = Log.mask();
  const JsonValue* mask_node = root->get("mask");
  if (mask_node != nullptr && mask_node->isNumber()) {
    const long value = static_cast<long>(mask_node->number);
    if (value < 0 || value > 15) {
      sendError(400, "mask must be 0..15");
      return;
    }
    mask = static_cast<uint8_t>(value);
  } else {
    mask = 0;
    if (jsonBool(root->get("error"), false)) {
      mask |= LogService::typeBit(LogLevel::Error);
    }
    if (jsonBool(root->get("warning"), false)) {
      mask |= LogService::typeBit(LogLevel::Warn);
    }
    if (jsonBool(root->get("info"), false)) {
      mask |= LogService::typeBit(LogLevel::Info);
    }
    if (jsonBool(root->get("debug"), false)) {
      mask |= LogService::typeBit(LogLevel::Debug);
    }
  }
  Log.setMask(mask);
  String body = "{\"ok\":true,\"mask\":";
  body += static_cast<unsigned>(Log.mask());
  body += "}";
  sendJson(200, body);
}

// deterministic low-memory log policy test: enable the throttle, emit lines
// that must be suppressed or rate limited, and disable it again
void handleDebugLogPressure() {
  if (!requirePin()) {
    return;
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }
  const bool enabled = jsonBool(doc.root()->get("enabled"), true);
  // diagnostic line generator for the cache and suppression checks
  const String emit_level = jsonString(doc.root()->get("level"), "");
  const String emit_text =
      jsonString(doc.root()->get("text"), emit_level);
  long emit_count = jsonLong(doc.root()->get("count"), 0);
  if (emit_level.length() > 0 && emit_count > 0) {
    if (emit_count > 20) {
      emit_count = 20;
    }
    LogLevel level = LogLevel::Info;
    if (emit_level == "debug") {
      level = LogLevel::Debug;
    } else if (emit_level == "warn") {
      level = LogLevel::Warn;
    } else if (emit_level == "error") {
      level = LogLevel::Error;
    }
    for (long i = 0; i < emit_count; ++i) {
      Log.logf(level, "LOGTEST", "%s %ld", emit_text.c_str(), i);
    }
    String body = "{\"ok\":true,\"emitted\":";
    body += static_cast<unsigned long>(emit_count);
    body += "}";
    sendJson(200, body);
    return;
  }
  Log.setLowMemoryOverride(enabled);
  if (enabled) {
    // the transition WARN is emitted, then DEBUG/INFO are suppressed and the
    // repeated WARN/ERROR are limited to the first line in the window
    Log.warn("MEMTEST", "low-memory log policy test: warn line");
    Log.debug("MEMTEST", "low-memory log policy test: debug line (suppressed)");
    Log.info("MEMTEST", "low-memory log policy test: info line (suppressed)");
    Log.warn("MEMTEST", "low-memory log policy test: warn line");
    Log.warn("MEMTEST", "low-memory log policy test: warn line");
    Log.error("MEMTEST", "low-memory log policy test: error line");
    Log.error("MEMTEST", "low-memory log policy test: error line");
  } else {
    Log.warn("MEMTEST", "low-memory log policy disabled");
  }
  String body = "{\"ok\":true,\"low_memory\":";
  body += boolJson(Log.lowMemoryMode());
  body += ",\"log_static_bytes\":";
  body += static_cast<unsigned long>(LogService::staticBytes());
  body += ",\"live_capacity\":";
  body += static_cast<unsigned long>(
      Log.lowMemoryMode() ? LogService::kLiveLowSize : LogService::kLiveSize);
  body += "}";
  sendJson(200, body);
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
  body += "\",\"stats\":{\"free_entries\":";
  body += static_cast<unsigned long>(NvsGuard::freeEntries());
  body += ",\"used_entries\":";
  body += static_cast<unsigned long>(NvsGuard::usedEntries());
  body += ",\"total_entries\":";
  body += static_cast<unsigned long>(NvsGuard::totalEntries());
  body += ",\"namespaces\":";
  body += static_cast<unsigned long>(NvsGuard::namespaceCount());
  body += ",\"full\":";
  body += boolJson(NvsGuard::partitionFull());
  body += "},\"fault_injection\":{\"write_failures_armed\":";
  body += static_cast<unsigned long>(NvsGuard::armedWriteFailures());
  body += "}}";
  sendJson(200, body);
}

void handleNvsFail() {
  if (!requirePin()) {
    return;
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }
  long count = jsonLong(doc.root()->get("count"), 1);
  if (count < 1) {
    count = 1;
  }
  if (count > 32) {
    count = 32;
  }
  NvsGuard::armWriteFailure(static_cast<uint32_t>(count));
  String body = "{\"ok\":true,\"write_failures_armed\":";
  body += static_cast<unsigned long>(NvsGuard::armedWriteFailures());
  body += '}';
  sendJson(200, body);
}

void handleNvsTorn() {
  if (!requirePin()) {
    return;
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }
  const String store = jsonString(doc.root()->get("store"), "slots");
  const bool complete = jsonBool(doc.root()->get("complete"), false);
  const bool reboot = jsonBool(doc.root()->get("reboot"), false);
  bool ok = false;
  if (store == "slots") {
    ok = slots.debugInjectTornJournal(complete);
  } else if (store == "users") {
    ok = registries.debugInjectTornJournal(true, complete);
  } else if (store == "devices") {
    ok = registries.debugInjectTornJournal(false, complete);
  } else if (store == "all") {
    // write all three journals, then reset before the service loops can
    // recover them in place, so the boot path is what recovers them
    ok = slots.debugInjectTornJournal(complete);
    ok = registries.debugInjectTornJournal(true, complete) && ok;
    ok = registries.debugInjectTornJournal(false, complete) && ok;
  } else {
    sendError(400, "store must be slots, users, devices or all");
    return;
  }
  String body = "{\"ok\":";
  body += boolJson(ok);
  body += ",\"store\":\"";
  body += jsonEscape(store.c_str());
  body += "\",\"complete\":";
  body += boolJson(complete);
  body += ",\"reboot_required\":true,\"rebooting\":";
  body += boolJson(reboot);
  body += '}';
  sendJson(ok ? 200 : 500, body);
  if (reboot) {
    // give the response a moment, then reset before the main loop runs
    delay(50);
    ESP.restart();
  }
}

void handleNvsCorrupt() {
  if (!requirePin()) {
    return;
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }
  const String store = jsonString(doc.root()->get("store"), "slots");
  const int index = static_cast<int>(jsonLong(doc.root()->get("index"), 0));
  bool ok = false;
  if (store == "slots") {
    ok = slots.debugCorruptRecord(index);
  } else if (store == "users") {
    ok = registries.debugCorruptRecord(true, index);
  } else if (store == "devices") {
    ok = registries.debugCorruptRecord(false, index);
  } else {
    sendError(400, "store must be slots, users or devices");
    return;
  }
  String body = "{\"ok\":";
  body += boolJson(ok);
  body += ",\"store\":\"";
  body += jsonEscape(store.c_str());
  body += "\",\"index\":";
  body += index;
  body += ",\"reboot_required\":true}";
  sendJson(ok ? 200 : 500, body);
}

void handleNvsSchema() {
  if (!requirePin()) {
    return;
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }
  long schema = jsonLong(doc.root()->get("schema"), 99);
  if (schema < 1 || schema > 65535) {
    schema = 99;
  }
  const bool ok = config.debugSetSchema(static_cast<uint16_t>(schema));
  String body = "{\"ok\":";
  body += boolJson(ok);
  body += ",\"schema\":";
  body += schema;
  body += ",\"reboot_required\":true}";
  sendJson(ok ? 200 : 500, body);
}

void handleNvsClearJournal() {
  if (!requirePin()) {
    return;
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }
  const String store = jsonString(doc.root()->get("store"), "slots");
  if (store == "slots") {
    slots.debugClearJournal();
  } else if (store == "users") {
    registries.debugClearJournal(true);
  } else if (store == "devices") {
    registries.debugClearJournal(false);
  } else {
    sendError(400, "store must be slots, users or devices");
    return;
  }
  sendJson(200, "{\"ok\":true}");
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

void handleDebugSafeMode() {
  if (!requirePin()) {
    return;
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }
  const bool restart = jsonBool(doc.root()->get("restart"), true);
  BootGuard::requestSafeMode("debug endpoint");
  String body = "{\"ok\":true,\"safe_mode_next_boot\":true,\"restart\":";
  body += boolJson(restart);
  body += '}';
  sendJson(200, body);
  if (restart) {
    restart_pending = true;
    restart_at_ms = millis() + 500;
  }
}

// deliberately block the main loop without resetting the task watchdog
void handleDebugWdtStall() {
  if (!requirePin()) {
    return;
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }
  long ms = jsonLong(doc.root()->get("ms"), 0);
  if (ms < 1000) {
    ms = 1000;
  }
  if (ms > 90000) {
    ms = 90000;
  }
  Log.error("WDT", "fault test: blocking main loop for %ld ms without reset",
            ms);
  // the handler runs on the web task; schedule the stall on the main loop,
  // which is the task subscribed to the task watchdog
  debug_main_stall_until_ms = millis() + static_cast<uint32_t>(ms);
  String body = "{\"ok\":true,\"main_stall_ms\":";
  body += ms;
  body += '}';
  sendJson(200, body);
}

void handleRestart() {
  if (!requirePin()) {
    return;
  }
  // acknowledge then reboot shortly
  sendJson(200, "{\"ok\":true,\"message\":\"restarting\"}");
  restart_pending = true;
  
  restart_at_ms = millis() + 750;
}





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
  // render accepted slot fields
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
  // render rejected slot fields and reasons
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
  // render accepted registry fields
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
  // render rejected registry fields and reasons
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
  // apply a batch of slot fields
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }
  // collect accepted and rejected fields
  std::vector<SlotFieldResult> applied;
  std::vector<SlotFieldResult> rejected;
  if (!slots.putSlots(doc.root()->get("slots"), applied, rejected, error)) {
    sendError(400, error.c_str());
    return;
  }
  // report each field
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
  // move and report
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
  // account labels and tokens may have changed; re-read the selected token
  playback.pokeUserToken();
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
  if (ok) {
    // the removed user's token must not stay active
    playback.pokeUserToken();
  }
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
  // request a real Spotify device fetch; the cached provider list is stale
  String message;
  bool ok = playback.refreshDevicesNow(message);
  int added = 0;
  std::vector<String> unmapped;
  String status = message;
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





String spotifyDeviceBase() {
  // build the device url for spotify callbacks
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
  // send the browser back to the spa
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

// apply a finished spotify authorization on the owner loop
volatile bool spotify_login_pending = false;
uint32_t spotify_login_started_ms = 0;
String spotify_login_result;

void setSpotifyLoginResult(const String& value) {
  StateGuard guard(__FILE__, __LINE__);
  spotify_login_result = value;
}

String spotifyLoginResultCopy() {
  StateGuard guard(__FILE__, __LINE__);
  return spotify_login_result;
}

void processSpotifyAuthorization() {
  SpotifyResult result;
  if (!spotify.takeAuthorizationResult(result, 0)) {
    return;
  }
  spotify.clearAuthorization();
  spotify_login_pending = false;
  spotify_login_started_ms = 0;
  display.setCommandStatus("");
  if (!result.ok) {
    // keep the specific authorize error visible in the login result
    setSpotifyLoginResult(String("error:") +
                          (result.error.length() > 0 ? result.error
                                                     : String("exchange_failed")));
    Log.warn("SPOT", "authorization exchange failed: %s",
             result.error.c_str());
    return;
  }
  // match the account to a user slot; never take over by display name
  int slot = registries.userIndexForSpotifyAccount(result.account);
  String user_error;
  if (slot > 0) {
    if (!registries.setSpotifyUserIdentity(slot, result.account,
                                           result.display_name, user_error)) {
      setSpotifyLoginResult("error:user_store");
      return;
    }
  } else {
    String message;
    if (!registries.appendUser(result.account, result.display_name, slot,
                               message)) {
      setSpotifyLoginResult(message.indexOf("full") >= 0
                                ? "error:user_slots_full"
                                : "error:user_store");
      return;
    }
  }
  // store the refresh token and select the user
  if (!registries.setUserRefreshToken(slot, result.refresh_token)) {
    setSpotifyLoginResult("error:token_store");
    return;
  }
  selections.setUser(SelectionStore::canonical(slot), nullptr, "login");
  char stored[32];
  snprintf(stored, sizeof(stored), "ok:%02d", slot);
  setSpotifyLoginResult(stored);
  Log.info("SPOT", "authorization stored for user slot %02d", slot);
  // force the controller to adopt the new token immediately
  playback.pokeUserToken();
}

void handleSpotifyCallback() {
  // validate the callback and queue the exchange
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
  // queue the exchange on the worker and return to the spa at once
  if (!spotify.startAuthorize(code, verifier, SpotifyClient::kRedirectUri)) {
    spotify.clearAuthorization();
    sendSpotifyRedirect(base, "login=error&code=busy");
    return;
  }
  spotify_login_pending = true;
  spotify_login_started_ms = millis();
  display.setCommandStatus("Logging in...");
  setSpotifyLoginResult("");
  sendSpotifyRedirect(base, "login=pending");
}

void handleSpotifyGet() {
  if (!requirePin()) {
    return;
  }
  
  
  // merge live state into the config block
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
  body += ",\"login_pending\":";
  body += boolJson(spotify_login_pending || spotify.authPending());
  body += ",\"login_result\":\"";
  body += jsonEscape(spotifyLoginResultCopy().c_str());
  body += "\"}";
  sendJson(200, body);
}

void handleSpotifyPut() {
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
  String client_id = jsonString(root->get("client_id"), "");
  String client_secret = jsonString(root->get("client_secret"), "");
  String refresh_token = jsonString(root->get("refresh_token"), "");
  // save and queue a connection test; the worker reports the outcome
  if (!spotify.saveCredentials(client_id, client_secret, refresh_token, error)) {
    sendError(400, error.c_str());
    return;
  }
  const bool queued = spotify.startTest();
  String body = "{\"ok\":";
  body += boolJson(queued);
  body += ",\"saved\":true,\"queued\":";
  body += boolJson(queued);
  body += ",\"account\":\"\",\"scopes\":\"\",\"error\":\"";
  body += jsonEscape(queued ? "" : "busy; the test will run on the next free slot");
  body += "\",\"spotify\":";
  body += spotify.configJson();
  body += '}';
  sendJson(200, body);
}

void handleSpotifyTest() {
  if (!requirePin()) {
    return;
  }
  // queue the account check on the worker and return at once
  const bool queued = spotify.startTest();
  String body = "{\"ok\":";
  body += boolJson(queued);
  body += ",\"queued\":";
  body += boolJson(queued);
  body += ",\"error\":\"";
  body += jsonEscape(queued ? "" : "a Spotify request is already in progress");
  body += "\",\"account\":\"\",\"scopes\":\"\",\"spotify\":";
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

// append the eight palette mains as a flat json object
void appendLedPaletteObject(
    String& body, const uint32_t palette[LedConfig::kAnimationCount][2]) {
  static const char* const kAnimationKeys[LedConfig::kAnimationCount] = {
      "idle", "normal", "random"};
  static const char* const kSlotKeys[2] = {"_a", "_b"};
  body += "\"led_palette\":{";
  bool first = true;
  for (uint8_t anim = 0; anim < LedConfig::kAnimationCount; ++anim) {
    for (uint8_t slot = 0; slot < 2; ++slot) {
      if (!first) {
        body += ',';
      }
      first = false;
      body += '"';
      body += kAnimationKeys[anim];
      body += kSlotKeys[slot];
      body += "\":\"";
      char buffer[10];
      snprintf(buffer, sizeof(buffer), "#%06lX",
               static_cast<unsigned long>(palette[anim][slot] & 0x00FFFFFFu));
      body += buffer;
      body += '"';
    }
  }
  body += '}';
}

void appendSettingsFields(String& body) {
  const DeviceConfig& cfg = config.config();
  // render the settings and selection fields
  body += "\"settings\":{\"user\":\"";
  body += jsonEscape(selections.user().c_str());
  body += "\",\"device\":\"";
  body += jsonEscape(selections.device().c_str());
  body += "\",\"play_mode\":";
  body += static_cast<unsigned>(cfg.play_mode);
  body += ",\"led_brightness\":";
  body += static_cast<unsigned>(cfg.led_brightness);
  body += ",\"led_idle_brightness\":";
  body += static_cast<unsigned>(cfg.led_idle_brightness);
  body += ",\"led_count\":";
  body += static_cast<unsigned>(cfg.led_count);
  body += ",\"led_progress_bar\":";
  body += boolJson(cfg.led_progress_bar);
  body += ",\"show_cartridge_line\":";
  body += boolJson(cfg.show_cartridge_line);
  body += ",\"stored_volume\":";
  body += String(cfg.storedVolumeLevel(), 2);
  body += ",\"shuffle\":";
  body += boolJson(cfg.shuffle);
  body += ",\"repeat\":";
  body += static_cast<unsigned>(cfg.repeat);
  body += ",\"web_pin_enabled\":";
  body += boolJson(cfg.web_pin_enabled);
  body += ',';
  appendLedPaletteObject(body, cfg.led_palette);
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
  // parsed settings with presence flags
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
  bool has_led_idle_brightness = false;
  long led_idle_brightness = 0;
  bool has_led_count = false;
  long led_count = 0;
  bool has_led_progress_bar = false;
  bool led_progress_bar = false;
  bool has_show_cartridge_line = false;
  bool show_cartridge_line = true;
  bool has_led_palette = false;
  uint32_t led_palette[LedConfig::kAnimationCount][2] = {};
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
                           // accept only whole numbers in range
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




// parse one hex digit or return -1
int hexDigitValue(char c) {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return c - 'a' + 10;
  }
  if (c >= 'A' && c <= 'F') {
    return c - 'A' + 10;
  }
  return -1;
}

// parse "#RRGGBB" or a 0..0xFFFFFF integer into a packed colour
bool parseColorValue(const JsonValue* node, uint32_t& out) {
  if (node == nullptr) {
    return false;
  }
  if (node->isNumber()) {
    const long value = static_cast<long>(node->number);
    if (static_cast<double>(value) != node->number || value < 0 ||
        value > 0xFFFFFF) {
      return false;
    }
    out = static_cast<uint32_t>(value);
    return true;
  }
  if (!node->isString()) {
    return false;
  }
  String text = node->text;
  text.trim();
  if (text.startsWith("#")) {
    text = text.substring(1);
  }
  if (text.length() != 6) {
    return false;
  }
  uint32_t value = 0;
  for (size_t i = 0; i < text.length(); ++i) {
    const int digit = hexDigitValue(text[i]);
    if (digit < 0) {
      return false;
    }
    value = (value << 4) | static_cast<uint32_t>(digit);
  }
  out = value;
  return true;
}

bool parseSettingsValues(const JsonValue* node, SettingsValues& values,
                         // validate each settings field
                         String& field, String& reason) {
  field = "";
  reason = "";
  if (node == nullptr || !node->isObject()) {
    reason = "settings must be an object";
    return false;
  }

  // selection slots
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

  // playback and led settings
  const JsonValue* play_mode = node->get("play_mode");
  if (play_mode != nullptr) {
    long value = 0;
    if (!parseJsonIntegerField(play_mode, 0, 1, value)) {
      field = "play_mode";
      reason = "must be 0 or 1";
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

  const JsonValue* led_idle = node->get("led_idle_brightness");
  if (led_idle != nullptr) {
    long value = 0;
    if (!parseJsonIntegerField(led_idle, 0, 100, value)) {
      field = "led_idle_brightness";
      reason = "must be an integer 0-100";
      return false;
    }
    values.has_led_idle_brightness = true;
    values.led_idle_brightness = value;
  }

  const JsonValue* led_count = node->get("led_count");
  if (led_count != nullptr) {
    long value = 0;
    if (!parseJsonIntegerField(led_count, LedConfig::kMinCount,
                               LedConfig::kMaxCount, value)) {
      field = "led_count";
      reason = "must be an integer 1-64";
      return false;
    }
    values.has_led_count = true;
    values.led_count = value;
  }

  const JsonValue* led_progress_bar = node->get("led_progress_bar");
  if (led_progress_bar != nullptr) {
    if (led_progress_bar->type != JsonValue::kBool) {
      field = "led_progress_bar";
      reason = "must be true or false";
      return false;
    }
    values.has_led_progress_bar = true;
    values.led_progress_bar = led_progress_bar->boolean;
  }

  const JsonValue* show_cartridge_line = node->get("show_cartridge_line");
  if (show_cartridge_line != nullptr) {
    if (show_cartridge_line->type != JsonValue::kBool) {
      field = "show_cartridge_line";
      reason = "must be true or false";
      return false;
    }
    values.has_show_cartridge_line = true;
    values.show_cartridge_line = show_cartridge_line->boolean;
  }

  const JsonValue* palette = node->get("led_palette");
  if (palette != nullptr) {
    if (!palette->isObject()) {
      field = "led_palette";
      reason = "must be an object";
      return false;
    }
    // start from the current palette so a partial object keeps other colours
    const DeviceConfig current = config.config();
    memcpy(values.led_palette, current.led_palette,
           sizeof(values.led_palette));
    values.has_led_palette = true;
    static const char* const kAnimationKeys[LedConfig::kAnimationCount] = {
        "idle", "normal", "random"};
    static const char* const kSlotKeys[2] = {"_a", "_b"};
    for (uint8_t anim = 0; anim < LedConfig::kAnimationCount; ++anim) {
      for (uint8_t slot = 0; slot < 2; ++slot) {
        String key = String(kAnimationKeys[anim]) + kSlotKeys[slot];
        const JsonValue* color = palette->get(key.c_str());
        if (color == nullptr) {
          continue;
        }
        uint32_t rgb = 0;
        if (!parseColorValue(color, rgb)) {
          field = String("led_palette.") + key;
          reason = "must be #RRGGBB";
          return false;
        }
        values.led_palette[anim][slot] = rgb;
      }
    }
  }

  // volume, shuffle and repeat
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

  // web pin toggle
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
  // apply only the supplied fields
  bool ok = true;
  const String before_user = selections.user();
  const String before_device = selections.device();
  if (values.has_user) {
    ok = selections.setUser(values.user, nullptr, "settings") && ok;
  }
  if (values.has_device) {
    ok = selections.setDevice(values.device, nullptr, "settings") && ok;
  }
  if (values.has_play_mode) {
    // go through the shared optimistic play-mode path, not a dead config store
    String mode_message;
    ok = playback.setPlayModeNow(static_cast<uint8_t>(values.play_mode),
                                 mode_message) &&
         ok;
  }
  if (values.has_led_brightness) {
    ok = config.setLedBrightness(static_cast<uint8_t>(values.led_brightness)) &&
         ok;
  }
  if (values.has_led_idle_brightness) {
    ok = config.setLedIdleBrightness(
             static_cast<uint8_t>(values.led_idle_brightness)) &&
         ok;
  }
  if (values.has_led_count) {
    ok = config.setLedCount(static_cast<uint8_t>(values.led_count)) && ok;
  }
  if (values.has_led_progress_bar) {
    ok = config.setLedProgressBar(values.led_progress_bar) && ok;
  }
  if (values.has_show_cartridge_line) {
    ok = config.setShowCartridgeLine(values.show_cartridge_line) && ok;
  }
  if (values.has_led_palette) {
    ok = config.setLedPalette(values.led_palette) && ok;
  }
  if (values.has_stored_volume) {
    // a web volume change is a user change: store it and push it now
    String volume_message;
    playback.setVolumeAbsolute(static_cast<float>(values.stored_volume),
                               volume_message);
    (void)volume_message;
  }
  if (values.has_shuffle) {
    // the boolean was a dead store: drive the same optimistic shuffle path
    String shuffle_message;
    playback.setShuffleNow(values.shuffle, shuffle_message);
  }
  if (values.has_repeat) {
    ok = config.setRepeat(static_cast<uint8_t>(values.repeat)) && ok;
  }
  if (values.has_web_pin_enabled) {
    ok = config.setWebPinEnabled(values.web_pin_enabled) && ok;
  }
  // a settings write may point at a slot that no longer exists
  registries.healUserSelection("settings");
  registries.healDeviceSelection("settings");
  // a changed selection takes the same optimistic route as a menu commit
  const bool user_changed = values.has_user && selections.user() != before_user;
  const bool device_changed =
      values.has_device && selections.device() != before_device;
  if (user_changed || device_changed) {
    playback.selectionChanged(user_changed, device_changed, true);
  }
  return ok;
}

// helpers for the applied-field list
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
  if (playback.locked()) {
    sendError(423, "locked: resolve the tag conflict");
    return;
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }

  
  
  // accept an optional settings wrapper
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
  if (values.has_led_idle_brightness) {
    appendAppliedNumber(
        body, first, "led_idle_brightness",
        static_cast<long>(config.config().led_idle_brightness));
  }
  if (values.has_led_count) {
    appendAppliedNumber(body, first, "led_count",
                        static_cast<long>(config.config().led_count));
  }
  if (values.has_led_progress_bar) {
    if (!first) {
      body += ',';
    }
    first = false;
    body += "\"led_progress_bar\":";
    body += boolJson(config.config().led_progress_bar);
  }
  if (values.has_show_cartridge_line) {
    if (!first) {
      body += ',';
    }
    first = false;
    body += "\"show_cartridge_line\":";
    body += boolJson(config.config().show_cartridge_line);
  }
  if (values.has_led_palette) {
    if (!first) {
      body += ',';
    }
    first = false;
    const DeviceConfig applied = config.config();
    appendLedPaletteObject(body, applied.led_palette);
  }
  if (values.has_stored_volume) {
    appendAppliedString(body, first, "stored_volume",
                        String(config.config().storedVolumeLevel(), 2));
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
  // include repaired selections and current settings
  body += "},\"repaired\":{\"user\":";
  body += boolJson(values.user_repaired);
  body += ",\"device\":";
  body += boolJson(values.device_repaired);
  body += "},";
  appendSettingsBody(body);
  body += '}';
  sendJson(200, body);
}





void handlePinStatus() {
  // report pin state without revealing it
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
  
  
  if (!config.webPinEnabled()) {
    // no gate when the pin is disabled
    sendJson(200, "{\"ok\":true,\"must_change\":false}");
    return;
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }
  // check the supplied pin
  const JsonValue* node = doc.root()->get("pin");
  if (node == nullptr || !node->isString()) {
    sendError(400, "pin must be a string");
    return;
  }
  String candidate = node->text;
  candidate.trim();
  if (!config.verifyPin(candidate)) {
    
    // answer wrong pins with the pin flag
    sendPinError(401, "wrong PIN");
    return;
  }
  String body = "{\"ok\":true,\"must_change\":";
  body += boolJson(config.pinIsDefault());
  body += '}';
  sendJson(200, body);
}

void handlePinPut() {
  
  // requires the current pin even if default
  if (!requirePin(true)) {
    return;
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }
  // accept new or pin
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
  // must be exactly six digits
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
  // reject reusing the current pin
  if (config.verifyPin(value)) {
    sendError(400, "new PIN must differ from the current PIN");
    return;
  }
  // save the new pin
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
  // skip timestamps before the clock is set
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
  out += "{\"format\":\"jukify-config\",\"version\":1,\"captured_at\":\"";
  appendIsoTime(out);
  out += "\",\"slots\":{";
  bool first = true;
  // collect slots with data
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
  out += ",\"led_count\":";
  out += static_cast<unsigned>(cfg.led_count);
  out += ",\"led_progress_bar\":";
  out += boolJson(cfg.led_progress_bar);
  out += ",\"stored_volume\":";
  out += String(cfg.storedVolumeLevel(), 2);
  out += ",\"shuffle\":";
  out += boolJson(cfg.shuffle);
  out += ",\"repeat\":";
  out += static_cast<unsigned>(cfg.repeat);
  out += ",\"web_pin_enabled\":";
  out += boolJson(cfg.web_pin_enabled);
  out += ',';
  appendLedPaletteObject(out, cfg.led_palette);
  out += "}}";
  return out;
}

void handleConfigExport() {
  if (!requirePin()) {
    return;
  }
  // do not build the multi-kilobyte export String under memory pressure
  if (MemoryGuard::low()) {
    sendError(503, "low memory; retry");
    return;
  }
  String body = buildConfigDocument();
  server.sendHeader("Content-Disposition",
                    "attachment; filename=jukify-config.json");
  sendJson(200, body);
}

struct ImportReject {
  // one rejected import field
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
  // accept numeric keys in range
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
  // start from an empty slot table
  out.assign(SlotStore::kCount, SlotRecord());
  if (node == nullptr || !node->isObject()) {
    addImportReject(rejects, "slots", "-", "-", "",
                    "slots must be an object");
    return;
  }
  // read each slot key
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

    // copy the rfid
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

  // reject duplicate rfids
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

    // account field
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

    // label field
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

    // accounts are required for labels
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

    // optional alias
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

    // last seen day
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
  // render rejected import fields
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
  if (playback.locked()) {
    sendError(423, "locked: resolve the tag conflict");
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

  // accept known formats
  const JsonValue* format = root->get("format");
  
  
  if (format == nullptr || !format->isString() ||
      (format->text != "jukify-config" &&
       format->text != "jukeslot-config")) {
    addImportReject(rejects, "document", "-", "format",
                    format != nullptr && format->isString() ? format->text : "",
                    "format must be jukify-config");
  }
  // only version 1 is supported
  const JsonValue* version = root->get("version");
  long version_value = 0;
  if (!parseJsonIntegerField(version, 1, 1, version_value)) {
    addImportReject(rejects, "document", "-", "version", "",
                    "version must be 1");
  }

  // stage each table from the document
  std::vector<SlotRecord> next_slots;
  std::vector<UserRecord> next_users;
  std::vector<DeviceRecord> next_devices;
  importSlots(root->get("slots"), next_slots, rejects);
  importUsers(root->get("users"), next_users, rejects);
  importDevices(root->get("devices"), next_devices, rejects);

  // optional settings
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

  // reject the whole document on any error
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
  // imported users start with no per-slot spotify tokens; force a re-read
  // before the selection-change path resolves the new target's token
  playback.pokeUserToken();
  if (has_settings && !applySettingsValues(settings)) {
    sendError(500, "failed to apply imported settings");
    return;
  }
  registries.healUserSelection("import");
  registries.healDeviceSelection("import");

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
  // ota shares the web pin gate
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
  // clear upload bookkeeping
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



void handleOtaRaw() {
  // firmware arrives as a raw body
  const String content_type = server.header("Content-Type");
  if (content_type.startsWith("multipart/")) {
    ota_multipart = true;
    return;
  }
  if (ota_multipart) {
    return;
  }

  
  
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
      // prepare the update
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
      // stream each chunk to flash
      if (ota_state != OtaState::Active) {
        return;
      }
      size_t written = Update.write(raw.buf, raw.currentSize);
      // abort on a short write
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
      // verify the received total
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
      // client went away mid-upload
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
    // success triggers a reboot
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
    // report stored failures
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

  
  
  resetOtaState();
  // no body: fall back to the pin gate
  if (!requirePin()) {
    return;
  }
  sendError(400,
            "firmware body required (send Content-Type: application/octet-stream)");
}



bool clientAcceptsGzip() {
  // honor gzip unless the client refuses it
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
  
  
  
  
  // prefer the gzip build when allowed
  const bool gzip = clientAcceptsGzip() && kSpaPageGzLen > 0;
  const char* body = gzip ? reinterpret_cast<const char*>(kSpaPageGz)
                          : kSpaPage;
  const size_t total = gzip ? kSpaPageGzLen : kSpaPageLen;
  // cache headers and encoding
  server.sendHeader("Cache-Control", "no-store");
  server.sendHeader("X-Content-Type-Options", "nosniff");
  server.sendHeader("Vary", "Accept-Encoding");
  if (gzip) {
    server.sendHeader("Content-Encoding", "gzip");
  }
  server.setContentLength(total);
  server.send(200, "text/html", "");
  // a short write on the header means the connection is already gone
  if (server.clientAborted()) {
    Log.warn("HTTP", "SPA aborted while sending headers");
    return;
  }
  // stream in chunks to bound memory and check every write
  constexpr size_t kChunk = 2048;
  constexpr uint32_t kSpaDeadlineMs = 30000;
  const uint32_t started = millis();
  for (size_t offset = 0; offset < total; offset += kChunk) {
    if (server.clientAborted()) {
      Log.warn("HTTP", "SPA aborted at %u/%u bytes", static_cast<unsigned>(offset),
               static_cast<unsigned>(total));
      return;
    }
    if (millis() - started >= kSpaDeadlineMs) {
      Log.warn("HTTP", "SPA deadline exceeded at %u/%u bytes",
               static_cast<unsigned>(offset), static_cast<unsigned>(total));
      server.closeActiveClient();
      return;
    }
    size_t length = total - offset;
    if (length > kChunk) {
      length = kChunk;
    }
    server.sendContent_P(body + offset, length);
    yield();
    delay(1);
  }
  if (server.clientAborted()) {
    Log.warn("HTTP", "SPA aborted while streaming");
  }
}

void handleDebugReader() {
  // reader health snapshot
  if (!requirePin()) {
    return;
  }
  String body = "{\"enabled\":";
  body += boolJson(reader.enabled());
  body += ",\"initialized\":";
  body += boolJson(reader.initialized());
  body += ",\"polls\":";
  body += static_cast<unsigned long>(reader.polls());
  body += ",\"full_scans\":";
  body += static_cast<unsigned long>(reader.fullScans());
  body += ",\"fast_polls\":";
  body += static_cast<unsigned long>(reader.fastPolls());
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




void handleDebugReaderFail() {
  if (!requirePin()) {
    return;
  }
  // force a bounded number of poll failures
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

void handleDebugReaderStall() {
  if (!requirePin()) {
    return;
  }
  JsonDoc doc;
  String error;
  if (!readJsonObject(doc, error)) {
    sendError(400, error.c_str());
    return;
  }
  long ms = jsonLong(doc.root()->get("ms"), 10000);
  reader.debugStallPolls(static_cast<uint32_t>(ms));
  String body = "{\"ok\":true,\"stalled_ms\":";
  body += ms;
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
    playback.requestPollNow();
    sendJson(200, "{\"ok\":true,\"injected\":false}");
    return;
  }
  const JsonValue* tag = doc.root()->get("tag");
  if (tag == nullptr || !tag->isString() || tag->text.length() == 0) {
    sendError(400, "tag required (or clear=true)");
    return;
  }
  String tag2;
  // optional second tag and hold time
  const JsonValue* second = doc.root()->get("tag2");
  if (second != nullptr && second->isString()) {
    tag2 = second->text;
  }
  int hold = static_cast<int>(jsonLong(doc.root()->get("hold_ms"), 3000));
  reader.inject(tag->text, tag2, hold > 0 ? static_cast<uint32_t>(hold) : 3000);
  // an injected tag is a state change: confirm it out of cycle
  playback.requestPollNow();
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
  // install the fake provider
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
  // age the device and report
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
  // force a prune outside the daily schedule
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
  // refresh the device registry from the provider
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
  // repair the stored selections
  registries.healUserSelection("debug");
  registries.healDeviceSelection("debug");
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
  // append and report the slot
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
  // compact slot storage now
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
  // map the field name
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
  // simulate the incoming write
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
  // slot state and counters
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
  // map the field name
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

  // activate one or more display states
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

  // clear transient states
  bool flag = false;
  if (jsonBoolMember(root, "clear_states", flag) && flag) {
    display.debugClearStates();
  }

  // show a warning banner
  const JsonValue* warning = root->get("warning");
  if (warning != nullptr && warning->isNumber()) {
    bool force = false;
    jsonBoolMember(root, "force", force);
    display.showWarning(static_cast<int>(warning->number), force);
  }
  if (jsonBoolMember(root, "dismiss_warning", flag) && flag) {
    display.dismissWarning();
  }

  // show a rejection notice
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

  // menu controls
  const JsonValue* menu = root->get("menu");
  bool menu_opened = false;
  if (menu != nullptr && menu->isString()) {
    if (menu->text == "device") {
      menu_opened = display.openMenu(true);
    } else if (menu->text == "close") {
      display.closeMenu();
    } else {
      sendError(400, "menu must be device or close");
      return;
    }
  }
  // scroll and commit
  long scroll = jsonLong(root->get("scroll"), 0);
  if (scroll != 0) {
    display.scrollMenu(scroll > 0 ? 1 : -1);
  }
  if (jsonBoolMember(root, "commit", flag) && flag) {
    if (playback.locked()) {
      sendError(423, "locked: resolve the tag conflict");
      return;
    }
    const bool device_menu = display.menuIsDevice();
    if (display.commitMenu()) {
      // a debug commit must follow the same selection route as the buttons
      if (device_menu) {
        playback.ensureSelectedDevicePlaying();
      } else {
        playback.ensureSelectedUserPlaying();
      }
    }
  }

  const JsonValue* brightness = root->get("brightness_ms");
  if (brightness != nullptr && brightness->isNumber()) {
    display.showBrightness(
        static_cast<uint32_t>(brightness->number > 0 ? brightness->number : 0));
  }
  if (jsonBoolMember(root, "volume_ramp", flag)) {
    display.setVolumeRampActive(flag);
  }
  // show the splash
  const JsonValue* splash = root->get("splash_ms");
  if (splash != nullptr && splash->isNumber()) {
    display.showSplash(
        static_cast<uint32_t>(splash->number > 0 ? splash->number : 0));
  }

  // connection and spotify state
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
  // backdate a spotify failure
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
  // resume and playback context
  const JsonValue* resume = root->get("resume_context");
  if (resume != nullptr && resume->isString()) {
    display.setResumeContext(resume->text);
  }
  const JsonValue* playback = root->get("playback_state");
  if (playback != nullptr && playback->isString()) {
    display.setPlaybackState(playback->text);
  }

  // tag mode and overrides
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
  // set cartridge presence and state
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
  // timing options
  const JsonValue* press_node = root->get("press_ms");
  const bool has_press = press_node != nullptr && press_node->isNumber();
  const long press_ms = jsonLong(press_node, 0);
  const int repeat = static_cast<int>(jsonLong(root->get("repeat"), 1));
  const long gap_ms = jsonLong(root->get("gap_ms"), 0);
  String message;
  // inject and report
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

  // fire one-shot feedback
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

  // optimistic playback feedback
  const JsonValue* optimistic = root->get("optimistic");
  if (optimistic != nullptr) {
    if (optimistic->type == JsonValue::kBool) {
      if (optimistic->boolean) {
        const JsonValue* family_node = root->get("family");
        bool family_ok = false;
        const long family = jsonLong(family_node, 0, &family_ok);
        if (family_node != nullptr) {
          if (!family_ok || family < 1 || family > 3) {
            sendError(400, "family must be 1-3 (idle, normal, random)");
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

  // set the playback state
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
    if (!mode_ok || mode < 0 || mode > 1) {
      sendError(400, "play_mode must be 0 or 1");
      return;
    }
    if (playback.locked()) {
      sendError(423, "locked: resolve the tag conflict");
      return;
    }
    // share the optimistic play-mode path used by the Random button and web
    String mode_message;
    playback.setPlayModeNow(static_cast<uint8_t>(mode), mode_message);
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
    // network page served before the spa loads
    "<!doctype html><html><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>Jukify network</title><style>"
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
    "</style></head><body><h1>Jukify network</h1>"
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
    "if(!pin)return;headers={'X-Jukify-Pin':pin};}}catch(e){}"
    "try{const r=await fetch('/api/factory-reset',{method:'POST',headers});"
    "show(await r.json());}catch(e){$('msg').textContent="
    "'reset requested; the device is rebooting ('+e+')';}});"
    "refresh();setInterval(refresh,3000);"
    "</script></body></html>";

String networksJson(const std::vector<NetworkService::ScanEntry>& entries) {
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
  return body;
}

void handleNetworkScan() {
  // the web task must not drive the radio directly. Hand the scan to the main
  // loop and wait for its bounded result.
  if (net_scan_done == nullptr) {
    sendError(503, "wifi scan unavailable");
    return;
  }
  while (xSemaphoreTake(net_scan_done, 0) == pdTRUE) {
  }
  net_scan_pending = true;
  if (xSemaphoreTake(net_scan_done, pdMS_TO_TICKS(20000)) != pdTRUE) {
    sendError(504, "wifi scan timed out");
    return;
  }
  if (!net_scan_ok) {
    sendError(503, net_scan_error.c_str());
    return;
  }
  sendJson(200, net_scan_json);
}

void handleNetworkPage() {
  server.send(200, "text/html", kNetworkPage);
}

void checkFactoryResetHold() {
  pinMode(kRandomPin, INPUT_PULLUP);
  // sample the boot button
  delay(20);
  int level = digitalRead(kRandomPin);
  Log.info("BTN", "Random GPIO3 level at boot %d (idle high; nothing holding it)",
           level);
  // nothing is holding the button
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
  // clear everything and reboot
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



void httpWatchdog() {
  // close the real member socket, not a by-value copy: WiFiClient copies share
  // the handle, so stopping a copy leaves the connection open
  const uint32_t now = millis();
  if (!server.activeClientConnected()) {
    http_client_tracked = false;
    return;
  }
  if (!http_client_tracked) {
    http_client_tracked = true;
    http_client_last_data_ms = now;
  }
  // traffic resets the idle timer
  if (server.activeClientAvailable() > 0) {
    http_client_last_data_ms = now;
    return;
  }
  // never cut off an active upload
  if (ota_state == OtaState::Active) {
    http_client_last_data_ms = now;
    return;
  }
  // a write already hit its deadline, make sure the socket is gone
  if (server.clientAborted()) {
    Log.warn("HTTP", "closing aborted client");
    server.closeActiveClient();
    ++http_idle_kills;
    http_client_tracked = false;
    return;
  }
  // drop the client after the idle window
  if (now - http_client_last_data_ms >= kHttpIdleClientMs) {
    Log.warn("HTTP", "closing idle/half-open client after %lu ms",
             static_cast<unsigned long>(now - http_client_last_data_ms));
    server.closeActiveClient();
    ++http_idle_kills;
    http_client_tracked = false;
  }
}

// supervisor state: service liveness and the rate limit on recovery
constexpr uint32_t kReaderPublishStallMs = 10000;
constexpr uint32_t kReaderTaskStallMs = 10000;
constexpr uint32_t kSupervisorCooldownMs = 60000;
constexpr uint32_t kSupervisorMaxAttempts = 3;
constexpr uint32_t kOtaHealthStableMs = 8000;

uint32_t supervisor_reader_polls = 0;
uint32_t supervisor_reader_poll_ms = 0;
uint32_t supervisor_reader_loops = 0;
uint32_t supervisor_reader_loop_ms = 0;
uint32_t supervisor_last_action_ms = 0;

void restartReaderTask(const char* reason) {
  if (reader_task == nullptr) {
    return;
  }
  Log.error("SUP", "reader task stopped advancing (%s); recreating task",
            reason != nullptr ? reason : "stalled");
  reader.requestRecovery(reason);
  vTaskDelete(reader_task);
  reader_task = nullptr;
  if (xTaskCreate(readerTaskThunk, "reader", kReaderTaskStack, nullptr,
                  kReaderTaskPriority, &reader_task) != pdPASS) {
    reader_task = nullptr;
    Log.error("SUP", "cannot recreate the reader task");
  }
}

void supervisorLoop() {
  if (BootGuard::safeMode()) {
    return;
  }
  const uint32_t now = millis();

  // the reader task must advance its loop counter
  if (reader_task != nullptr) {
    const uint32_t loops = reader_task_loops;
    if (loops != supervisor_reader_loops) {
      supervisor_reader_loops = loops;
      supervisor_reader_loop_ms = now;
    } else if (now - supervisor_reader_loop_ms >= kReaderTaskStallMs) {
      if (supervisor_last_action_ms != 0 &&
          now - supervisor_last_action_ms < kSupervisorCooldownMs) {
        return;
      }
      ++supervisor_reader_attempts;
      supervisor_last_action_ms = now;
      supervisor_reader_loop_ms = now;
      restartReaderTask("loop counter stopped");
      if (supervisor_reader_attempts >= kSupervisorMaxAttempts) {
        BootGuard::requestSafeMode("reader task recovery exhausted");
        restart_pending = true;
        restart_at_ms = now + 500;
      }
    }
  }

  // the reader task must keep publishing polls while the reader is initialized
  if (reader.initialized() && reader.enabled() && reader_task != nullptr) {
    const uint32_t polls = reader.polls();
    if (polls != supervisor_reader_polls) {
      supervisor_reader_polls = polls;
      supervisor_reader_poll_ms = now;
      supervisor_reader_attempts = 0;
    } else if (now - supervisor_reader_poll_ms >= kReaderPublishStallMs) {
      if (supervisor_last_action_ms != 0 &&
          now - supervisor_last_action_ms < kSupervisorCooldownMs) {
        return;
      }
      ++supervisor_reader_attempts;
      supervisor_last_action_ms = now;
      supervisor_reader_poll_ms = now;
      Log.error("SUP",
                "reader published no polls for %lu ms; reinitialising PN532",
                static_cast<unsigned long>(kReaderPublishStallMs));
      reader.requestRecovery("no published polls");
      if (supervisor_reader_attempts >= kSupervisorMaxAttempts) {
        BootGuard::requestSafeMode("reader publish recovery exhausted");
        restart_pending = true;
        restart_at_ms = now + 500;
      }
    }
  } else {
    supervisor_reader_polls = reader.polls();
    supervisor_reader_poll_ms = now;
    supervisor_reader_attempts = 0;
  }

  // the Spotify worker must not sit inside one job past its bound
  if (spotify.workerStalled(now)) {
    if (supervisor_last_action_ms != 0 &&
        now - supervisor_last_action_ms < kSupervisorCooldownMs) {
      return;
    }
    ++supervisor_spotify_attempts;
    supervisor_last_action_ms = now;
    Log.error("SUP", "Spotify worker stalled past 45 s; recreating worker");
    if (spotify.workerRecover("job exceeded bound")) {
      playback.workerRecovered();
    } else {
      Log.error("SUP", "Spotify worker recovery was refused");
    }
    if (supervisor_spotify_attempts >= kSupervisorMaxAttempts) {
      BootGuard::requestSafeMode("Spotify worker recovery exhausted");
      restart_pending = true;
      restart_at_ms = now + 500;
    }
  } else {
    supervisor_spotify_attempts = 0;
  }
}

// cancel the bootloader rollback only after every service has proved healthy
void maybeMarkImageValid() {
  if (ota_valid_marked || BootGuard::safeMode()) {
    return;
  }
  const bool healthy = network.connected() && network.timeSynced() &&
                       reader.initialized() && web_task != nullptr &&
                       http_requests_ok >= 5;
  if (!healthy) {
    ota_health_since_ms = 0;
    return;
  }
  const uint32_t now = millis();
  if (ota_health_since_ms == 0) {
    ota_health_since_ms = now;
    Log.info("OTA",
             "health gate open (wifi/ntp/reader/web); validating image in "
             "%lu ms",
             static_cast<unsigned long>(kOtaHealthStableMs));
    return;
  }
  if (now - ota_health_since_ms < kOtaHealthStableMs) {
    return;
  }
  // one line per validation outcome: the stable-health gate itself is already
  // logged when it opens, and the result line below carries the duration
  const esp_err_t rollback = esp_ota_mark_app_valid_cancel_rollback();
  if (rollback == ESP_OK) {
    Log.info("OTA",
             "running image marked valid after %lu ms of stable health; "
             "rollback cancelled",
             static_cast<unsigned long>(now - ota_health_since_ms));
  } else if (rollback == ESP_ERR_INVALID_STATE) {
    Log.info("OTA",
             "running image was already valid; no rollback was pending");
  } else {
    Log.warn("OTA", "rollback mark skipped: %s", esp_err_to_name(rollback));
  }
  ota_valid_marked = true;
  BootGuard::markHealthy();
}

void memoryEvictionThunk() { spotify.requestDropCaches(); }

void startNetworkServicesOnce() {
  // announce the device over mdns
  if (MDNS.begin(identity.hostname())) {
    MDNS.addService("http", "tcp", 80);
    Log.info("MDNS", "http://%s.local/", identity.hostname());
  } else {
    Log.warn("MDNS", "mDNS start failed for %s.local", identity.hostname());
  }

  // start the arduino ota listener
  ArduinoOTA.setHostname(identity.hostname());
  ArduinoOTA.setPassword(OTA_PASSWORD);
  ArduinoOTA.setPort(3232);
  
  ArduinoOTA.setTimeout(10000);
  // log ota progress and errors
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

}  

void setup() {
  // raise the main task priority and bring up logging
  stateLockBegin();
  
  
  vTaskPrioritySet(nullptr, kMainTaskPriority);
  Log.begin(115200);
  delay(10);

  // bind the static TLS arena before any TLS client can be used. Every
  // mbedTLS allocation now comes from this fixed block, so a fragmented heap
  // cannot block a Spotify handshake.
  TlsArena::begin(Log);

  // the state lock guards cross-task access
  if (!stateLockReady()) {
    Log.error("SYS", "shared-state mutex unavailable; cross-task state is unsafe");
  }

  // the web task waits on this while the main loop performs a wifi scan
  net_scan_done = xSemaphoreCreateBinary();
  if (net_scan_done == nullptr) {
    Log.error("NET", "cannot allocate scan completion semaphore");
  }

  Log.info("BOOT", "Jukify firmware %s", JUKIFY_VERSION);

  // NVS diagnostics, persisted reset reason/crash window and heap floor
  NvsGuard::begin(Log);
  BootGuard::begin(Log);
  MemoryGuard::begin(Log);
  CrashBreadcrumb::begin(Log);
#ifdef CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
  Log.info("OTA", "bootloader rollback support enabled");
#else
  Log.warn("OTA", "bootloader rollback support NOT enabled");
#endif
  {
    const esp_partition_t* running = esp_ota_get_running_partition();
    esp_ota_img_states_t image_state = ESP_OTA_IMG_UNDEFINED;
    if (running != nullptr &&
        esp_ota_get_state_partition(running, &image_state) == ESP_OK) {
      Log.info("OTA", "running image '%s' state=%d", running->label,
               static_cast<int>(image_state));
    }
  }

  // subscribe the main loop task to the ESP task watchdog. The timeout is
  // measured from the worst observed loop duration. The panic handler prints
  // the offending task and backtrace before the reset.
  const esp_err_t wdt_init = esp_task_wdt_init(kTaskWatchdogSeconds, true);
  const esp_err_t wdt_add = esp_task_wdt_add(nullptr);
  Log.info("WDT", "task watchdog %lu s init=%s main=%s",
           static_cast<unsigned long>(kTaskWatchdogSeconds),
           esp_err_to_name(wdt_init), esp_err_to_name(wdt_add));

  const bool safe_mode = BootGuard::safeMode();
  if (safe_mode) {
    Log.error("SAFE",
              "SAFE MODE boot: Wi-Fi and web UI only; reader, Spotify, MQTT, "
              "buttons and LED are not started");
  }

  identity.begin(Log);

  if (!config.begin()) {
    Log.error("NVS", "ConfigStore failed to initialise");
  }

  Counters.begin(Log);

  checkFactoryResetHold();

  
  
  // mount the filesystem, formatting once if needed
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

  
  
  // bring up the stores and the reader
  slots.begin(Log, notifications);
  selections.begin(Log);
  registries.begin(Log, notifications, selections);
  if (!safe_mode) {
    reader.begin(&slots);
    reader.setSightingCallback(tagSightedThunk, &tag_service);
    tag_service.begin(Log, reader, slots, notifications);
  } else {
    Log.warn("SAFE", "reader hardware init skipped");
  }

  
  
  display.begin(Log, identity, config, network, slots, registries, selections,
                reader, tag_service, AP_PASSWORD);

  
  
  led.begin(Log, config);

  
  
  
  // start spotify and playback
  spotify.begin(Log);
  MemoryGuard::registerEviction(memoryEvictionThunk, nullptr);
  playback.begin(Log, notifications, config, registries, selections, slots,
                 display, led, spotify);
  registries.setProvider(&playback);

  
  
  buttons.begin(Log, config, display, registries, notifications, playback);
  buttons.setLedService(&led);
  playback.setButtonService(&buttons);
  tag_service.setLedService(&led);

  
  
  
  tag_handler.begin(Log, reader, slots, registries, selections, playback, config,
                    notifications, display, led);
  buttons.setPlayStopHandler(&tag_handler);

  
  
  // start the reader and led tasks; safe mode runs none of them
  if (!safe_mode) {
    if (xTaskCreate(readerTaskThunk, "reader", kReaderTaskStack, nullptr,
                    kReaderTaskPriority, &reader_task) != pdPASS) {
      reader_task = nullptr;
      Log.error("SYS", "cannot start the reader/tag task");
    }
    if (xTaskCreate(ledTaskThunk, "led", kLedTaskStack, nullptr,
                    kLedTaskPriority, &led_task) != pdPASS) {
      led_task = nullptr;
      Log.error("SYS", "cannot start the LED task");
    }
  } else {
    Log.warn("SAFE", "reader and LED tasks skipped");
  }

  
  
  // start mqtt and wifi
  mqtt.begin(Log, config, network, identity, notifications, reader, slots,
             registries, selections, playback, tag_handler, led, spotify);
  spotify.setMemoryReleaseHook(mqttMemoryReleaseThunk, &mqtt);

  network.begin(WIFI_SSID, WIFI_PASSWORD, AP_PASSWORD);

  // page and version routes
  server.on("/", HTTP_GET, handleSpa);
  server.on("/index.html", HTTP_GET, handleSpa);
  server.on("/network", HTTP_GET, handleNetworkPage);
  server.on("/api/version", HTTP_GET, handleVersion);
  
  
  // pin gate routes
  server.on("/api/pin/status", HTTP_GET, handlePinStatus);
  server.on("/api/pin/verify", HTTP_POST, handlePinVerify);
  server.on("/api/pin", HTTP_PUT, handlePinPut);
  // status, data and config routes
  server.on("/api/status", HTTP_GET, handleStatus);
  server.on("/api/notifications", HTTP_GET, handleNotifications);
  server.on("/api/notifications/catalogue", HTTP_GET,
            handleNotificationsCatalogue);
  server.on("/api/config/export", HTTP_GET, handleConfigExport);
  server.on("/api/config/import", HTTP_POST, handleConfigImport);
  
  
  // firmware upload route
  server.on("/api/ota", HTTP_POST, handleOta, handleOtaRaw);
  // network settings routes
  server.on("/api/network", HTTP_GET, handleNetworkGet);
  server.on("/api/network", HTTP_PUT, handleNetworkPut);
  server.on("/api/network/scan", HTTP_GET, handleNetworkScan);
  server.on("/api/network/portal", HTTP_POST, handleNetworkPortal);
  server.on("/api/network/portal/close", HTTP_POST, handleNetworkPortalClose);
  server.on("/api/network/factory-reset", HTTP_POST,
            handleNetworkFactoryReset);
  
  // reset, mqtt and log routes
  server.on("/api/factory-reset", HTTP_POST, handleFactoryReset);
  server.on("/api/mqtt", HTTP_GET, handleMqttGet);
  server.on("/api/mqtt", HTTP_PUT, handleMqttPut);
  server.on("/api/log", HTTP_GET, handleLog);
  // slot routes
  server.on("/api/slots", HTTP_GET, handleSlotsGet);
  server.on("/api/slots", HTTP_PUT, handleSlotsPut);
  server.on("/api/slots/remove", HTTP_POST, handleSlotRemove);
  server.on("/api/slots/move", HTTP_POST, handleSlotMove);
  // user routes
  server.on("/api/users", HTTP_GET, handleUsersGet);
  server.on("/api/users", HTTP_PUT, handleUsersPut);
  server.on("/api/users/remove", HTTP_POST, handleUserRemove);
  // device routes
  server.on("/api/devices", HTTP_GET, handleDevicesGet);
  server.on("/api/devices", HTTP_PUT, handleDevicesPut);
  server.on("/api/devices/remove", HTTP_POST, handleDeviceRemove);
  server.on("/api/devices/refresh", HTTP_POST, handleDevicesRefresh);
  // spotify routes
  server.on("/api/spotify", HTTP_GET, handleSpotifyGet);
  server.on("/api/spotify", HTTP_PUT, handleSpotifyPut);
  server.on("/api/spotify/test", HTTP_POST, handleSpotifyTest);
  server.on("/api/spotify/login", HTTP_GET, handleSpotifyLogin);
  server.on("/api/spotify/callback", HTTP_GET, handleSpotifyCallback);
  // playback and settings routes
  server.on("/api/debug/playback", HTTP_GET, handleDebugPlaybackGet);
  server.on("/api/debug/playback", HTTP_POST, handleDebugPlaybackPost);
  server.on("/api/settings", HTTP_GET, handleSettingsGet);
  server.on("/api/settings", HTTP_PUT, handleSettingsPut);
  
  
  // reader debug routes
  server.on("/api/debug/reader", HTTP_GET, handleDebugReader);
  server.on("/api/debug/reader/stop", HTTP_POST, handleDebugReaderStop);
  server.on("/api/debug/reader/start", HTTP_POST, handleDebugReaderStart);
  server.on("/api/debug/reader/inject", HTTP_POST, handleDebugReaderInject);
  server.on("/api/debug/reader/fail", HTTP_POST, handleDebugReaderFail);
  server.on("/api/debug/reader/stall", HTTP_POST, handleDebugReaderStall);
  // notification and tag debug routes
  server.on("/api/debug/notifications", HTTP_GET, handleDebugNotifications);
  server.on("/api/debug/notification", HTTP_POST, handleDebugNotification);
  server.on("/api/debug/tags", HTTP_GET, handleDebugTagsGet);
  server.on("/api/debug/tags", HTTP_POST, handleDebugTagsPost);
  // device registry debug routes
  server.on("/api/debug/devices/provider", HTTP_POST, handleDebugProvider);
  server.on("/api/debug/devices/age", HTTP_POST, handleDebugAgeDevice);
  server.on("/api/debug/registry/prune", HTTP_POST, handleDebugPrune);
  server.on("/api/debug/registry/prune-hour", HTTP_POST, handleDebugPruneHour);
  server.on("/api/debug/registry/refresh", HTTP_POST, handleDebugRefresh);
  server.on("/api/debug/registry/heal", HTTP_POST, handleDebugHeal);
  server.on("/api/debug/users/append", HTTP_POST, handleDebugAppendUser);
  // slot debug routes
  server.on("/api/debug/slots", HTTP_GET, handleDebugSlots);
  server.on("/api/debug/slots/repack", HTTP_POST, handleDebugRepack);
  server.on("/api/debug/slots/write", HTTP_POST, handleDebugSlotWrite);
  server.on("/api/debug/slots/raw", HTTP_POST, handleDebugRawSlot);
  // nvs probe routes
  server.on("/api/debug/nvs", HTTP_GET, handleNvsGet);  server.on("/api/debug/nvs", HTTP_POST, handleNvsPost);
  server.on("/api/debug/nvs/fail", HTTP_POST, handleNvsFail);
  server.on("/api/debug/nvs/torn", HTTP_POST, handleNvsTorn);
  server.on("/api/debug/nvs/journal/clear", HTTP_POST, handleNvsClearJournal);
  server.on("/api/debug/nvs/corrupt", HTTP_POST, handleNvsCorrupt);
  server.on("/api/debug/nvs/schema", HTTP_POST, handleNvsSchema);
  server.on("/api/debug/log/pressure", HTTP_POST, handleDebugLogPressure);
  server.on("/api/debug/memory", HTTP_GET, handleDebugMemoryGet);
  server.on("/api/log/mask", HTTP_POST, handleLogMask);
  
  
  server.on("/api/debug/network/link", HTTP_POST, handleDebugNetworkLink);
  
  
  // peripheral debug routes
  server.on("/api/debug/display", HTTP_GET, handleDebugDisplayGet);
  server.on("/api/debug/display", HTTP_POST, handleDebugDisplayPost);
  
  server.on("/api/debug/buttons", HTTP_GET, handleDebugButtonsGet);
  server.on("/api/debug/buttons", HTTP_POST, handleDebugButtonsPost);
  
  
  server.on("/api/debug/led", HTTP_GET, handleDebugLedGet);
  server.on("/api/debug/led", HTTP_POST, handleDebugLedPost);
  server.on("/api/restart", HTTP_POST, handleRestart);
  server.on("/api/debug/boot/safe-mode", HTTP_POST, handleDebugSafeMode);
  server.on("/api/debug/wdt/stall", HTTP_POST, handleDebugWdtStall);
  server.onNotFound(handleNotFound);
  
  // headers the pin gate and gzip need
  const char* header_keys[] = {"X-Jukify-Pin", "X-Jukeslot-Pin",
                               "Content-Type", "Accept-Encoding"};
  server.collectHeaders(header_keys, 4);
  server.begin();

  
  
  // start the web task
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
  const uint32_t loop_started = millis();
  esp_task_wdt_reset();
  // fault test: hold the main loop past the watchdog budget without a reset
  if (debug_main_stall_until_ms != 0 &&
      static_cast<int32_t>(millis() - debug_main_stall_until_ms) < 0) {
    while (static_cast<int32_t>(millis() - debug_main_stall_until_ms) < 0) {
      delay(1);
    }
    debug_main_stall_until_ms = 0;
  }
  const bool safe_mode = BootGuard::safeMode();

  // queued provisioning AP changes run only here, never on the web task
  if (portal_close_pending) {
    portal_close_pending = false;
    network.closePortal();
  }
  if (portal_open_pending) {
    portal_open_pending = false;
    network.openPortal(true);
    if (!network.portalOpen()) {
      Log.warn("NET", "portal request did not start the AP, will retry");
    }
  }

  // run the network state machine
  network.loop();

  // a web request is waiting for this scan to finish
  if (net_scan_pending) {
    net_scan_pending = false;
    std::vector<NetworkService::ScanEntry> entries;
    String error;
    net_scan_ok = network.scanNetworks(entries, error);
    net_scan_error = error;
    if (net_scan_ok) {
      net_scan_json = networksJson(entries);
    }
    if (net_scan_done != nullptr) {
      xSemaphoreGive(net_scan_done);
    }
  }

  if (!safe_mode) {
    // gate spotify on a wall clock and apply finished logins
    spotify.setTimeSynced(network.timeSynced());
    processSpotifyAuthorization();

    // slot maintenance
    slots.loop();

    // playback, registries and input
    playback.loop();
    registries.loop();
    buttons.loop();
    Counters.loop();
    if (spotify_login_pending && spotify_login_started_ms != 0 &&
        millis() - spotify_login_started_ms > 300000UL) {
      display.setCommandStatus("");
      spotify_login_started_ms = 0;
    }
    display.loop();

    // run the mqtt bridge
    mqtt.loop();

    // service liveness recovery and the OTA rollback gate
    supervisorLoop();
    maybeMarkImageValid();
  }

  if (!services_started && network.connected()) {
    startNetworkServicesOnce();
  }

  // service arduino ota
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
      
      
      
      network.factoryReset();
    } else {
      network.applyStoredConfig();
    }
  }

  // a controlled restart requested by the Spotify worker after a TLS
  // allocation failure that survived the release-and-retry recovery
  if (spotify.takeRestartRequest()) {
    Log.error("SPOT", "rebooting to clear TLS allocation fragmentation");
    restart_pending = true;
    restart_at_ms = millis() + 1500;
  }

  // reboot when requested
  if (restart_pending && static_cast<int32_t>(millis() - restart_at_ms) >= 0) {
    Log.warn("SYS", "restart requested, rebooting");
    delay(10);
    ESP.restart();
  }

  
  
  // service the heap floor every second
  MemoryGuard::loop();

  // warn once per task when its stack high-water passes the worst-case budget
  {
    static uint32_t last_stack_check = 0;
    static bool warned_reader = false, warned_web = false, warned_led = false,
                warned_spotify = false, warned_main = false;
    const uint32_t stack_now = millis();
    if (stack_now - last_stack_check >= 1000UL) {
      last_stack_check = stack_now;
      struct Entry {
        const char* name;
        unsigned free_bytes;
        unsigned size;
        unsigned worst;
        bool* warned;
      };
      Entry entries[] = {
          {"reader", reader_task ? uxTaskGetStackHighWaterMark(reader_task) : 0,
           kReaderTaskStack, 4096, &warned_reader},
          {"web", web_task ? uxTaskGetStackHighWaterMark(web_task) : 0,
           kWebTaskStack, 10240, &warned_web},
          {"led", led_task ? uxTaskGetStackHighWaterMark(led_task) : 0,
           kLedTaskStack, 3072, &warned_led},
          {"spotify", spotify.workerStackFree(), spotify.workerStackSize(),
           12288, &warned_spotify},
          {"main", uxTaskGetStackHighWaterMark(nullptr),
           CONFIG_ARDUINO_LOOP_STACK_SIZE, 6144, &warned_main},
      };
      for (Entry& entry : entries) {
        const unsigned margin =
            entry.size > entry.worst ? entry.size - entry.worst : 0;
        if (!*entry.warned && entry.free_bytes < margin) {
          *entry.warned = true;
          Log.warn("STACK",
                   "%s below worst case: free=%u worst=%u size=%u",
                   entry.name, entry.free_bytes, entry.worst, entry.size);
        }
      }
    }
  }

  // record the loop duration for the watchdog budget
  const uint32_t loop_elapsed = millis() - loop_started;
  main_loop_last_ms = loop_elapsed;
  if (loop_elapsed > main_loop_max_ms) {
    main_loop_max_ms = loop_elapsed;
  }
  esp_task_wdt_reset();

  // keep the main loop responsive
  delay(2);
}

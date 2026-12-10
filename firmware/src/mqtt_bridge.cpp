#include "mqtt_bridge.h"

#include <new>
#include <string.h>
#include <vector>

#include "config_store.h"
#include "crash_breadcrumb.h"
#include "identity.h"
#include "json_util.h"
#include "led.h"
#include "log.h"
#include "memory_guard.h"
#include "network.h"
#include "notification.h"
#include "playback.h"
#include "reader.h"
#include "registries.h"
#include "selections.h"
#include "slots.h"
#include "spotify.h"
#include "tag_handler.h"
#include "version.h"

namespace {

// shared bridge for the client callback
MqttBridge* g_bridge = nullptr;

// connection state names
const char* kStateNames[] = {"disabled", "waiting-wifi", "connecting",
                             "connected", "backoff"};

// map a state ordinal to its name
const char* stateNameFor(uint8_t index) {
  if (index >= sizeof(kStateNames) / sizeof(kStateNames[0])) {
    return "unknown";
  }
  return kStateNames[index];
}

// escape a value for json output
void appendEscaped(String& out, const String& value) {
  for (size_t i = 0; i < value.length(); ++i) {
    char c = value[i];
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
        if (static_cast<unsigned char>(c) < 0x20) {
          char esc[7];
          snprintf(esc, sizeof(esc), "\\u%04x",
                   static_cast<unsigned char>(c));
          out += esc;
        } else {
          out += c;
        }
        break;
    }
  }
}

String trimmed(const String& value) {
  String out = value;
  out.trim();
  return out;
}

}

void MqttBridge::begin(LogService& log, ConfigStore& config,
                       NetworkService& network, Identity& identity,
                       NotificationService& notifications, ReaderService& reader,
                       SlotStore& slots, Registries& registries,
                       SelectionStore& selections, PlaybackController& playback,
                       TagHandler& tag_handler, LedService& led,
                       SpotifyClient& spotify) {
  log_ = &log;
  config_ = &config;
  network_ = &network;
  identity_ = &identity;
  notifications_ = &notifications;
  reader_ = &reader;
  slots_ = &slots;
  registries_ = &registries;
  selections_ = &selections;
  playback_ = &playback;
  tag_handler_ = &tag_handler;
  led_ = &led;
  spotify_ = &spotify;

  // the resolver is shared between the bridge and the Spotify worker
  dnsLockBegin();

  // bridge state is read by the web task, so guard the snapshot
  lock_ = xSemaphoreCreateRecursiveMutex();
  if (lock_ == nullptr) {
    log.error("MQTT", "cannot allocate bridge mutex");
  }
  release_sem_ = xSemaphoreCreateBinary();
  if (release_sem_ == nullptr) {
    log.error("MQTT", "cannot allocate memory-release semaphore");
  }

  g_bridge = this;
  cfg_ = config_->mqtt();
  last_config_rev_seen_ = config_->revision();
  cfg_dirty_ = false;

  snapshotBaselines();
  setState(cfg_.enabled ? State::WaitingWifi : State::Disabled);
  refreshSnapshot();

  // the publish buffer is allocated lazily, so a disabled bridge costs no
  // heap and cannot starve a TLS handshake
  log.info("MQTT",
           "bridge %s (host='%s' port=%u discovery=%d, buffer=0 heap=%lu)",
           cfg_.enabled ? "enabled" : "disabled by default", cfg_.host,
           static_cast<unsigned>(cfg_.port), cfg_.discovery ? 1 : 0,
           static_cast<unsigned long>(ESP.getFreeHeap()));
  begun_ = true;

  if (cfg_.enabled) {
    ensureTask();
  }
}

void MqttBridge::lock() {
  if (lock_ != nullptr) {
    xSemaphoreTakeRecursive(lock_, portMAX_DELAY);
  }
}

void MqttBridge::unlock() {
  if (lock_ != nullptr) {
    xSemaphoreGiveRecursive(lock_);
  }
}

bool MqttBridge::ensureTask() {
  if (task_ != nullptr) {
    return true;
  }
  const uint32_t before = ESP.getFreeHeap();
  if (xTaskCreate(taskThunk, "mqtt", kTaskStack, this, kTaskPriority, &task_) !=
      pdPASS) {
    task_ = nullptr;
    log_->error("MQTT", "cannot start the mqtt worker task");
    return false;
  }
  log_->info("MQTT", "worker task started (stack %u, heap %lu -> %lu)",
             static_cast<unsigned>(kTaskStack),
             static_cast<unsigned long>(before),
             static_cast<unsigned long>(ESP.getFreeHeap()));
  return true;
}

void MqttBridge::taskThunk(void* argument) {
  static_cast<MqttBridge*>(argument)->taskLoop();
}

void MqttBridge::taskLoop() {
  for (;;) {
    if (!begun_) {
      vTaskDelay(pdMS_TO_TICKS(250));
      continue;
    }

    // Spotify asked for the publish buffer back for a TLS handshake
    if (release_requested_) {
      release_requested_ = false;
      if (client_ != nullptr) {
        if (client_->connected()) {
          client_->disconnect();
        }
        releaseClient();
      }
      if (release_sem_ != nullptr) {
        xSemaphoreGive(release_sem_);
      }
      // no reallocation while the Spotify worker is busy or the heap is low;
      // ensureClient below applies that gate
    }

    const uint32_t revision = config_->revision();
    if (cfg_dirty_ || revision != last_config_rev_seen_) {
      cfg_dirty_ = false;
      last_config_rev_seen_ = revision;
      const MqttConfig cfg = config_->mqtt();
      applyConfig(cfg);
    }

    if (!cfg_.enabled) {
      vTaskDelay(pdMS_TO_TICKS(250));
      continue;
    }

    // low heap: release the client and publish buffer instead of holding them
    if (client_ != nullptr && (MemoryGuard::low() || !canPublishNow())) {
      if (client_->connected()) {
        client_->disconnect();
      }
      releaseClient();
      log_->warn("MQTT",
                 "low heap: publish buffer released (free=%lu largest=%lu)",
                 static_cast<unsigned long>(ESP.getFreeHeap()),
                 static_cast<unsigned long>(ESP.getMaxAllocHeap()));
      refreshSnapshot();
      vTaskDelay(pdMS_TO_TICKS(250));
      continue;
    }

    // wait for the station link without touching the socket
    if (!network_->connected()) {
      if (client_ != nullptr && client_->connected()) {
        client_->disconnect();
      }
      broker_ip_valid_ = false;
      retry_ms_ = 0;
      backoff_ms_ = kMinBackoffMs;
      setState(State::WaitingWifi);
      refreshSnapshot();
      vTaskDelay(pdMS_TO_TICKS(250));
      continue;
    }

    // allocate the publish buffer only when mqtt will really be used, and
    // never while a Spotify TLS request or the heap floor is active
    if (client_ == nullptr &&
        (!canPublishNow() ||
         (spotify_ != nullptr && spotify_->busy()))) {
      refreshSnapshot();
      vTaskDelay(pdMS_TO_TICKS(250));
      continue;
    }
    if (!ensureClient()) {
      refreshSnapshot();
      vTaskDelay(backoff_ms_);
      continue;
    }

    if (!client_->connected()) {
      const uint32_t now = millis();
      if (static_cast<int32_t>(now - retry_ms_) < 0) {
        refreshSnapshot();
        vTaskDelay(pdMS_TO_TICKS(50));
        continue;
      }
      attemptConnect(cfg_);
      refreshSnapshot();
      continue;
    }

    setState(State::Connected);
    client_->loop();

    const uint32_t now = millis();
    if (static_cast<int32_t>(now - last_check_ms_) >=
        static_cast<int32_t>(kChangeCheckMs)) {
      last_check_ms_ = now;
      checkChanges();
    }

    // a failed subscription is retried with backoff
    if (!subscriptions_ok_ &&
        static_cast<int32_t>(now - next_subscribe_ms_) >= 0) {
      subscribeCommands();
    }

    if (static_cast<int32_t>(now - next_publish_ms_) >= 0) {
      flushChanges();
    }

    refreshSnapshot();
    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

void MqttBridge::loop() {
  // All socket, DNS and publish work runs in the bridge task. Nothing may
  // block here, so this entry point is deliberately inert.
}

const char* MqttBridge::stateName() const {
  State state = state_;
  if (lock_ != nullptr) {
    xSemaphoreTakeRecursive(lock_, portMAX_DELAY);
    state = state_;
    xSemaphoreGiveRecursive(lock_);
  }
  return stateNameFor(static_cast<uint8_t>(state));
}

String MqttBridge::topicId() const {
  return String(identity_->suffixLower());
}

String MqttBridge::topic(const char* suffix) const {
  // build a full topic path
  String out = "vulpdex/";
  out += topicId();
  out += '/';
  out += suffix;
  return out;
}

String MqttBridge::clientId() const {
  // prefer the configured client id
  const MqttConfig cfg = config_->mqtt();
  if (cfg.client_id[0] != '\0') {
    return String(cfg.client_id);
  }
  return String(identity_->mqttClientId());
}

bool MqttBridge::canPublishNow() {
  // do not compete with a TLS request for the last contiguous block
  if (spotify_ != nullptr && spotify_->busy()) {
    return false;
  }
  if (MemoryGuard::low()) {
    return false;
  }
  return ESP.getFreeHeap() >= kPublishMinFree &&
         ESP.getMaxAllocHeap() >= kPublishMinLargest;
}

void MqttBridge::noteDeferredPublish() { ++deferred_publishes_; }

void MqttBridge::logHeapSample(const char* phase, size_t bytes) {
  if (log_ == nullptr) {
    return;
  }
  const uint32_t now = millis();
  if (last_heap_log_ms_ != 0 && now - last_heap_log_ms_ < 5000) {
    return;
  }
  last_heap_log_ms_ = now;
  log_->debug("MQTT", "%s %uB free=%lu largest=%lu task=mqtt",
              phase != nullptr ? phase : "publish",
              static_cast<unsigned>(bytes),
              static_cast<unsigned long>(ESP.getFreeHeap()),
              static_cast<unsigned long>(ESP.getMaxAllocHeap()));
}

bool MqttBridge::ensureClient() {
  if (client_ != nullptr) {
    return true;
  }
  // never allocate the client or its 4 KB buffer below the publish floor
  if (!canPublishNow()) {
    setLastError("low heap");
    scheduleRetry(millis());
    setState(State::Backoff);
    return false;
  }
  const uint32_t before = ESP.getFreeHeap();
  client_ = new (std::nothrow) PubSubClient(wifi_);
  if (client_ == nullptr) {
    ++failures_;
    setLastError("client allocation failed");
    log_->error("MQTT", "cannot allocate mqtt client (heap %lu)",
                static_cast<unsigned long>(before));
    scheduleRetry(millis());
    setState(State::Backoff);
    return false;
  }
  client_->setCallback(callbackThunk);
  client_->setKeepAlive(kKeepAliveSec);
  client_->setSocketTimeout(3);
  if (!client_->setBufferSize(kBufferSize)) {
    ++failures_;
    setLastError("publish buffer allocation failed");
    log_->error("MQTT",
                "cannot allocate %u-byte publish buffer (heap %lu, max "
                "block %lu)",
                static_cast<unsigned>(kBufferSize),
                static_cast<unsigned long>(ESP.getFreeHeap()),
                static_cast<unsigned long>(ESP.getMaxAllocHeap()));
    delete client_;
    client_ = nullptr;
    scheduleRetry(millis());
    setState(State::Backoff);
    return false;
  }
  log_->info("MQTT",
             "publish buffer %u bytes allocated (heap %lu -> %lu, max block "
             "%lu)",
             static_cast<unsigned>(client_->getBufferSize()),
             static_cast<unsigned long>(before),
             static_cast<unsigned long>(ESP.getFreeHeap()),
             static_cast<unsigned long>(ESP.getMaxAllocHeap()));
  return true;
}

void MqttBridge::releaseClient() {
  if (client_ == nullptr) {
    return;
  }
  const uint32_t before = ESP.getFreeHeap();
  const uint16_t freed = client_->getBufferSize();
  delete client_;
  client_ = nullptr;
  subscriptions_ok_ = false;
  // release the reused state payload as well; the next connection rebuilds it
  state_buffer_ = String();
  log_->info("MQTT",
             "client released, %u-byte buffer freed (heap %lu -> %lu, "
             "largest %lu)",
             static_cast<unsigned>(freed),
             static_cast<unsigned long>(before),
             static_cast<unsigned long>(ESP.getFreeHeap()),
             static_cast<unsigned long>(ESP.getMaxAllocHeap()));
  refreshSnapshot();
}

void MqttBridge::applyConfig(const MqttConfig& cfg) {
  const MqttConfig old = cfg_;
  const bool was_connected = client_ != nullptr && client_->connected();
  const bool broker_changed =
      strcmp(old.host, cfg.host) != 0 || old.port != cfg.port ||
      strcmp(old.user, cfg.user) != 0 ||
      strcmp(old.password, cfg.password) != 0 ||
      strcmp(old.client_id, cfg.client_id) != 0;

  if (!cfg.enabled) {
    if (was_connected) {
      if (old.discovery && discovery_published_) {
        clearDiscovery();
      }
      publish(topic("availability"), "offline", true);
      client_->disconnect();
    }
    discovery_published_ = false;
    discovery_dirty_ = false;
    broker_ip_valid_ = false;
    subscriptions_ok_ = false;
    releaseClient();
    retry_ms_ = 0;
    next_publish_ms_ = 0;
    backoff_ms_ = kMinBackoffMs;
    publish_backoff_ms_ = kMinBackoffMs;
    setLastError("");
    setState(State::Disabled);
    state_dirty_ = true;
    slots_dirty_ = true;
    tables_dirty_ = true;
    cfg_ = cfg;
    cfg_dirty_ = false;
    log_->info("MQTT", "bridge disabled, publish buffer released");
    refreshSnapshot();
    return;
  }

  if (was_connected && broker_changed) {
    // clear discovery on the broker we are leaving
    if (old.discovery && discovery_published_) {
      clearDiscovery();
    }
    publish(topic("availability"), "offline", true);
    client_->disconnect();
    releaseClient();
    discovery_published_ = false;
    discovery_dirty_ = false;
    broker_ip_valid_ = false;
    subscriptions_ok_ = false;
    retry_ms_ = 0;
    next_publish_ms_ = 0;
    backoff_ms_ = kMinBackoffMs;
    publish_backoff_ms_ = kMinBackoffMs;
    state_dirty_ = true;
    slots_dirty_ = true;
    tables_dirty_ = true;
    setState(State::Connecting);
    log_->info("MQTT", "broker changed to %s:%u, reconnecting", cfg.host,
               static_cast<unsigned>(cfg.port));
  } else if (was_connected) {
    // discovery can change without a reconnect
    if (old.discovery && !cfg.discovery && discovery_published_) {
      clearDiscovery();
      discovery_published_ = false;
      discovery_dirty_ = false;
      log_->info("MQTT", "discovery disabled, retained entities cleared");
    } else if (!old.discovery && cfg.discovery) {
      // discovery is small but builds several temporary strings; let the
      // publish gate decide when the heap can afford it
      discovery_dirty_ = true;
      discovery_published_ = false;
      next_publish_ms_ = 0;
    }
  } else if (broker_changed) {
    broker_ip_valid_ = false;
    retry_ms_ = 0;
    backoff_ms_ = kMinBackoffMs;
  }

  cfg_ = cfg;
  cfg_dirty_ = false;
  if (!was_connected) {
    setState(network_->connected() ? State::Connecting : State::WaitingWifi);
  }
  log_->info("MQTT", "settings applied, bridge now %s",
             cfg_.enabled ? "enabled" : "disabled");
  refreshSnapshot();
}

bool MqttBridge::resolveBroker(const MqttConfig& cfg) {
  if (cfg.host[0] == '\0') {
    setLastError("host is empty");
    return false;
  }

  // a literal address needs no resolver
  IPAddress literal;
  if (literal.fromString(cfg.host)) {
    broker_ip_ = literal;
    broker_ip_valid_ = true;
    snprintf(broker_host_, sizeof(broker_host_), "%s", cfg.host);
    broker_port_ = cfg.port;
    broker_resolved_ms_ = millis();
    return true;
  }

  const uint32_t now = millis();
  if (broker_ip_valid_ && strcmp(broker_host_, cfg.host) == 0 &&
      broker_port_ == cfg.port &&
      static_cast<int32_t>(now - broker_resolved_ms_) <
          static_cast<int32_t>(kBrokerCacheMs)) {
    return true;
  }

  IPAddress address;
  uint32_t started = millis();
  bool resolved = false;
  {
    // the lwIP resolver is shared with the Spotify worker and is not
    // reentrant
    DnsGuard guard;
    resolved = WiFi.hostByName(cfg.host, address);
  }
  if (!resolved) {
    broker_ip_valid_ = false;
    setLastError(String("dns lookup failed for ") + cfg.host);
    log_->warn("MQTT", "DNS lookup failed for %s (heap %lu)", cfg.host,
               static_cast<unsigned long>(ESP.getFreeHeap()));
    return false;
  }

  broker_ip_ = address;
  broker_ip_valid_ = true;
  snprintf(broker_host_, sizeof(broker_host_), "%s", cfg.host);
  broker_port_ = cfg.port;
  broker_resolved_ms_ = millis();
  log_->debug("MQTT", "DNS %s -> %s (%lu ms, heap %lu)", cfg.host,
             address.toString().c_str(),
             static_cast<unsigned long>(millis() - started),
             static_cast<unsigned long>(ESP.getFreeHeap()));
  return true;
}

bool MqttBridge::attemptConnect(const MqttConfig& cfg) {
  if (cfg.host[0] == '\0') {
    ++failures_;
    setLastError("host is empty");
    log_->warn("MQTT", "enabled with no broker host, staying off");
    setState(State::Backoff);
    scheduleRetry(millis());
    return false;
  }

  setState(State::Connecting);
  if (!resolveBroker(cfg)) {
    ++failures_;
    setState(State::Backoff);
    scheduleRetry(millis());
    return false;
  }

  // configure the server, identity and last will
  client_->setServer(broker_ip_, cfg.port);
  String id = clientId();
  String will_topic = topic("availability");

  bool ok = false;
  log_->debug("MQTT", "connect begin heap free=%lu largest=%lu task=mqtt",
              static_cast<unsigned long>(ESP.getFreeHeap()),
              static_cast<unsigned long>(ESP.getMaxAllocHeap()));
  {
    // a panic inside the TCP/TLS-free MQTT connect leaves this marker set
    CrashBreadcrumb::Guard guard("mqtt_connect", "mqtt");
    // use credentials when configured
    if (cfg.user[0] != '\0') {
      const char* password = cfg.password[0] != '\0' ? cfg.password : nullptr;
      ok = client_->connect(id.c_str(), cfg.user, password, will_topic.c_str(),
                            0, true, "offline");
    } else {
      ok = client_->connect(id.c_str(), will_topic.c_str(), 0, true, "offline");
    }
  }

  // back off after a failed connection
  if (!ok) {
    ++failures_;
    char rc[16];
    snprintf(rc, sizeof(rc), "%d", client_->state());
    setLastError(String("connect failed rc=") + rc);
    // resolve again on the next attempt in case the address changed
    broker_ip_valid_ = false;
    log_->warn("MQTT",
               "connect to %s:%u failed (rc %d, heap free=%lu largest=%lu)",
               cfg.host, static_cast<unsigned>(cfg.port), client_->state(),
               static_cast<unsigned long>(ESP.getFreeHeap()),
               static_cast<unsigned long>(ESP.getMaxAllocHeap()));
    setState(State::Backoff);
    scheduleRetry(millis());
    return false;
  }

  ++connects_;
  if (connects_ > 1) {
    ++reconnects_;
  }
  backoff_ms_ = kMinBackoffMs;
  retry_ms_ = 0;
  setLastError("");
  setState(State::Connected);
  log_->info("MQTT",
             "connected to %s:%u as '%s' (topic id %s, heap free=%lu "
             "largest=%lu)",
             cfg.host, static_cast<unsigned>(cfg.port), id.c_str(),
             topicId().c_str(), static_cast<unsigned long>(ESP.getFreeHeap()),
             static_cast<unsigned long>(ESP.getMaxAllocHeap()));

  // command topics are not retained: clear any stale retained command before
  // subscribing so the broker cannot replay an old action on every reconnect
  clearRetainedCommands();
  if (!subscribeCommands()) {
    next_subscribe_ms_ = millis() + backoff_ms_;
  }

  // announce availability and publish initial state
  publish(topic("availability"), "online", true);
  state_dirty_ = true;
  slots_dirty_ = true;
  tables_dirty_ = true;
  publishAll();
  snapshotBaselines();
  refreshSnapshot();
  return true;
}

void MqttBridge::clearRetainedCommands() {
  if (client_ == nullptr || !client_->connected()) {
    return;
  }
  CrashBreadcrumb::Guard guard("mqtt_retained", "mqtt");
  static const char* kCommands[] = {"play",     "pause",    "next",
                                    "previous", "volume",   "user",
                                    "device",   "slot"};
  for (const char* command : kCommands) {
    String cmd_topic = topic((String("cmd/") + command).c_str());
    if (!client_->publish(cmd_topic.c_str(),
                          reinterpret_cast<const uint8_t*>(""), 0, true)) {
      log_->debug("MQTT", "could not clear retained %s", cmd_topic.c_str());
    }
  }
}

bool MqttBridge::subscribeCommands() {
  if (client_ == nullptr || !client_->connected()) {
    return false;
  }
  CrashBreadcrumb::Guard guard("mqtt_subscribe", "mqtt");
  static const char* kCommands[] = {"play",     "pause",    "next",
                                    "previous", "volume",   "user",
                                    "device",   "slot"};
  bool ok = true;
  for (const char* command : kCommands) {
    String cmd_topic = topic((String("cmd/") + command).c_str());
    if (!client_->subscribe(cmd_topic.c_str(), 0)) {
      ok = false;
      ++failures_;
      log_->warn("MQTT", "subscribe %s failed (rc %d), will retry",
                 cmd_topic.c_str(), client_->state());
    }
  }
  subscriptions_ok_ = ok;
  if (ok) {
    log_->info("MQTT", "subscribed to command topics");
  } else {
    next_subscribe_ms_ = millis() + backoff_ms_;
  }
  refreshSnapshot();
  return ok;
}

void MqttBridge::scheduleRetry(uint32_t now) {
  // double the retry delay up to the cap
  retry_ms_ = now + backoff_ms_;
  backoff_ms_ *= 2;
  if (backoff_ms_ > kMaxBackoffMs) {
    backoff_ms_ = kMaxBackoffMs;
  }
}

void MqttBridge::schedulePublishRetry() {
  next_publish_ms_ = millis() + publish_backoff_ms_;
  publish_backoff_ms_ *= 2;
  if (publish_backoff_ms_ > kMaxBackoffMs) {
    publish_backoff_ms_ = kMaxBackoffMs;
  }
}

void MqttBridge::callbackThunk(char* topic, uint8_t* payload,
                               unsigned int length) {
  // forward the client callback to the bridge
  if (g_bridge != nullptr) {
    g_bridge->handleMessage(topic, payload, length);
  }
}

void MqttBridge::handleMessage(char* topic_name, uint8_t* payload,
                               unsigned int length) {
  if (topic_name == nullptr) {
    return;
  }
  String full(topic_name);
  String base = topic("cmd/");
  if (!full.startsWith(base)) {
    return;
  }
  String command = full.substring(base.length());
  String body;
  body.reserve(length);
  for (unsigned int i = 0; i < length; ++i) {
    body += static_cast<char>(payload[i]);
  }

  String message;
  const bool ok = handleCommand(command, body, message);
  ++commands_;
  refreshSnapshot();
  if (ok) {
    log_->info("MQTT", "cmd %s '%s' -> %s", command.c_str(),
               trimmed(body).c_str(), message.c_str());
  } else {
    log_->warn("MQTT", "cmd %s '%s' refused: %s", command.c_str(),
               trimmed(body).c_str(), message.c_str());
  }
}

bool MqttBridge::handleCommand(const String& command, const String& payload,
                               String& message) {
  message = "";
  // the reader lockout freezes every MQTT state change
  if (playback_->locked()) {
    message = "locked: resolve the tag conflict";
    return false;
  }
  const String value = trimmed(payload);

  if (command == "play") {
    bool playing = false;
    return tag_handler_->playStop(message, playing);
  }
  if (command == "pause") {
    return playback_->pausePlayback(message);
  }
  if (command == "next") {
    if (!playback_->next()) {
      message = "next refused";
      return false;
    }
    message = "next";
    return true;
  }
  if (command == "previous") {
    if (!playback_->previous()) {
      message = "previous refused";
      return false;
    }
    message = "previous";
    return true;
  }
  if (command == "volume") {
    if (value.length() == 0) {
      message = "volume requires 0-100";
      return false;
    }
    char* end = nullptr;
    long percent = strtol(value.c_str(), &end, 10);
    if (end == nullptr || *end != '\0' || percent < 0 || percent > 100) {
      message = "volume must be 0-100";
      return false;
    }
    if (!playback_->setVolumeAbsolute(static_cast<float>(percent) / 100.0f,
                                      message)) {
      return false;
    }
    message = String("volume ") + String(percent);
    return true;
  }
  if (command == "user") {
    return tag_handler_->command("user", value, message, "mqtt");
  }
  if (command == "device") {
    return tag_handler_->command("device", value, message, "mqtt");
  }
  if (command == "slot") {
    return handleSlotCommand(payload, message);
  }

  message = String("unknown command '") + command + "'";
  return false;
}

bool MqttBridge::handleSlotCommand(const String& payload, String& message) {
  JsonDoc doc;
  // parse and validate the slot payload
  String error;
  if (!doc.parse(payload, error)) {
    message = String("slot payload: ") + error;
    return false;
  }
  const JsonValue* root = doc.root();
  if (root == nullptr || !root->isObject()) {
    message = "slot payload must be an object";
    return false;
  }
  long slot = jsonLong(root->get("slot"), -1);
  String field = jsonString(root->get("field"), "");
  const JsonValue* value_node = root->get("value");
  if (slot < 1 || slot > SlotStore::kCount) {
    message = "slot must be 01-42";
    return false;
  }
  // resolve the field name
  int field_index = -1;
  if (field == "rfid") {
    field_index = SlotStore::kRfid;
  } else if (field == "name") {
    field_index = SlotStore::kName;
  } else if (field == "playlist") {
    field_index = SlotStore::kPlaylist;
  } else {
    message = "field must be rfid, name or playlist";
    return false;
  }
  if (value_node == nullptr || !value_node->isString()) {
    message = "value must be a string";
    return false;
  }

  // wrap the single field in a slot table payload
  JsonValue root_value;
  root_value.type = JsonValue::kObject;
  JsonValue* fields = jsonNewValue();
  if (fields == nullptr) {
    message = "out of memory";
    return false;
  }
  fields->type = JsonValue::kObject;
  JsonValue* string_value = jsonNewValue();
  if (string_value == nullptr) {
    delete fields;
    message = "out of memory";
    return false;
  }
  string_value->type = JsonValue::kString;
  string_value->text = value_node->text;
  if (!fields->members.push_back(
          std::make_pair(String(field), string_value))) {
    delete string_value;
    delete fields;
    message = "out of memory";
    return false;
  }
  char slot_key[3];
  snprintf(slot_key, sizeof(slot_key), "%02ld", slot);
  if (!root_value.members.push_back(std::make_pair(String(slot_key), fields))) {
    delete fields;
    message = "out of memory";
    return false;
  }

  // apply the change through the slot store
  std::vector<SlotFieldResult> applied;
  std::vector<SlotFieldResult> rejected;
  String error_out;
  if (!slots_->putSlots(&root_value, applied, rejected, error_out)) {
    message = error_out.length() > 0 ? error_out : "slot write refused";
    return false;
  }
  if (!rejected.empty()) {
    message = rejected[0].reason;
    return false;
  }
  if (applied.empty()) {
    message = "slot write made no change";
  } else {
    message = String("slot ") + String(slot) + " " + field + " set";
  }
  return true;
}

String& MqttBridge::stateJson() {
  CrashBreadcrumb::Guard crumb("mqtt_state", "mqtt");
  const DeviceConfig cfg = config_->config();
  // reuse the member buffer so every publish does not churn a multi-kilobyte
  // block through the heap allocator
  String& out = state_buffer_;
  out.remove(0);
  out.reserve(2600);
  out += "{\"id\":\"";
  out += identity_->deviceName();
  out += "\",\"version\":\"";
  out += VULPDEX_VERSION;
  out += "\",\"uptime\":";
  out += static_cast<unsigned long>(millis() / 1000);

  // report reader tags and poll timing
  out += ",\"tags\":{\"tag1\":\"";
  appendEscaped(out, reader_->tag1());
  out += "\",\"tag2\":\"";
  appendEscaped(out, reader_->tag2());
  out += "\",\"kind1\":\"";
  appendEscaped(out, reader_->kind1());
  out += "\",\"kind2\":\"";
  appendEscaped(out, reader_->kind2());
  out += "\"},\"count\":";
  out += reader_->count();
  char poll[24];
  snprintf(poll, sizeof(poll), "%.1f", reader_->pollMs());
  out += ",\"poll_ms\":";
  out += poll;

  out += ",\"selections\":{\"user\":\"";
  appendEscaped(out, selections_->user());
  out += "\",\"device\":\"";
  appendEscaped(out, selections_->device());
  out += "\"}";

  // report playback, volume and led state
  out += ",\"playback\":";
  playback_->appendStatusJson(out);

  out += ",\"volume\":{\"stored\":";
  out += String(cfg.stored_volume, 2);
  out += "}";

  out += ",\"led\":";
  out += led_->statusJson();

  out += ",\"settings\":{\"play_mode\":";
  out += static_cast<unsigned>(cfg.play_mode);
  out += ",\"shuffle\":";
  out += cfg.shuffle ? "true" : "false";
  out += ",\"repeat\":";
  out += static_cast<unsigned>(cfg.repeat);
  out += ",\"led_brightness\":";
  out += static_cast<unsigned>(cfg.led_brightness);
  out += "}}";
  return out;
}

bool MqttBridge::publishBytes(const String& topic, const uint8_t* payload,
                              size_t length, bool retained) {
  // skip publishing while offline
  if (client_ == nullptr || !client_->connected()) {
    return false;
  }
  // track the largest payload seen
  last_payload_bytes_ = static_cast<uint32_t>(length);
  if (last_payload_bytes_ > max_payload_bytes_) {
    max_payload_bytes_ = last_payload_bytes_;
  }

  // compare against the buffer the client actually allocated
  const uint16_t capacity = client_->getBufferSize();
  const size_t needed = length + topic.length() + 8;
  if (capacity == 0 || needed > capacity) {
    ++failures_;
    ++oversized_skips_;
    log_->error("MQTT",
                "publish %s skipped: %u-byte payload needs %u bytes, buffer "
                "is %u",
                topic.c_str(), static_cast<unsigned>(length),
                static_cast<unsigned>(needed),
                static_cast<unsigned>(capacity));
    return false;
  }
  // a large payload waits for the Spotify request and the heap floor to
  // clear; the dirty flag makes the caller retry
  if (length >= 256 && !canPublishNow()) {
    noteDeferredPublish();
    return false;
  }
  if (length >= 512) {
    logHeapSample(topic.c_str(), length);
  }
  {
    // a panic inside the client publish leaves this marker running
    CrashBreadcrumb::Guard guard("mqtt_publish", "mqtt");
    if (!client_->publish(topic.c_str(), payload,
                          static_cast<unsigned int>(length), retained)) {
      ++failures_;
      log_->warn("MQTT", "publish %s failed (%u bytes, heap free=%lu largest=%lu)",
                 topic.c_str(), static_cast<unsigned>(length),
                 static_cast<unsigned long>(ESP.getFreeHeap()),
                 static_cast<unsigned long>(ESP.getMaxAllocHeap()));
      return false;
    }
  }
  ++publishes_;
  return true;
}

bool MqttBridge::publish(const String& topic, const String& payload,
                         bool retained) {
  return publishBytes(topic,
                      reinterpret_cast<const uint8_t*>(payload.c_str()),
                      payload.length(), retained);
}

bool MqttBridge::publishTable(const char* suffix, const String& payload) {
  if (client_ == nullptr || !client_->connected()) {
    return false;
  }
  const String base = topic(suffix);
  const uint16_t capacity = client_->getBufferSize();
  const size_t overhead = base.length() + 8;
  if (capacity == 0) {
    return false;
  }
  if (payload.length() + overhead <= capacity) {
    return publish(base, payload, true);
  }

  // Oversized tables used to be dropped. Publish a manifest on the base topic
  // and split the body into numbered retained parts instead.
  const size_t max_part = capacity > overhead + 64 ? capacity - overhead : 0;
  if (max_part < 64) {
    ++failures_;
    ++oversized_skips_;
    log_->error("MQTT", "table %s skipped: buffer too small for any chunk",
                suffix);
    return false;
  }
  const size_t parts = (payload.length() + max_part - 1) / max_part;
  char manifest[96];
  snprintf(manifest, sizeof(manifest),
           "{\"chunked\":true,\"parts\":%u,\"bytes\":%u}",
           static_cast<unsigned>(parts),
           static_cast<unsigned>(payload.length()));
  bool ok = publish(base, String(manifest), true);
  for (size_t i = 0; i < parts; ++i) {
    const size_t offset = i * max_part;
    size_t length = payload.length() - offset;
    if (length > max_part) {
      length = max_part;
    }
    String part_topic = base;
    part_topic += '/';
    part_topic += static_cast<unsigned long>(i + 1);
    ok = publishBytes(
             part_topic,
             reinterpret_cast<const uint8_t*>(payload.c_str()) + offset,
             length, true) &&
         ok;
  }
  if (ok) {
    log_->warn("MQTT", "table %s split into %u retained chunks (%u bytes)",
               suffix, static_cast<unsigned>(parts),
               static_cast<unsigned>(payload.length()));
  }
  return ok;
}

void MqttBridge::publishState() {
  if (publish(topic("state"), stateJson(), true)) {
    state_dirty_ = false;
  }
}

void MqttBridge::publishSlots() {
  CrashBreadcrumb::Guard crumb("mqtt_slots", "mqtt");
  if (publishTable("slots", slots_->tableJson())) {
    slots_dirty_ = false;
  }
}

void MqttBridge::publishTables() {
  CrashBreadcrumb::Guard crumb("mqtt_tables", "mqtt");
  const bool users_ok = publishTable("users", registries_->usersTableJson());
  const bool devices_ok =
      publishTable("devices", registries_->devicesTableJson());
  if (users_ok && devices_ok) {
    tables_dirty_ = false;
  }
}

void MqttBridge::publishAll() {
  // mark everything pending and let the gate pace the actual publishes
  state_dirty_ = true;
  slots_dirty_ = true;
  tables_dirty_ = true;
  if (cfg_.discovery) {
    discovery_dirty_ = true;
  }
  flushChanges();
}

void MqttBridge::checkChanges() {
  // mark state dirty when reader inputs change
  if (reader_->revision() != last_reader_rev_) {
    last_reader_rev_ = reader_->revision();
    state_dirty_ = true;
  }
  if (selections_->revision() != last_selections_rev_) {
    last_selections_rev_ = selections_->revision();
    state_dirty_ = true;
  }
  if (config_->revision() != last_config_rev_) {
    last_config_rev_ = config_->revision();
    state_dirty_ = true;
  }
  if (playback_->stateRevision() != last_playback_rev_) {
    last_playback_rev_ = playback_->stateRevision();
    state_dirty_ = true;
  }
  // mark state dirty when led feedback changes
  if (led_->effectiveFamily() != last_led_family_ ||
      led_->ackActive() != last_led_ack_ ||
      led_->rejectActive() != last_led_reject_) {
    last_led_family_ = led_->effectiveFamily();
    last_led_ack_ = led_->ackActive();
    last_led_reject_ = led_->rejectActive();
    state_dirty_ = true;
  }
  // mark tables or slots dirty when their sources change
  if (slots_->revision() != last_slots_rev_) {
    last_slots_rev_ = slots_->revision();
    slots_dirty_ = true;
  }
  if (registries_->revision() != last_registries_rev_) {
    last_registries_rev_ = registries_->revision();
    tables_dirty_ = true;
  }
}

void MqttBridge::flushChanges() {
  // never build a large payload while Spotify holds a TLS session or the heap
  // is below the publish floor. The dirty flags stay set and the retry is
  // short so state does not go stale for the whole backoff ladder.
  if (!canPublishNow()) {
    if (state_dirty_ || slots_dirty_ || tables_dirty_ || discovery_dirty_) {
      noteDeferredPublish();
      next_publish_ms_ = millis() + 500;
    }
    return;
  }

  // publish only the topics that changed, keeping a dirty flag on failure
  if (state_dirty_) {
    publishState();
  }
  if (slots_dirty_) {
    publishSlots();
  }
  if (tables_dirty_) {
    publishTables();
  }
  if (discovery_dirty_) {
    if (publishDiscovery()) {
      discovery_dirty_ = false;
      discovery_published_ = true;
    }
  }
  if (state_dirty_ || slots_dirty_ || tables_dirty_ || discovery_dirty_) {
    schedulePublishRetry();
  } else {
    publish_backoff_ms_ = kMinBackoffMs;
    next_publish_ms_ = millis() + kChangeCheckMs;
  }
}

void MqttBridge::snapshotBaselines() {
  // record current revisions without clearing dirty flags, so a failed
  // publish is retried rather than treated as delivered
  last_reader_rev_ = reader_->revision();
  last_slots_rev_ = slots_->revision();
  last_registries_rev_ = registries_->revision();
  last_selections_rev_ = selections_->revision();
  last_config_rev_ = config_->revision();
  last_playback_rev_ = playback_->stateRevision();
  last_led_family_ = led_->effectiveFamily();
  last_led_ack_ = led_->ackActive();
  last_led_reject_ = led_->rejectActive();
}

void MqttBridge::onConfigChanged() {
  // never touch the socket from the caller's task
  cfg_dirty_ = true;
  const MqttConfig cfg = config_->mqtt();
  if (cfg.enabled) {
    ensureTask();
  }
  log_->info("MQTT", "settings changed, worker will apply (enabled=%d)",
             cfg.enabled ? 1 : 0);
}

void MqttBridge::setState(State state) {
  lock();
  state_ = state;
  unlock();
}

void MqttBridge::setLastError(const String& error) {
  last_error_ = error;
}

void MqttBridge::refreshSnapshot() {
  lock();
  snapshot_.state = state_;
  snapshot_.connected = client_ != nullptr && client_->connected();
  snapshot_.connects = connects_;
  snapshot_.reconnects = reconnects_;
  snapshot_.publishes = publishes_;
  snapshot_.commands = commands_;
  snapshot_.failures = failures_;
  snapshot_.last_payload_bytes = last_payload_bytes_;
  snapshot_.max_payload_bytes = max_payload_bytes_;
  snapshot_.oversized_skips = oversized_skips_;
  snapshot_.deferred_publishes = deferred_publishes_;
  snapshot_.backoff_ms = backoff_ms_;
  snapshot_.buffer_size = client_ != nullptr ? client_->getBufferSize() : 0;
  if (snapshot_.last_error != last_error_) {
    snapshot_.last_error = last_error_;
  }
  unlock();
}

bool MqttBridge::releaseForMemory(uint32_t wait_ms) {
  if (!begun_ || task_ == nullptr) {
    return true;  // no worker means no buffer is held
  }
  if (release_sem_ == nullptr) {
    return false;
  }
  // drain a stale completion before arming this request
  while (xSemaphoreTake(release_sem_, 0) == pdTRUE) {
  }
  release_requested_ = true;
  if (xSemaphoreTake(release_sem_, pdMS_TO_TICKS(wait_ms)) != pdTRUE) {
    // leave the request armed; the worker will release when it next runs
    return false;
  }
  return true;
}

String MqttBridge::statusJson() {
  Snapshot snap;
  lock();
  snap = snapshot_;
  unlock();

  const MqttConfig cfg = config_->mqtt();
  // build the bridge status response from the protected snapshot
  String out;
  out.reserve(480);
  out += "{\"enabled\":";
  out += cfg.enabled ? "true" : "false";
  out += ",\"state\":\"";
  out += stateNameFor(static_cast<uint8_t>(snap.state));
  out += "\",\"connected\":";
  out += snap.connected ? "true" : "false";
  out += ",\"host\":\"";
  appendEscaped(out, String(cfg.host));
  out += "\",\"port\":";
  out += static_cast<unsigned>(cfg.port);
  out += ",\"client_id\":\"";
  appendEscaped(out, clientId());
  out += "\",\"discovery\":";
  out += cfg.discovery ? "true" : "false";
  out += ",\"connects\":";
  out += static_cast<unsigned long>(snap.connects);
  out += ",\"reconnects\":";
  out += static_cast<unsigned long>(snap.reconnects);
  out += ",\"publishes\":";
  out += static_cast<unsigned long>(snap.publishes);
  out += ",\"commands\":";
  out += static_cast<unsigned long>(snap.commands);
  out += ",\"failures\":";
  out += static_cast<unsigned long>(snap.failures);
  out += ",\"buffer_size\":";
  out += static_cast<unsigned>(snap.buffer_size);
  out += ",\"max_payload_bytes\":";
  out += static_cast<unsigned long>(snap.max_payload_bytes);
  out += ",\"oversized_skips\":";
  out += static_cast<unsigned long>(snap.oversized_skips);
  out += ",\"deferred_publishes\":";
  out += static_cast<unsigned long>(snap.deferred_publishes);
  out += ",\"backoff_ms\":";
  out += static_cast<unsigned long>(snap.backoff_ms);
  out += ",\"last_error\":\"";
  appendEscaped(out, snap.last_error);
  out += "\"}";
  return out;
}

bool MqttBridge::publishDiscovery() {
  CrashBreadcrumb::Guard crumb("mqtt_discovery", "mqtt");
  bool ok = true;
  // describe the device for home assistant
  const String node = String("vulpdex_") + identity_->suffixLower();
  const String prefix = String("vulpdex/") + identity_->suffixLower() + "/";
  String device = "\"dev\":{\"ids\":[\"";
  device += node;
  device += "\"],\"name\":\"Vulpdex ";
  device += identity_->suffixUpper();
  device += "\",\"mf\":\"Vulpdex\",\"mdl\":\"ESP32-C3\"},\"avty_t\":\"";
  device += prefix;
  device += "availability\",\"pl_avail\":\"online\",\"pl_not_avail\":\"offline\"";

  struct Button {
    const char* name;
    const char* command;
  };
  static const Button kButtons[] = {{"Play", "play"},
                                    {"Pause", "pause"},
                                    {"Next", "next"},
                                    {"Previous", "previous"}};
  for (const Button& button : kButtons) {
    String t = String("homeassistant/button/") + node + "/" + button.command +
               "/config";
    String p = "{\"name\":\"";
    p += button.name;
    p += "\",\"uniq_id\":\"";
    p += node;
    p += "_";
    p += button.command;
    p += "\",\"cmd_t\":\"";
    p += prefix;
    p += "cmd/";
    p += button.command;
    p += "\",";
    p += device;
    p += "}";
    ok = publish(t, p, true) && ok;
  }

  {
    String t = String("homeassistant/number/") + node + "/volume/config";
    String p = "{\"name\":\"Volume\",\"uniq_id\":\"";
    p += node;
    p += "_volume\",\"cmd_t\":\"";
    p += prefix;
    p += "cmd/volume\",\"stat_t\":\"";
    p += prefix;
    p += "state\",\"val_tpl\":\"{{ value_json.playback.stored_volume | float(0) * 100 | round(0) }}\",\"min\":0,\"max\":100,\"step\":1,";
    p += device;
    p += "}";
    ok = publish(t, p, true) && ok;
  }

  {
    String t = String("homeassistant/sensor/") + node + "/tags/config";
    String p = "{\"name\":\"Tag count\",\"uniq_id\":\"";
    p += node;
    p += "_tags\",\"stat_t\":\"";
    p += prefix;
    p += "state\",\"val_tpl\":\"{{ value_json.count }}\",";
    p += device;
    p += "}";
    ok = publish(t, p, true) && ok;
  }

  {
    String t = String("homeassistant/sensor/") + node + "/playing/config";
    String p = "{\"name\":\"Playing\",\"uniq_id\":\"";
    p += node;
    p += "_playing\",\"stat_t\":\"";
    p += prefix;
    p += "state\",\"val_tpl\":\"{{ value_json.playback.playing }}\",";
    p += device;
    p += "}";
    ok = publish(t, p, true) && ok;
  }
  return ok;
}

void MqttBridge::clearDiscovery() {
  const String node = String("vulpdex_") + identity_->suffixLower();
  static const char* kPaths[] = {"button/x/play",   "button/x/pause",
                                 "button/x/next",   "button/x/previous",
                                 "number/x/volume", "sensor/x/tags",
                                 "sensor/x/playing"};
  for (const char* path : kPaths) {
    String t = "homeassistant/";
    t += path;
    t.replace("/x/", String("/") + node + "/");
    t += "/config";
    publish(t, "", true);
  }
}

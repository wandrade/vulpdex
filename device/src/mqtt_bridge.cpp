#include "mqtt_bridge.h"

#include <string.h>
#include <vector>

#include "config_store.h"
#include "identity.h"
#include "json_util.h"
#include "led.h"
#include "log.h"
#include "network.h"
#include "notification.h"
#include "playback.h"
#include "reader.h"
#include "registries.h"
#include "selections.h"
#include "slots.h"
#include "tag_handler.h"
#include "version.h"

namespace {

MqttBridge* g_bridge = nullptr;

const char* kStateNames[] = {"disabled", "waiting-wifi", "connecting",
                             "connected", "backoff"};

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

}  // namespace

void MqttBridge::begin(LogService& log, ConfigStore& config,
                       NetworkService& network, Identity& identity,
                       NotificationService& notifications, ReaderService& reader,
                       SlotStore& slots, Registries& registries,
                       SelectionStore& selections, PlaybackController& playback,
                       TagHandler& tag_handler, LedService& led) {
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

  client_.setCallback(callbackThunk);
  client_.setBufferSize(kBufferSize);
  client_.setKeepAlive(kKeepAliveSec);
  client_.setSocketTimeout(3);
  g_bridge = this;

  const MqttConfig& cfg = config_->mqtt();
  state_ = cfg.enabled ? State::WaitingWifi : State::Disabled;
  snapshotBaselines();

  log.info("MQTT", "bridge %s (host='%s' port=%u discovery=%d)",
           cfg.enabled ? "enabled" : "disabled by default", cfg.host,
           static_cast<unsigned>(cfg.port), cfg.discovery ? 1 : 0);
  begun_ = true;
}

bool MqttBridge::enabled() const {
  return config_ != nullptr && config_->mqtt().enabled;
}

bool MqttBridge::connected() {
  return state_ == State::Connected && client_.connected();
}

const char* MqttBridge::stateName() const {
  size_t index = static_cast<size_t>(state_);
  if (index >= sizeof(kStateNames) / sizeof(kStateNames[0])) {
    return "unknown";
  }
  return kStateNames[index];
}

String MqttBridge::topicId() const {
  return String(identity_->suffixLower());
}

String MqttBridge::topic(const char* suffix) const {
  String out = "jukeslot/";
  out += topicId();
  out += '/';
  out += suffix;
  return out;
}

String MqttBridge::clientId() const {
  const MqttConfig& cfg = config_->mqtt();
  if (cfg.client_id[0] != '\0') {
    return String(cfg.client_id);
  }
  return String(identity_->mqttClientId());
}

void MqttBridge::loop() {
  if (!begun_) {
    return;
  }

  if (!config_->mqtt().enabled) {
    if (client_.connected()) {
      publish(topic("availability"), "offline", true);
      client_.disconnect();
    }
    state_ = State::Disabled;
    return;
  }

  if (!network_->connected()) {
    if (client_.connected()) {
      client_.disconnect();
    }
    if (state_ != State::WaitingWifi) {
      state_ = State::WaitingWifi;
      backoff_ms_ = kMinBackoffMs;
      retry_ms_ = 0;
    }
    return;
  }

  if (!client_.connected()) {
    if (state_ == State::WaitingWifi) {
      state_ = State::Connecting;
    }
    const uint32_t now = millis();
    if (now < retry_ms_) {
      return;
    }
    attemptConnect();
    return;
  }

  state_ = State::Connected;
  client_.loop();

  const uint32_t now = millis();
  if (now - last_check_ms_ >= kChangeCheckMs) {
    last_check_ms_ = now;
    checkChanges();
    flushChanges();
  }
}

void MqttBridge::attemptConnect() {
  const MqttConfig& cfg = config_->mqtt();
  if (cfg.host[0] == '\0') {
    last_error_ = "host is empty";
    ++failures_;
    state_ = State::Backoff;
    log_->warn("MQTT", "enabled with no broker host, staying off");
    scheduleRetry(millis());
    return;
  }
  client_.setServer(cfg.host, cfg.port);
  String id = clientId();
  String will_topic = topic("availability");

  bool ok = false;
  if (cfg.user[0] != '\0') {
    const char* password = cfg.password[0] != '\0' ? cfg.password : nullptr;
    ok = client_.connect(id.c_str(), cfg.user, password, will_topic.c_str(), 0,
                         true, "offline");
  } else {
    ok = client_.connect(id.c_str(), will_topic.c_str(), 0, true, "offline");
  }

  if (!ok) {
    ++failures_;
    char rc[16];
    snprintf(rc, sizeof(rc), "%d", client_.state());
    last_error_ = String("connect failed rc=") + rc;
    log_->warn("MQTT", "connect to %s:%u failed (rc %d), retry in %lu ms",
               cfg.host, static_cast<unsigned>(cfg.port), client_.state(),
               static_cast<unsigned long>(backoff_ms_));
    state_ = State::Backoff;
    scheduleRetry(millis());
    return;
  }

  ++connects_;
  if (connects_ > 1) {
    ++reconnects_;
  }
  state_ = State::Connected;
  backoff_ms_ = kMinBackoffMs;
  retry_ms_ = 0;
  last_error_ = "";
  log_->info("MQTT", "connected to %s:%u as '%s' (topic id %s)", cfg.host,
             static_cast<unsigned>(cfg.port), id.c_str(),
             topicId().c_str());

  static const char* kCommands[] = {"play",     "pause",    "next",
                                    "previous", "volume",   "user",
                                    "device",   "slot"};
  for (const char* command : kCommands) {
    String cmd_topic = topic((String("cmd/") + command).c_str());
    client_.subscribe(cmd_topic.c_str(), 0);
  }

  publish(topic("availability"), "online", true);
  publishAll();
  snapshotBaselines();
}

void MqttBridge::scheduleRetry(uint32_t now) {
  retry_ms_ = now + backoff_ms_;
  backoff_ms_ *= 2;
  if (backoff_ms_ > kMaxBackoffMs) {
    backoff_ms_ = kMaxBackoffMs;
  }
}

void MqttBridge::callbackThunk(char* topic, uint8_t* payload,
                               unsigned int length) {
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
    message = "slot must be 01-32";
    return false;
  }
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

  // Reuse the REST validator verbatim: boot window, length limits, RFID
  // overwrite/clear guards, empty-over-non-empty repair, playlist
  // normalisation, no partial write and a debounced re-pack on success.
  JsonValue root_value;
  root_value.type = JsonValue::kObject;
  JsonValue* fields = new JsonValue();
  fields->type = JsonValue::kObject;
  JsonValue* string_value = new JsonValue();
  string_value->type = JsonValue::kString;
  string_value->text = value_node->text;
  fields->members.push_back(
      std::make_pair(String(field), string_value));
  char slot_key[3];
  snprintf(slot_key, sizeof(slot_key), "%02ld", slot);
  root_value.members.push_back(std::make_pair(String(slot_key), fields));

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

String MqttBridge::stateJson() {
  const DeviceConfig& cfg = config_->config();
  String out;
  out.reserve(2600);
  out += "{\"id\":\"";
  out += identity_->deviceName();
  out += "\",\"version\":\"";
  out += JUKESLOT_VERSION;
  out += "\",\"uptime\":";
  out += static_cast<unsigned long>(millis() / 1000);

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

  out += ",\"playback\":";
  out += playback_->statusJson();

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

bool MqttBridge::publish(const String& topic, const String& payload,
                         bool retained) {
  if (!client_.connected()) {
    return false;
  }
  last_payload_bytes_ = static_cast<uint32_t>(payload.length());
  if (last_payload_bytes_ > max_payload_bytes_) {
    max_payload_bytes_ = last_payload_bytes_;
  }
  // PubSubClient rejects a publish larger than its buffer. Check first so the
  // log says why instead of a generic "failed". Topic + packet framing must
  // fit too.
  const size_t needed = payload.length() + topic.length() + 8;
  if (needed > kBufferSize) {
    ++failures_;
    ++oversized_skips_;
    log_->error("MQTT",
                "publish %s skipped: %u-byte payload needs %u bytes, buffer "
                "is %u",
                topic.c_str(), static_cast<unsigned>(payload.length()),
                static_cast<unsigned>(needed),
                static_cast<unsigned>(kBufferSize));
    return false;
  }
  if (!client_.publish(topic.c_str(), payload.c_str(), retained)) {
    ++failures_;
    log_->warn("MQTT", "publish %s failed (%u bytes)", topic.c_str(),
               static_cast<unsigned>(payload.length()));
    return false;
  }
  ++publishes_;
  return true;
}

void MqttBridge::publishState() {
  publish(topic("state"), stateJson(), true);
  state_dirty_ = false;
}

void MqttBridge::publishSlots() {
  publish(topic("slots"), slots_->tableJson(), true);
  slots_dirty_ = false;
}

void MqttBridge::publishTables() {
  publish(topic("users"), registries_->usersTableJson(), true);
  publish(topic("devices"), registries_->devicesTableJson(), true);
  tables_dirty_ = false;
}

void MqttBridge::publishAll() {
  publishState();
  publishSlots();
  publishTables();
  if (config_->mqtt().discovery) {
    publishDiscovery();
  }
}

void MqttBridge::checkChanges() {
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
  if (led_->effectiveFamily() != last_led_family_ ||
      led_->ackActive() != last_led_ack_ ||
      led_->rejectActive() != last_led_reject_) {
    last_led_family_ = led_->effectiveFamily();
    last_led_ack_ = led_->ackActive();
    last_led_reject_ = led_->rejectActive();
    state_dirty_ = true;
  }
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
  if (state_dirty_) {
    publishState();
  }
  if (slots_dirty_) {
    publishSlots();
  }
  if (tables_dirty_) {
    publishTables();
  }
}

void MqttBridge::snapshotBaselines() {
  if (reader_ == nullptr) {
    return;
  }
  last_reader_rev_ = reader_->revision();
  last_slots_rev_ = slots_->revision();
  last_registries_rev_ = registries_->revision();
  last_selections_rev_ = selections_->revision();
  last_config_rev_ = config_->revision();
  last_playback_rev_ = playback_->stateRevision();
  last_led_family_ = led_->effectiveFamily();
  last_led_ack_ = led_->ackActive();
  last_led_reject_ = led_->rejectActive();
  state_dirty_ = false;
  slots_dirty_ = false;
  tables_dirty_ = false;
}

void MqttBridge::onConfigChanged() {
  if (client_.connected()) {
    if (!config_->mqtt().discovery) {
      clearDiscovery();
    }
    publish(topic("availability"), "offline", true);
    client_.disconnect();
  }
  backoff_ms_ = kMinBackoffMs;
  retry_ms_ = 0;
  last_error_ = "";
  state_dirty_ = true;
  slots_dirty_ = true;
  tables_dirty_ = true;
  state_ = config_->mqtt().enabled ? State::WaitingWifi : State::Disabled;
  log_->info("MQTT", "settings applied, bridge now %s",
             config_->mqtt().enabled ? "enabled" : "disabled");
}

String MqttBridge::statusJson() {
  const MqttConfig& cfg = config_->mqtt();
  String out;
  out.reserve(420);
  out += "{\"enabled\":";
  out += cfg.enabled ? "true" : "false";
  out += ",\"state\":\"";
  out += stateName();
  out += "\",\"connected\":";
  out += (state_ == State::Connected && client_.connected()) ? "true" : "false";
  out += ",\"host\":\"";
  appendEscaped(out, String(cfg.host));
  out += "\",\"port\":";
  out += static_cast<unsigned>(cfg.port);
  out += ",\"client_id\":\"";
  appendEscaped(out, clientId());
  out += "\",\"discovery\":";
  out += cfg.discovery ? "true" : "false";
  out += ",\"connects\":";
  out += static_cast<unsigned long>(connects_);
  out += ",\"reconnects\":";
  out += static_cast<unsigned long>(reconnects_);
  out += ",\"publishes\":";
  out += static_cast<unsigned long>(publishes_);
  out += ",\"commands\":";
  out += static_cast<unsigned long>(commands_);
  out += ",\"failures\":";
  out += static_cast<unsigned long>(failures_);
  out += ",\"buffer_size\":";
  out += static_cast<unsigned>(kBufferSize);
  out += ",\"max_payload_bytes\":";
  out += static_cast<unsigned long>(max_payload_bytes_);
  out += ",\"oversized_skips\":";
  out += static_cast<unsigned long>(oversized_skips_);
  out += ",\"backoff_ms\":";
  out += static_cast<unsigned long>(backoff_ms_);
  out += ",\"last_error\":\"";
  appendEscaped(out, last_error_);
  out += "\"}";
  return out;
}

void MqttBridge::publishDiscovery() {
  const String node = String("jukeslot_") + identity_->suffixLower();
  const String prefix = String("jukeslot/") + identity_->suffixLower() + "/";
  String device = "\"dev\":{\"ids\":[\"";
  device += node;
  device += "\"],\"name\":\"Jukeslot ";
  device += identity_->suffixUpper();
  device += "\",\"mf\":\"Jukeslot\",\"mdl\":\"ESP32-C3\"},\"avty_t\":\"";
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
    publish(t, p, true);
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
    publish(t, p, true);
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
    publish(t, p, true);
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
    publish(t, p, true);
  }
}

void MqttBridge::clearDiscovery() {
  const String node = String("jukeslot_") + identity_->suffixLower();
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

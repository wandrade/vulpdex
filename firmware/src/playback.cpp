#include "playback.h"

#include <WiFi.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "config_store.h"
#include "display.h"
#include "json_util.h"
#include "led.h"
#include "crash_breadcrumb.h"
#include "log.h"
#include "memory_guard.h"
#include "nvs_guard.h"
#include "network.h"
#include "state_lock.h"
#include "notification.h"
#include "selections.h"
#include "slots.h"

namespace {

// escape a string for json output
void appendEscaped(String& out, const String& value) {
  for (size_t i = 0; i < value.length(); ++i) {
    unsigned char c = static_cast<unsigned char>(value[i]);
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
}

String twoDigit(int number) {
  char value[4];
  snprintf(value, sizeof(value), "%02d", number);
  return String(value);
}

// job step names for the status json
const char* jobStepName(int step) {
  switch (step) {
    case 1:
      return "pause_others";
    case 2:
      return "pause_others_result";
    case 3:
      return "pause_other_result";
    case 4:
      return "start_transfer";
    case 5:
      return "transfer_result";
    case 6:
      return "wait_source";
    case 7:
      return "wait_source_result";
    case 8:
      return "start_shuffle";
    case 9:
      return "shuffle_result";
    case 10:
      return "start_play";
    case 11:
      return "play_result";
    case 12:
      return "wait_playing";
    case 13:
      return "wait_playing_result";
    default:
      return "idle";
  }
}

// map a stored repeat value to spotify text
const char* repeatStateName(uint8_t value) {
  if (value == 1) {
    return "context";
  }
  if (value == 2) {
    return "track";
  }
  return "off";
}

// map a spotify repeat_state string back to the stored value
uint8_t repeatValueFromState(const String& state) {
  if (state == "context") {
    return 1;
  }
  if (state == "track") {
    return 2;
  }
  return 0;
}

// spotify operation names for status and logs
const char* opName(SpotifyOp op) {
  switch (op) {
    case SpotifyOp::FetchDevices:
      return "fetch_devices";
    case SpotifyOp::FetchPlayer:
      return "fetch_player";
    case SpotifyOp::Test:
      return "test";
    case SpotifyOp::Transfer:
      return "transfer";
    case SpotifyOp::PlayContext:
      return "play_context";
    case SpotifyOp::Resume:
      return "resume";
    case SpotifyOp::Pause:
      return "pause";
    case SpotifyOp::Next:
      return "next";
    case SpotifyOp::Previous:
      return "previous";
    case SpotifyOp::Seek:
      return "seek";
    case SpotifyOp::SetVolume:
      return "volume";
    case SpotifyOp::SetShuffle:
      return "shuffle";
    case SpotifyOp::SetRepeat:
      return "repeat";
    case SpotifyOp::None:
    default:
      return "none";
  }
}

}  

void PlaybackController::begin(LogService& log, NotificationService& notifications,
                               ConfigStore& config, Registries& registries,
                               SelectionStore& selections, SlotStore& slots,
                               DisplayService& display, LedService& led,
                               SpotifyClient& spotify) {
  log_ = &log;
  notifications_ = &notifications;
  config_ = &config;
  registries_ = &registries;
  selections_ = &selections;
  slots_ = &slots;
  display_ = &display;
  led_ = &led;
  spotify_ = &spotify;
  begun_ = true;
  last_repeat_ = config_->config().repeat;
  last_mode_ = config_->config().play_mode;
  loadLastPlayed();
  log_->info("PLAY", "controller ready, last player '%s'",
             last_player_.length() > 0 ? last_player_.c_str() : "none");
}

// open storage for the last played player
void PlaybackController::loadLastPlayed() {
  last_nvs_ = last_prefs_.begin("last", false);
  if (!last_nvs_) {
    log_->warn("PLAY", "cannot open NVS namespace 'last'; last-played RAM only");
    return;
  }
  last_player_ = last_prefs_.getString("player", "");
  last_playlist_ = last_prefs_.getString("playlist", "");
}

// write the last played player back to storage
void PlaybackController::saveLastPlayed() {
  if (!last_nvs_) {
    return;
  }
  if (last_player_.length() == 0) {
    last_prefs_.remove("player");
  } else {
    if (NvsGuard::allowWrite(*log_, "last", "player")) {
      last_prefs_.putString("player", last_player_);
    }
  }
  if (last_playlist_.length() == 0) {
    last_prefs_.remove("playlist");
  } else {
    if (NvsGuard::allowWrite(*log_, "last", "playlist")) {
      last_prefs_.putString("playlist", last_playlist_);
    }
  }
}

// update and store the last played player
void PlaybackController::setLastPlayed(const String& player,
                                       const String& playlist) {
  {
    StateGuard guard(__FILE__, __LINE__);
    last_player_ = player;
    last_playlist_ = playlist;
  }
  // nvs writes stay outside the shared state lock
  saveLastPlayed();
  log_->info("PLAY", "last played set to player='%s' playlist='%s'",
             last_player_.c_str(), last_playlist_.c_str());
}

// force the selected user token to be re-read after a login
void PlaybackController::pokeUserToken() {
  StateGuard guard(__FILE__, __LINE__);
  last_user_slot_ = -1;
  last_user_token_ = "";
  devices_due_ = true;
  have_polled_ = false;
  requestImmediatePoll();
}

// a worker recreation drops the in-flight request; clear its bookkeeping so
// the next poll or user intent can proceed
void PlaybackController::workerRecovered() {
  StateGuard guard(__FILE__, __LINE__);
  if (request_pending_) {
    last_result_op_ = request_op_;
    last_result_ok_ = false;
    last_result_error_ = "worker recreated after a stall";
    request_pending_ = false;
    request_op_ = SpotifyOp::None;
  }
  // let the next poll run as soon as possible
  last_poll_ms_ = 0;
  if (log_ != nullptr) {
    log_->warn("PLAY", "Spotify worker recreated; pending request cleared");
  }
}

// true while the reader lockout freezes every playback action
bool PlaybackController::locked() const {
  StateGuard guard(__FILE__, __LINE__);
  return lockout_kind_ != 0;
}

// enter the lockout: freeze latched intents, commands and screen overlays
void PlaybackController::setLockout(uint8_t kind, const String& line1,
                                    const String& line2) {
  StateGuard guard(__FILE__, __LINE__);
  if (kind == 0) {
    clearLockout();
    return;
  }
  const bool same = lockout_kind_ == kind && lockout_line1_ == line1 &&
                    lockout_line2_ == line2;
  lockout_kind_ = kind;
  lockout_line1_ = line1;
  lockout_line2_ = line2;
  lockout_message_ = line1.length() > 0 ? line1 + " " + line2 : line2;
  if (same) {
    return;
  }
  // drop every latched intent so none fires when the lock clears
  pending_pause_ = false;
  pending_resume_ = false;
  pending_next_ = false;
  pending_previous_ = false;
  pending_restart_ = false;
  pending_pause_id_ = "";
  pending_transfer_ = false;
  volume_step_pending_ = false;
  volume_inflight_step_ = false;
  volume_step_attempts_ = 0;
  repeat_push_pending_ = false;
  repeat_push_attempts_ = 0;
  shuffle_push_pending_ = false;
  shuffle_toggle_pending_ = false;
  if (job_.kind != JobKind::None) {
    cancelJob("reader lockout");
  }
  clearTransientStatus(0);
  // the lockout screen outranks and replaces any open overlay
  display_->closeMenu();
  display_->setLockout(kind, lockout_line1_, lockout_line2_);
  led_->setLockoutAlarm(true);
  log_->warn("PLAY", "reader lockout kind %u: %s / %s",
             static_cast<unsigned>(kind), lockout_line1_.c_str(),
             lockout_line2_.c_str());
}

void PlaybackController::clearLockout() {
  StateGuard guard(__FILE__, __LINE__);
  if (lockout_kind_ == 0 && lockout_message_.length() == 0) {
    display_->clearLockout();
    led_->setLockoutAlarm(false);
    return;
  }
  lockout_kind_ = 0;
  lockout_line1_ = "";
  lockout_line2_ = "";
  lockout_message_ = "";
  display_->clearLockout();
  led_->setLockoutAlarm(false);
  // resync the frozen screen from the next poll, not an old snapshot
  requestImmediatePoll();
  log_->info("PLAY", "reader lockout cleared");
}

// locked playback state getters
bool PlaybackController::playing() const {
  StateGuard guard(__FILE__, __LINE__);
  return last_real_playing_;
}

// label the real player state so optimistic windows can restore it
String PlaybackController::playbackStateLabel() const {
  StateGuard guard(__FILE__, __LINE__);
  if (!current_.valid) {
    return "stopped";
  }
  return current_.playing ? "playing" : "paused";
}

// devices are usable after a successful refresh
bool PlaybackController::available() const {
  StateGuard guard(__FILE__, __LINE__);
  return devices_valid_ && !devices_.empty();
}

void PlaybackController::sources(std::vector<String>& out) const {
  StateGuard guard(__FILE__, __LINE__);
  out.clear();
  for (const SpotifyDeviceInfo& device : devices_) {
    out.push_back(device.name);
  }
}

// true when a usable target exists
bool PlaybackController::hasTarget() const {
  StateGuard guard(__FILE__, __LINE__);
  return targetOnline();
}

// a target is usable only when online and not restricted
bool PlaybackController::targetOnline() const {
  return target_.found && target_.online && !target_.restricted &&
         target_.id.length() > 0;
}

// transport and setting commands can follow an external active device even
// when the selected target is offline
bool PlaybackController::commandDeviceAvailable() const {
  if (current_.valid && current_.device_id.length() > 0) {
    return true;
  }
  return targetOnline();
}

String PlaybackController::targetName() const {
  StateGuard guard(__FILE__, __LINE__);
  return target_.found ? target_.name : String("none");
}

// true while a rate limit backoff is active
bool PlaybackController::rateLimited(uint32_t now) const {
  return static_cast<int32_t>(next_allowed_ms_ - now) > 0;
}

// hold a pending push while no target exists; log once per episode
bool PlaybackController::deferPushWithoutTarget(const char* label,
                                                uint8_t& stage,
                                                uint32_t& retry_ms,
                                                bool& logged) {
  static const uint32_t kBackoffMs[] = {2000, 5000, 10000, 30000};
  const uint32_t now = millis();
  if (static_cast<int32_t>(retry_ms - now) > 0) {
    return true;
  }
  // escalate the retry delay up to the last step
  if (stage < 4) {
    ++stage;
  }
  const uint8_t index = stage > 0 ? stage - 1 : 0;
  retry_ms = now + kBackoffMs[index];
  // one line per episode, not one per loop pass
  if (!logged) {
    logged = true;
    log_->info("PLAY", "%s push pending; no target player", label);
  }
  return true;
}

void PlaybackController::noteRateLimit(int retry_after) {
  uint32_t seconds = retry_after > 0 ? static_cast<uint32_t>(retry_after) : 1;
  if (seconds > 300) {
    seconds = 300;
  }
  next_allowed_ms_ = millis() + seconds * 1000UL;
  ++rate_limit_events_;
  last_error_ = String("rate limited for ") + seconds + " s";
  log_->warn("PLAY", "Spotify rate limited (%lu s)",
             static_cast<unsigned long>(seconds));
  if (!rate_limit_notified_) {
    rate_limit_notified_ = true;
    notifications_->emit("spotify.rate_limited",
                         static_cast<unsigned long>(seconds));
  }
}

// cache a device id under its normalized name
void PlaybackController::rememberDevice(const SpotifyDeviceInfo& device) {
  String norm = Registries::normalizeDeviceName(device.name);
  for (CachedId& cached : id_cache_) {
    if (cached.norm == norm) {
      cached.id = device.id;
      return;
    }
  }
  if (id_cache_.size() >= 24) {
    id_cache_.erase(id_cache_.begin());
  }
  CachedId entry;
  entry.norm = norm;
  entry.id = device.id;
  id_cache_.push_back(entry);
}

bool PlaybackController::deviceByName(const String& name, SpotifyDeviceInfo& out,
                                      bool* online) const {
  String norm = Registries::normalizeDeviceName(name);
  for (const SpotifyDeviceInfo& device : devices_) {
    if (Registries::normalizeDeviceName(device.name) == norm) {
      out = device;
      if (online != nullptr) {
        *online = true;
      }
      return true;
    }
  }
  if (online != nullptr) {
    *online = false;
  }
  return false;
}

// resolve a device id from the live list or the cache
bool PlaybackController::deviceIdByName(const String& name, String& id) const {
  String norm = Registries::normalizeDeviceName(name);
  for (const SpotifyDeviceInfo& device : devices_) {
    if (Registries::normalizeDeviceName(device.name) == norm &&
        device.id.length() > 0) {
      id = device.id;
      return true;
    }
  }
  for (const CachedId& cached : id_cache_) {
    if (cached.norm == norm && cached.id.length() > 0) {
      id = cached.id;
      return true;
    }
  }
  return false;
}

// prefer the player that is already active when it matches the target
String PlaybackController::transportDeviceId() const {
  if (target_.id.length() > 0) {
    if (current_.valid && current_.device_id == target_.id) {
      return current_.device_id;
    }
    return target_.id;
  }
  if (current_.valid && current_.device_id.length() > 0) {
    return current_.device_id;
  }
  return target_.id;
}

String PlaybackController::commandDeviceId() const {
  // transport and setting commands follow the active playback device, whether
  // it is playing or paused. Only when no player state is known do they fall
  // back to the selected target.
  if (current_.valid && current_.device_id.length() > 0) {
    return current_.device_id;
  }
  return transportDeviceId();
}

String PlaybackController::commandDeviceName(const String& id) const {
  if (current_.valid && current_.device_id == id &&
      current_.device_name.length() > 0) {
    return current_.device_name;
  }
  if (target_.id == id && target_.name.length() > 0) {
    return target_.name;
  }
  return String();
}

void PlaybackController::logCommandRoute(const char* op, const String& id) const {
  const String name = commandDeviceName(id);
  log_->debug("PLAY", "command %s -> %s (%s)",
              op != nullptr ? op : "unknown",
              name.length() > 0 ? name.c_str() : "unknown", id.c_str());
}

// remember when a tag intent reached the HTTP stage
void PlaybackController::noteTagCommand(uint32_t tag_ms) {
  if (tag_ms == 0) {
    return;
  }
  last_tag_to_command_ms_ = millis() - tag_ms;
  ++latency_samples_;
}

// remember how long the worker took for the command
void PlaybackController::noteCommandResult(uint32_t result_ms) {
  last_command_to_result_ms_ = result_ms;
}

// remember how long the tag took to reach confirmed playback
void PlaybackController::noteTagPlaying(uint32_t tag_ms) {
  if (tag_ms == 0) {
    return;
  }
  last_tag_to_playing_ms_ = millis() - tag_ms;
}

bool PlaybackController::userDevice(const String& account, const String& label,
                                    SpotifyDeviceInfo& out) const {
  // prefer a device whose name matches the label
  String label_norm = Registries::normalizeDeviceName(label);
  if (label_norm.length() > 0) {
    for (const SpotifyDeviceInfo& device : devices_) {
      if (!device.restricted &&
          Registries::normalizeDeviceName(device.name) == label_norm) {
        out = device;
        return true;
      }
    }
    for (const SpotifyDeviceInfo& device : devices_) {
      if (!device.restricted &&
          Registries::normalizeDeviceName(device.name).indexOf(label_norm) >= 0) {
        out = device;
        return true;
      }
    }
  }

  // reduce the home assistant account to a searchable tail
  String account_text = account;
  account_text.trim();
  if (account_text.startsWith("media_player.")) {
    account_text = account_text.substring(13);
  }
  String tail = account_text;
  int cut = tail.lastIndexOf('_');
  if (cut >= 0) {
    tail = tail.substring(cut + 1);
  }
  int dot = tail.lastIndexOf('.');
  if (dot >= 0) {
    tail = tail.substring(dot + 1);
  }
  // fall back to the account tail, then the full account
  String tail_norm = Registries::normalizeDeviceName(tail);
  if (tail_norm.length() >= 3) {
    for (const SpotifyDeviceInfo& device : devices_) {
      if (!device.restricted &&
          Registries::normalizeDeviceName(device.name).indexOf(tail_norm) >= 0) {
        out = device;
        return true;
      }
    }
  }
  String account_norm = Registries::normalizeDeviceName(account_text);
  if (account_norm.length() > 0) {
    for (const SpotifyDeviceInfo& device : devices_) {
      if (!device.restricted &&
          Registries::normalizeDeviceName(device.name) == account_norm) {
        out = device;
        return true;
      }
    }
  }
  return false;
}

PlaybackController::Target PlaybackController::resolveTarget() const {
  Target target;
  if (!spotify_->configured()) {
    return target;
  }

  // when the owner has selected a device, that device is the only possible
  // target. An offline or missing device is reported as found-but-offline so
  // commands refuse with device.unavailable instead of falling back.
  int device = 0;
  bool repaired = false;
  if (SelectionStore::parseNumber(selections_->device(),
                                  Registries::kDeviceCount, device,
                                  repaired)) {
    String source;
    if (registries_->deviceUsed(device)) {
      source = registries_->deviceAt(device - 1).source;
      source.trim();
    }
    target.found = true;
    target.online = false;
    target.restricted = false;
    target.source = "device";
    target.name = source.length() > 0
                      ? source
                      : String("device ") + SelectionStore::canonical(device);
    if (source.length() > 0) {
      SpotifyDeviceInfo selected;
      bool online = false;
      if (deviceByName(source, selected, &online) && online) {
        target.name = selected.name;
        target.restricted = selected.restricted;
        if (!selected.restricted && selected.id.length() > 0) {
          target.online = true;
          target.id = selected.id;
        }
      }
    }
    return target;
  }

  // no device is selected: the selected user's player, then the last player
  int user = 0;
  bool repaired_user = false;
  if (SelectionStore::parseNumber(selections_->user(),
                                  Registries::kUserCount, user,
                                  repaired_user) &&
      registries_->userUsed(user)) {
    const UserRecord& record = registries_->userAt(user - 1);
    SpotifyDeviceInfo device;
    if (userDevice(record.account, record.label, device)) {
      target.found = true;
      target.online = true;
      target.restricted = device.restricted;
      target.name = device.name;
      target.id = device.id;
      target.source = "user";
      return target;
    }
  }

  // finally the player from the last session
  if (last_player_.length() > 0) {
    SpotifyDeviceInfo device;
    bool online = false;
    if (deviceByName(last_player_, device, &online)) {
      target.found = true;
      target.online = online;
      target.restricted = device.restricted;
      target.name = device.name;
      target.id = device.id;
      target.source = "last";
      return target;
    }
    String id;
    if (deviceIdByName(last_player_, id)) {
      target.found = true;
      target.online = false;
      target.name = last_player_;
      target.id = id;
      target.source = "last";
      return target;
    }
  }
  return target;
}

// true when the owner has selected a device slot, even if it is offline
bool PlaybackController::deviceSelected() const {
  StateGuard guard(__FILE__, __LINE__);
  int device = 0;
  bool repaired = false;
  return SelectionStore::parseNumber(selections_->device(),
                                     Registries::kDeviceCount, device,
                                     repaired);
}

// the selected source name, or a slot label when the slot is empty
String PlaybackController::selectedDeviceUnavailable() const {
  StateGuard guard(__FILE__, __LINE__);
  int device = 0;
  bool repaired = false;
  if (!SelectionStore::parseNumber(selections_->device(),
                                   Registries::kDeviceCount, device,
                                   repaired)) {
    return String("device.unavailable");
  }
  String name;
  if (registries_->deviceUsed(device)) {
    name = registries_->deviceAt(device - 1).source;
    name.trim();
  }
  if (name.length() == 0) {
    name = String("device ") + SelectionStore::canonical(device);
  }
  return String("device.unavailable: ") + name;
}

// when a device is selected, refuse any command aimed at another player
bool PlaybackController::selectionAllowsPlayer(const String& name,
                                               String& message) const {
  StateGuard guard(__FILE__, __LINE__);
  int device = 0;
  bool repaired = false;
  if (!SelectionStore::parseNumber(selections_->device(),
                                   Registries::kDeviceCount, device,
                                   repaired)) {
    // no device selected: the user's player is the allowed target
    return true;
  }
  String source;
  if (registries_->deviceUsed(device)) {
    source = registries_->deviceAt(device - 1).source;
    source.trim();
  }
  if (source.length() == 0) {
    message = String("device.unavailable: selected device slot ") +
              SelectionStore::canonical(device) + " has no player";
    return false;
  }
  if (Registries::normalizeDeviceName(name) !=
      Registries::normalizeDeviceName(source)) {
    message = String("device.unavailable: '") + name +
              "' is not the selected device (" + source + ")";
    return false;
  }
  SpotifyDeviceInfo selected;
  bool online = false;
  if (!deviceByName(source, selected, &online) || !online ||
      selected.restricted || selected.id.length() == 0) {
    message = String("device.unavailable: ") + source;
    return false;
  }
  return true;
}

void PlaybackController::detectTargetChange() {
  StateGuard guard(__FILE__, __LINE__);
  Target next = resolveTarget();
  // build a key that captures the target identity
  String key;
  if (next.found) {
    key = next.source + "|" + next.name + "|" + next.id + "|" +
          (next.online ? "1" : "0") + "|" + (next.restricted ? "1" : "0");
  } else {
    key = "none";
  }
  // update the target and announce a real change
  bool changed = key != target_key_;
  target_ = next;
  target_key_ = key;
  if (!changed) {
    return;
  }
  ++state_revision_;
  // a target change ends any no-target episode so it can log again later
  repeat_push_no_target_stage_ = 0;
  repeat_push_no_target_retry_ms_ = 0;
  repeat_push_no_target_logged_ = false;
  shuffle_no_target_stage_ = 0;
  shuffle_no_target_retry_ms_ = 0;
  shuffle_no_target_logged_ = false;
  if (target_.found) {
    log_->info("PLAY", "target %s (%s)", target_.name.c_str(),
               target_.online ? "online" : "offline");
  } else {
    log_->info("PLAY", "target none");
  }
  const bool external_active =
      current_.valid && current_.playing && current_.device_id.length() > 0 &&
      current_.device_id != target_.id;
  if (targetOnline()) {
    // adopt the selected device's reported volume only when it is the active
    // player; the external active device owns the stored volume otherwise
    if (!external_active) {
      for (const SpotifyDeviceInfo& device : devices_) {
        if (device.id == target_.id) {
          adoptVolume(device.volume_percent);
          break;
        }
      }
    }
    repeat_push_pending_ = true;
    repeat_push_retry_ms_ = 0;
    repeat_push_attempts_ = 0;
  }
  // changing the selected device takes the current session with it. A
  // selection-change refresh suppresses this once and issues its own command.
  if (suppress_target_transfer_once_) {
    suppress_target_transfer_once_ = false;
    log_->debug("PLAY", "target refresh: automatic transfer suppressed");
  } else if (!locked() && targetOnline() && current_.valid &&
             current_.device_id.length() > 0 && current_.device_id != target_.id &&
             (current_.playing || current_.track_name.length() > 0)) {
    if (requestTransfer(target_.id, true)) {
      // trust the transfer: show the selected device as the one now playing
      display_->setPlaybackState("playing");
      display_->setActivePlaybackDevice(String(), false);
      log_->info("PLAY", "moving the session to the new target '%s'",
                 target_.name.c_str());
    } else {
      // the worker slot is busy: keep the intent and retry instead of losing it
      latchPendingTransfer(target_.id, target_.name);
      log_->warn("PLAY", "session transfer to '%s' latched while busy",
                 target_.name.c_str());
    }
  }
  // the split line must follow the selection immediately, not the next poll
  updateActiveDisplayDevice();
}

void PlaybackController::maybeSendVolumeStep() {
  StateGuard guard(__FILE__, __LINE__);
  if (locked()) {
    return;
  }
  // wait until the worker is free
  if (!volume_step_pending_ || request_pending_ || spotify_->busy()) {
    return;
  }
  if (!commandDeviceAvailable()) {
    // no usable device: release the in-flight latch but keep the latest level
    // so it flushes as soon as a target returns
    volume_inflight_step_ = false;
    return;
  }
  if (rateLimited(millis())) {
    return;
  }
  const uint32_t now = millis();
  if (static_cast<int32_t>(volume_step_retry_ms_ - now) > 0) {
    return;
  }
  // send the queued step; the pending flag clears only on success
  const int percent = volume_step_percent_;
  const String device = commandDeviceId();
  if (requestVolume(device, percent)) {
    volume_inflight_step_ = true;
    volume_step_retry_ms_ = now + 5000;
    const String route = commandDeviceName(device);
    log_->info("PLAY", "volume step %d%% queued for '%s'", percent,
               route.length() > 0 ? route.c_str() : device.c_str());
  } else {
    volume_step_retry_ms_ = now + 2000;
  }
}

// store the volume Spotify reports for the engaged device. No threshold, no
// zero exclusion: a negative value means the device did not report one.
void PlaybackController::adoptVolume(int percent) {
  if (percent < 0) {
    return;
  }
  // do not let a poll race our own queued command or an active ramp
  if (volume_step_pending_ || volume_inflight_step_) {
    return;
  }
  if (buttons_ != nullptr && buttons_->volumeRampActive()) {
    return;
  }
  if (percent > 100) {
    percent = 100;
  }
  const float level = static_cast<float>(percent) / 100.0f;
  if (level == config_->config().stored_volume) {
    return;
  }
  // update RAM under the lock; the NVS write runs in flushDeferredWrites
  config_->setStoredVolumeLive(level);
  volume_save_pending_ = true;
  const String source = current_.valid && current_.device_name.length() > 0
                            ? current_.device_name
                            : target_.name;
  log_->debug("PLAY", "stored volume %.2f from device '%s'",
              static_cast<double>(level),
              source.length() > 0 ? source.c_str() : "unknown");
}

void PlaybackController::maybePushRepeat() {
  StateGuard guard(__FILE__, __LINE__);
  if (locked()) {
    return;
  }
  // notice a repeat change from config
  uint8_t repeat = config_->config().repeat;
  if (repeat != last_repeat_) {
    last_repeat_ = repeat;
    repeat_push_pending_ = true;
    repeat_push_retry_ms_ = 0;
    repeat_push_attempts_ = 0;
    repeat_push_no_target_stage_ = 0;
    repeat_push_no_target_retry_ms_ = 0;
    repeat_push_no_target_logged_ = false;
  }
  if (!repeat_push_pending_) {
    return;
  }
  const uint32_t now = millis();
  // keep the value latched while there is no target; back off and log once
  if (!commandDeviceAvailable()) {
    deferPushWithoutTarget("repeat", repeat_push_no_target_stage_,
                           repeat_push_no_target_retry_ms_,
                           repeat_push_no_target_logged_);
    return;
  }
  if (request_pending_ || spotify_->busy() || rateLimited(now)) {
    return;
  }
  if (static_cast<int32_t>(repeat_push_retry_ms_ - now) > 0) {
    return;
  }
  // queue the repeat state; the pending flag clears only on success
  const char* state = repeatStateName(repeat);
  const String device = commandDeviceId();
  if (requestRepeat(device, state)) {
    repeat_push_retry_ms_ = now + 5000;
    const String route = commandDeviceName(device);
    log_->info("PLAY", "repeat %s queued for '%s'", state,
               route.length() > 0 ? route.c_str() : device.c_str());
  } else {
    repeat_push_retry_ms_ = now + 5000;
  }
}

void PlaybackController::maybePushShuffle() {
  StateGuard guard(__FILE__, __LINE__);
  if (locked()) {
    return;
  }
  // react to a play mode change by latching the desired value
  uint8_t mode = config_->config().play_mode;
  if (mode != last_mode_ && !shuffle_push_pending_) {
    shuffle_push_pending_ = true;
    shuffle_push_from_config_ = true;
    shuffle_pending_mode_ = mode;
    shuffle_retry_ms_ = 0;
    shuffle_no_target_stage_ = 0;
    shuffle_no_target_retry_ms_ = 0;
    shuffle_no_target_logged_ = false;
    log_->info("PLAY", "play mode %u changed; shuffle push latched",
               static_cast<unsigned>(mode));
  }
  if (!shuffle_push_pending_) {
    return;
  }
  const uint32_t now = millis();
  // keep the mode latched while there is no target; back off and log once
  if (!commandDeviceAvailable()) {
    deferPushWithoutTarget("shuffle", shuffle_no_target_stage_,
                           shuffle_no_target_retry_ms_,
                           shuffle_no_target_logged_);
    return;
  }
  if (rateLimited(now) || request_pending_ || spotify_->busy()) {
    return;
  }
  // queue the shuffle state; the pending flag clears only on success
  if (static_cast<int32_t>(shuffle_retry_ms_ - now) > 0) {
    return;
  }
  if (request_pending_ || spotify_->busy()) {
    return;
  }
  const bool on = shuffle_pending_mode_ == 1;
  const String device = commandDeviceId();
  if (requestShuffle(device, on)) {
    shuffle_retry_ms_ = now + 5000;
    const String route = commandDeviceName(device);
    log_->info("PLAY", "shuffle %s queued for '%s'", on ? "on" : "off",
               route.length() > 0 ? route.c_str() : device.c_str());
  } else {
    shuffle_retry_ms_ = now + 5000;
  }
}

void PlaybackController::maybeHealth() {
  StateGuard guard(__FILE__, __LINE__);
  // health follows the transport result, not the last HTTP status code
  const bool token = spotify_->hasToken();
  const bool reachable = spotify_->transportHealthy();
  const bool unreachable = !reachable;
  // only touch the display when the health picture changes
  if (health_applied_ && unreachable == health_unreachable_ &&
      token == health_token_) {
    transport_ok_ = reachable;
    return;
  }
  health_applied_ = true;
  health_unreachable_ = unreachable;
  health_token_ = token;
  if (reachable) {
    if (!transport_ok_) {
      log_->info("PLAY", "Spotify reachable again");
    }
    transport_ok_ = true;
  } else {
    if (transport_ok_) {
      log_->warn("PLAY", "Spotify unreachable");
    }
    transport_ok_ = false;
  }
  display_->setSpotifyUnreachable(unreachable, token);
}

void PlaybackController::maybeAuthNotice() {
  StateGuard guard(__FILE__, __LINE__);
  // notify once when spotify rejects the token
  if (spotify_->authRejected()) {
    if (!auth_notified_) {
      auth_notified_ = true;
      last_error_ = spotify_->lastError();
      notifications_->emit("spotify.auth_error", last_error_.c_str());
      log_->error("PLAY", "Spotify authentication failed: %s",
                  last_error_.c_str());
    }
  } else {
    auth_notified_ = false;
  }
}

void PlaybackController::updateActiveDisplayDevice() {
  CrashBreadcrumb::Guard crumb("display_active", "main");
  const bool have_player_device =
      current_.valid && current_.playing && current_.device_id.length() > 0;
  bool active_differs = false;
  if (have_player_device) {
    if (target_.id.length() > 0) {
      active_differs = current_.device_id != target_.id;
    } else if (target_.found && target_.name.length() > 0) {
      active_differs =
          Registries::normalizeDeviceName(current_.device_name) !=
          Registries::normalizeDeviceName(target_.name);
    }
  }
  String active_name;
  if (active_differs) {
    active_name = current_.device_name.length() > 0 ? current_.device_name
                                                    : current_.device_id;
    // prefer the device alias so the screen matches the Devices tab
    if (registries_ != nullptr) {
      for (int i = 0; i < Registries::kDeviceCount; ++i) {
        const DeviceRecord record = registries_->deviceAt(i);
        if (record.source[0] != '\0' && active_name == record.source) {
          active_name = record.displayName();
          break;
        }
      }
    }
  }
  display_->setActivePlaybackDevice(active_name, active_differs);
}

void PlaybackController::applyPlayerState(const SpotifyPlayerState& state) {
  ++state_revision_;
  current_ = state;
  bool playing = state.valid && state.playing;
  // clear the transient command status once the player confirms the outcome
  if (state.valid) {
    if (status_kind_ == 1 && playing) {
      // confirm on the intended device, not an older player still reporting
      String expected = job_.kind == JobKind::Play ? job_.target_id : target_.id;
      if (expected.length() == 0 || state.device_id.length() == 0 ||
          state.device_id == expected) {
        clearTransientStatus(1);
      }
    } else if (status_kind_ == 2 && !playing) {
      clearTransientStatus(2);
    } else if (status_kind_ == 3 && target_.id.length() > 0 &&
               state.device_id == target_.id) {
      clearTransientStatus(3);
    } else if (status_kind_ == 4) {
      String player;
      bool online = false;
      if (selectedUserPlayer(player, online) && online &&
          Registries::normalizeDeviceName(state.device_name) ==
              Registries::normalizeDeviceName(player)) {
        clearTransientStatus(4);
      }
    }
  }
  
  
  
  // tell the buttons service about real playback changes
  if (state.valid) {
    if (!real_state_seen_ || playing != last_real_playing_) {
      real_state_seen_ = true;
      last_real_playing_ = playing;
      if (buttons_ != nullptr) {
        buttons_->noteRealPlayback(playing);
      }
    }
  }
  // push the new state to the display and led
  display_->setPlaybackState(!state.valid ? "stopped"
                                          : (playing ? "playing" : "paused"));
  if (state.valid) {
    const uint32_t shuffle_now = millis();
    if (shuffle_toggle_pending_) {
      const bool matches =
          (shuffle_toggle_state_ == 0 && !state.shuffle) ||
          (shuffle_toggle_state_ != 0 && state.shuffle);
      if (matches) {
        shuffle_state_ = shuffle_toggle_state_;
        shuffle_toggle_pending_ = false;
      } else if (static_cast<int32_t>(shuffle_now - shuffle_toggle_until_) >= 0) {
        // the command did not take: revert to the derived state
        shuffle_toggle_pending_ = false;
        shuffle_state_ = state.shuffle ? 1 : 0;
      } else {
        shuffle_state_ = shuffle_toggle_state_;
      }
    } else {
      // shuffle is a plain on/off state
      shuffle_state_ = state.shuffle ? 1 : 0;
    }
    display_->setShuffleState(shuffle_state_);
    led_->setShuffleState(shuffle_state_);
    // follow the player's repeat state when no local push is pending and no
    // local change is waiting to be latched
    if (!repeat_push_pending_ &&
        config_->config().repeat == last_repeat_ &&
        state.repeat.length() > 0) {
      const uint8_t actual_repeat = repeatValueFromState(state.repeat);
      if (actual_repeat != config_->config().repeat) {
        config_->setRepeatLive(actual_repeat);
        last_repeat_ = actual_repeat;
        log_->debug("PLAY", "repeat adopted from player: %s",
                    repeatStateName(actual_repeat));
      }
    }
  }
  String text;
  if (state.valid && state.track_name.length() > 0) {
    text = state.track_name;
    if (state.artist_name.length() > 0) {
      text += " - ";
      text += state.artist_name;
    }
  }
  // keep the last known song on screen when a poll reports nothing; the next
  // poll with a track replaces it
  if (text.length() > 0) {
    display_->setNowPlaying(text);
  }
  display_->setPlaybackProgress(state.progress_ms, state.duration_ms);
  led_->setPlaybackProgress(state.progress_ms, state.duration_ms, playing);
  led_->setPlaybackPlaying(playing);

  // the status screen shows the selected target and the actual playing device
  // when an external session is active on a different device
  updateActiveDisplayDevice();
  // external playback can arm the seasonal pattern just like a cartridge
  syncExternalCartridge(state);

  // track the last played player after a job starts
  if (record_pending_) {
    uint32_t now = millis();
    if (!state.valid || !state.playing ||
        state.device_id != record_device_id_) {
      record_confirmed_ms_ = 0;
      if (now - record_started_ms_ > 120000UL) {
        record_pending_ = false;
        log_->info("PLAY", "last-played record abandoned: never confirmed");
      }
    } else {
      if (record_confirmed_ms_ == 0) {
        record_confirmed_ms_ = now;
        log_->debug("PLAY", "last-played '%s' confirmed",
                    record_device_name_.c_str());
      }
      if (!record_done_ &&
          (now - record_confirmed_ms_) >= kRecordPlayingMs) {
        record_done_ = true;
        record_pending_ = false;
        last_player_ = record_device_name_;
        last_playlist_ = record_playlist_;
        last_recorded_ms_ = now;
        // the nvs write runs after the state lock is released
        save_record_pending_ = true;
        log_->info("PLAY", "last played recorded: '%s' / '%s'",
                   last_player_.c_str(), last_playlist_.c_str());
      }
    }
  }

  // adopt the active device's reported volume on the normal poll, whether it
  // is the selected target or an external player
  if (state.valid && state.volume_percent >= 0) {
    adoptVolume(state.volume_percent);
  }
}

// run deferred nvs writes outside the shared lock
void PlaybackController::flushDeferredWrites() {
  bool save = false;
  bool save_volume = false;
  float volume = 0.0f;
  {
    StateGuard guard(__FILE__, __LINE__);
    save = save_record_pending_;
    save_record_pending_ = false;
    save_volume = volume_save_pending_;
    volume_save_pending_ = false;
    volume = config_->config().stored_volume;
  }
  if (save) {
    saveLastPlayed();
  }
  if (save_volume) {
    config_->setStoredVolume(volume);
  }
}

void PlaybackController::advanceJobAfterPlayer(const SpotifyPlayerState& state) {
  // a superseded command must not keep retrying or apply its result
  if (job_.kind != JobKind::None && job_.gen != command_gen_) {
    finishJob();
    return;
  }
  if (job_.kind == JobKind::Play) {
    if (job_.step == JobStep::PauseOthersResult) {
      if (state.valid && state.playing && state.device_id.length() > 0 &&
          state.device_id != job_.target_id) {
        if (requestPause(state.device_id)) {
          job_.step = JobStep::PauseOtherResult;
          log_->info("PLAY", "pausing other player '%s' before starting on '%s'",
                     state.device_name.c_str(), job_.target_name.c_str());
          return;
        }
      }
      job_.step = JobStep::StartTransfer;
      return;
    }
    // wait for the source to take the session
    if (job_.step == JobStep::WaitSourceResult) {
      if (static_cast<int32_t>(millis() - job_.deadline) >= 0) {
        failSource();
        return;
      }
      if (state.valid && job_.target_id.length() > 0 &&
          state.device_id == job_.target_id) {
        log_->info("PLAY", "source '%s' took the session",
                   job_.source_name.c_str());
        job_.step = JobStep::StartShuffle;
      } else {
        job_.next_ms = millis() + 1000;
      }
      return;
    }
    if (job_.step == JobStep::WaitPlayingResult) {
      if (state.valid && state.playing && state.device_id == job_.target_id) {
        log_->info("PLAY", "playback confirmed on '%s'",
                   job_.target_name.c_str());
        noteTagPlaying(job_.tag_ms);
        finishJob();
        return;
      }
      if (static_cast<int32_t>(millis() - job_.deadline) >= 0 ||
          job_.play_attempts >= kPlayMaxAttempts) {
        notifications_->emit("play.start_failed", job_.target_name.c_str());
        last_error_ = String("play did not start on ") + job_.target_name;
        log_->warn("PLAY", "playback did not start on '%s' after %u attempts",
                   job_.target_name.c_str(),
                   static_cast<unsigned>(job_.play_attempts));
        display_->setPlaybackState(playbackStateLabel());
        finishJob();
        return;
      }
      if (static_cast<int32_t>(millis() - job_.command_ms) >= 1000) {
        // the command was sent but the player is not playing; resend to the
        // same target and keep the job alive
        log_->warn("PLAY",
                   "play not confirmed on '%s'; retrying (%u/%u)",
                   job_.target_name.c_str(),
                   static_cast<unsigned>(job_.play_attempts + 1),
                   static_cast<unsigned>(kPlayMaxAttempts));
        job_.step = JobStep::StartPlay;
        job_.play_sent = false;
        job_.next_ms = millis();
      } else {
        job_.next_ms = millis() + 500;
      }
      return;
    }
  } else if (job_.kind == JobKind::Transfer &&
             job_.step == JobStep::WaitSourceResult) {
    // finish the transfer once the source takes over
    if (static_cast<int32_t>(millis() - job_.deadline) >= 0) {
      failSource();
      return;
    }
    if (state.valid && job_.target_id.length() > 0 &&
        state.device_id == job_.target_id) {
      log_->info("PLAY", "source '%s' took the session",
                 job_.source_name.c_str());
      finishJob();
    } else {
      job_.next_ms = millis() + 1000;
    }
  }
}

void PlaybackController::handleSpotifyResult(const SpotifyResult& result) {
  StateGuard guard(__FILE__, __LINE__);
  request_pending_ = false;
  poll_cancel_logged_ = false;
  last_result_op_ = result.op;
  last_result_ok_ = result.ok;
  last_result_error_ = result.error;
  last_result_ms_ = millis();

  // one line per API call: trigger, queue wait, HTTP exchange, parse time and
  // how long the apply waited for the owner loop
  {
    const uint32_t apply_wait =
        result.ready_ms != 0 ? millis() - result.ready_ms : 0;
    const uint32_t parse_ms =
        result.duration_ms > result.http_ms ? result.duration_ms - result.http_ms
                                            : 0;
    const uint32_t total =
        result.queue_ms + result.duration_ms + apply_wait;
    log_->info("API",
               "%s %s q=%lu http=%lu parse=%lu apply=%lu total=%lu st=%d %s",
               opName(result.op),
               result.from_change ? "change" : "timer",
               static_cast<unsigned long>(result.queue_ms),
               static_cast<unsigned long>(result.http_ms),
               static_cast<unsigned long>(parse_ms),
               static_cast<unsigned long>(apply_wait),
               static_cast<unsigned long>(total), result.status,
               result.ok ? "ok" : "failed");
  }

  if (!result.ok && result.transport && result.status == 429) {
    noteRateLimit(result.retry_after);
  }
  // command timing for the latency counters
  if (result.op == SpotifyOp::Resume && pending_resume_tag_ms_ != 0) {
    noteTagCommand(pending_resume_tag_ms_);
    noteCommandResult(result.duration_ms);
    pending_resume_tag_ms_ = 0;
  } else if (result.op == SpotifyOp::Pause ||
             result.op == SpotifyOp::Next ||
             result.op == SpotifyOp::Previous ||
             result.op == SpotifyOp::Seek ||
             result.op == SpotifyOp::SetVolume) {
    noteCommandResult(result.duration_ms);
  }

  // route the result to the matching handler
  switch (result.op) {
    case SpotifyOp::FetchDevices:
      onDevices(result);
      return;
    case SpotifyOp::FetchPlayer:
      onPlayer(result);
      return;
    case SpotifyOp::FetchPlaylistName:
      onPlaylistName(result);
      return;
    case SpotifyOp::SetVolume:
      requestImmediatePoll();
      if (result.ok) {
        ++volume_pushes_;
        volume_step_pending_ = false;
        volume_step_retry_ms_ = 0;
        volume_step_attempts_ = 0;
        volume_inflight_step_ = false;
        log_->info("PLAY", "volume command ok");
      } else {
        volume_inflight_step_ = false;
        ++volume_step_attempts_;
        notifications_->emit("play.refused", target_.name.c_str());
        if (volume_step_attempts_ >= kVolumeMaxAttempts) {
          // stop retrying so the pending level cannot block forever; the next
          // poll reverts the stored level to what the player reports
          volume_step_pending_ = false;
          volume_step_retry_ms_ = 0;
          volume_step_attempts_ = 0;
          log_->warn("PLAY",
                     "volume command cancelled after %u failed attempts: %s",
                     static_cast<unsigned>(kVolumeMaxAttempts),
                     result.error.c_str());
        } else {
          volume_step_retry_ms_ = millis() + 5000;
          log_->warn("PLAY", "volume command failed (%u/%u): %s",
                     static_cast<unsigned>(volume_step_attempts_),
                     static_cast<unsigned>(kVolumeMaxAttempts),
                     result.error.c_str());
        }
      }
      return;
    case SpotifyOp::SetRepeat:
      requestImmediatePoll();
      if (result.ok) {
        repeat_push_pending_ = false;
        repeat_push_retry_ms_ = 0;
        repeat_push_attempts_ = 0;
        repeat_push_no_target_stage_ = 0;
        repeat_push_no_target_retry_ms_ = 0;
        repeat_push_no_target_logged_ = false;
        log_->info("PLAY", "repeat command ok");
      } else if (++repeat_push_attempts_ >= kRepeatMaxAttempts) {
        // stop a transport-stuck repeat from monopolizing the worker and
        // blocking the periodic poll; put the icon back on the real state
        repeat_push_pending_ = false;
        repeat_push_retry_ms_ = 0;
        repeat_push_no_target_stage_ = 0;
        repeat_push_no_target_retry_ms_ = 0;
        repeat_push_no_target_logged_ = false;
        revertRepeatFromPlayer();
        notifications_->emit("play.refused", target_.name.c_str());
        log_->warn("PLAY",
                   "repeat command cancelled after %u failed attempts: %s",
                   static_cast<unsigned>(repeat_push_attempts_),
                   result.error.c_str());
        repeat_push_attempts_ = 0;
      } else {
        repeat_push_retry_ms_ = millis() + 5000;
        notifications_->emit("play.refused", target_.name.c_str());
        log_->warn("PLAY", "repeat command failed (%u/%u): %s",
                   static_cast<unsigned>(repeat_push_attempts_),
                   static_cast<unsigned>(kRepeatMaxAttempts),
                   result.error.c_str());
      }
      return;
    case SpotifyOp::SetShuffle:
      requestImmediatePoll();
      if (job_.kind == JobKind::Play && job_.step == JobStep::ShuffleResult) {
        onJobCommand(result);
      } else if (result.ok) {
        // only a confirmed queue changes the mode the controller remembers
        if (shuffle_push_from_config_) {
          last_mode_ = shuffle_pending_mode_;
        }
        shuffle_push_pending_ = false;
        shuffle_push_from_config_ = false;
        shuffle_retry_ms_ = 0;
        shuffle_no_target_stage_ = 0;
        shuffle_no_target_retry_ms_ = 0;
        shuffle_no_target_logged_ = false;
        log_->info("PLAY", "shuffle command ok");
      } else {
        shuffle_retry_ms_ = millis() + 5000;
        notifications_->emit("play.refused", target_.name.c_str());
        log_->warn("PLAY", "shuffle command failed: %s", result.error.c_str());
      }
      return;
    case SpotifyOp::Pause:
      if (job_.kind == JobKind::Play && job_.step == JobStep::PauseOtherResult) {
        onJobCommand(result);
      } else {
        onCommand(result);
      }
      return;
    case SpotifyOp::Transfer:
    case SpotifyOp::PlayContext:
      onJobCommand(result);
      return;
    default:
      onCommand(result);
      return;
  }
}

void PlaybackController::onDevices(const SpotifyResult& result) {
  CrashBreadcrumb::Guard crumb("play_devices", "main");
  ++state_revision_;
  devices_last_ms_ = millis();
  // keep the last known devices on error
  if (!result.ok) {
    if (result.attempted) {
      onTransportResult(result.transport);
    }
    devices_error_ = result.error;
    last_error_ = String("device refresh: ") + result.error;
    if (result.error.indexOf("superseded") >= 0) {
      // a user command overtook the periodic poll: expected, no line
      log_->debug("PLAY", "device refresh failed: %s", result.error.c_str());
    } else {
      log_->warn("PLAY", "device refresh failed: %s", result.error.c_str());
    }
    return;
  }
  onTransportResult(true);
  // replace the device list and cache the ids
  devices_ = result.devices;
  devices_valid_ = true;
  devices_error_.clear();
  ++device_refreshes_;
  for (const SpotifyDeviceInfo& device : devices_) {
    rememberDevice(device);
  }
  String names;
  for (const SpotifyDeviceInfo& device : devices_) {
    if (names.length() > 0) {
      names += ", ";
    }
    names += device.name;
  }
  log_->debug("PLAY", "device refresh: %u available (%s)",
              static_cast<unsigned>(devices_.size()),
              names.length() > 0 ? names.c_str() : "none");
  last_error_.clear();
}

void PlaybackController::onPlayer(const SpotifyResult& result) {
  last_poll_ms_ = millis();
  if (result.ok && startup_login_status_) {
    startup_login_status_ = false;
    display_->setCommandStatus("");
  }
  // keep the last player state on error
  if (!result.ok) {
    if (result.attempted) {
      onTransportResult(result.transport);
    }
    poll_error_ = result.error;
    last_error_ = String("player poll: ") + result.error;
    if (result.error.indexOf("superseded") >= 0) {
      log_->debug("PLAY", "player poll failed: %s", result.error.c_str());
    } else {
      log_->warn("PLAY", "player poll failed: %s", result.error.c_str());
    }
    return;
  }
  onTransportResult(true);
  // apply the new player state and advance the job
  ++polls_;
  poll_error_.clear();
  applyPlayerState(result.player);
  last_error_.clear();
  rate_limit_notified_ = false;
  advanceJobAfterPlayer(result.player);
}

void PlaybackController::onPlaylistName(const SpotifyResult& result) {
  CrashBreadcrumb::Guard crumb("playlist_result", "main");
  // a result for an older context must not overwrite the current name
  if (result.context_uri.length() == 0 ||
      result.context_uri != external_context_uri_) {
    log_->debug("PLAY", "stale context name result ignored");
    return;
  }
  if (!result.ok) {
    external_context_pending_ = false;
    external_context_failed_ = true;
    external_context_retry_ms_ = millis() + 30000;
    external_cartridge_name_ = "";
    led_->clearActiveCartridge();
    log_->debug("PLAY", "context name fetch failed for '%s': %s",
                external_context_uri_.c_str(), result.error.c_str());
    return;
  }
  external_context_pending_ = false;
  external_context_failed_ = false;
  external_context_name_ = result.display_name;
  applyExternalCartridge(external_context_name_);
  log_->debug("PLAY", "external context '%s' resolved to '%s'",
              external_context_uri_.c_str(), external_context_name_.c_str());
}

void PlaybackController::syncExternalCartridge(const SpotifyPlayerState& state) {
  CrashBreadcrumb::Guard crumb("cartridge_sync", "main");
  // only the playlist/context name can arm a seasonal egg; the track and
  // artist names are deliberately ignored
  const bool playing = state.valid && state.playing;
  if (!playing) {
    // stop: clear once on the falling edge, even if the tag path set the name
    if (external_context_playing_ || external_context_pending_ ||
        external_cartridge_name_.length() > 0) {
      external_context_playing_ = false;
      external_context_uri_ = "";
      external_context_name_ = "";
      external_context_pending_ = false;
      external_context_failed_ = false;
      external_context_retry_ms_ = 0;
      external_cartridge_name_ = "";
      led_->clearActiveCartridge();
    }
    return;
  }

  external_context_playing_ = true;
  const String& uri = state.context_uri;
  if (uri.length() == 0) {
    if (external_context_uri_.length() > 0 || external_context_pending_ ||
        external_cartridge_name_.length() > 0) {
      external_context_uri_ = "";
      external_context_name_ = "";
      external_context_pending_ = false;
      external_context_failed_ = false;
      external_context_retry_ms_ = 0;
      external_cartridge_name_ = "";
      led_->clearActiveCartridge();
    }
    return;
  }

  if (uri != external_context_uri_) {
    // a new context resets the one cached name
    const bool had_previous = external_context_uri_.length() > 0;
    external_context_uri_ = uri;
    external_context_name_ = "";
    external_context_pending_ = false;
    external_context_failed_ = false;
    external_context_retry_ms_ = 0;

    // every cartridge the device already knows resolves without a request
    bool matched = false;
    if (slots_ != nullptr) {
      for (int i = 0; i < slots_->count(); ++i) {
        const SlotRecord record = slots_->at(i);
        if (record.playlist[0] != '\0' &&
            strcmp(record.playlist, uri.c_str()) == 0) {
          external_context_name_ = String(record.name);
          matched = true;
          break;
        }
      }
    }
    if (matched && external_context_name_.length() > 0) {
      applyExternalCartridge(external_context_name_);
      return;
    }

    if (uri.startsWith("spotify:playlist:")) {
      // do not leave the previous seasonal pattern on an unresolved context
      if (had_previous) {
        external_cartridge_name_ = "";
        led_->clearActiveCartridge();
      }
      external_context_pending_ = true;
      maybeFetchContextName();
    } else {
      // album, artist, show or a non-matching context: no seasonal name
      external_context_failed_ = true;
      external_cartridge_name_ = "";
      led_->clearActiveCartridge();
    }
    return;
  }

  // a seasonal name deferred for memory is retried on the next poll
  if (external_cartridge_name_.length() == 0 && !external_context_pending_ &&
      !external_context_failed_ && slots_ != nullptr) {
    for (int i = 0; i < slots_->count(); ++i) {
      const SlotRecord record = slots_->at(i);
      if (record.playlist[0] != '\0' &&
          strcmp(record.playlist, uri.c_str()) == 0) {
        external_context_name_ = String(record.name);
        applyExternalCartridge(external_context_name_);
        break;
      }
    }
  }

  // the same context can retry a fetch that the heap floor or a busy worker
  // postponed; a failed fetch is not retried for this context
  if (external_context_pending_ && !external_context_failed_) {
    maybeFetchContextName();
  }
}

void PlaybackController::maybeFetchContextName() {
  if (!external_context_pending_ || external_context_failed_ ||
      external_context_uri_.length() == 0) {
    return;
  }
  const uint32_t now = millis();
  if (static_cast<int32_t>(now - external_context_retry_ms_) < 0) {
    return;
  }
  // retry later rather than adding a request under the heap floor
  if (!MemoryGuard::hasHeadroom()) {
    // ask the worker to give the TLS buffers back, then retry the context
    spotify_->requestDropCaches();
    external_context_retry_ms_ = now + 5000;
    return;
  }
  if (rateLimited(now)) {
    return;
  }
  if (spotify_ == nullptr || !spotify_->configured() ||
      !spotify_->hasSessionToken() || spotify_->busy()) {
    return;
  }
  if (request_pending_) {
    return;
  }
  if (!spotify_->startFetchPlaylistName(external_context_uri_)) {
    external_context_retry_ms_ = now + 2000;
    return;
  }
  // one in-flight fetch per context; results carry the uri back
  external_context_retry_ms_ = now + 2000;
}

void PlaybackController::applyExternalCartridge(const String& name) {
  if (name == external_cartridge_name_) {
    return;
  }
  // seasonal name detection allocates several Strings; defer below the floor
  if (!MemoryGuard::hasHeadroom()) {
    log_->debug("PLAY", "seasonal cartridge deferred: low heap");
    return;
  }
  external_cartridge_name_ = name;
  if (name.length() > 0) {
    led_->setActiveCartridge(name);
  } else {
    led_->clearActiveCartridge();
  }
}

// track the transport failure streak and arm the next poll
void PlaybackController::onTransportResult(bool ok) {
  if (ok) {
    transport_fail_streak_ = 0;
    next_poll_ms_ = 0;
    return;
  }
  if (transport_fail_streak_ < 3) {
    ++transport_fail_streak_;
  }
  uint32_t backoff = 30000;
  if (transport_fail_streak_ >= 3) {
    backoff = 120000;
  } else if (transport_fail_streak_ == 2) {
    backoff = 60000;
  }
  next_poll_ms_ = millis() + backoff;
  log_->debug("PLAY", "transport failure streak %lu; next poll in %lu s",
              static_cast<unsigned long>(transport_fail_streak_),
              static_cast<unsigned long>(backoff / 1000));
}

void PlaybackController::onCommand(const SpotifyResult& result) {
  // every action pulls fresh state out of cycle, whether it succeeded or not
  requestImmediatePoll();
  if (result.ok) {
    // the pause request itself confirms the stop; don't wait for the next
    // player poll before clearing the status text
    if (result.op == SpotifyOp::Pause && status_kind_ == 2) {
      clearTransientStatus(2);
    }
    log_->info("PLAY", "%s command ok", opName(result.op));
    return;
  }
  if (result.op == SpotifyOp::Pause) {
    clearTransientStatus(2);
  } else if (result.op == SpotifyOp::Resume ||
             result.op == SpotifyOp::PlayContext) {
    // a failed plain resume or play clears "Starting..." and reverts the screen
    clearTransientStatus(1);
    display_->setPlaybackState(playbackStateLabel());
  } else if (result.op == SpotifyOp::Transfer) {
    clearTransientStatus(3);
    display_->setPlaybackState(playbackStateLabel());
  }
  if (result.op == SpotifyOp::Next || result.op == SpotifyOp::Previous ||
      result.op == SpotifyOp::Seek || result.op == SpotifyOp::Resume ||
      result.op == SpotifyOp::Pause || result.op == SpotifyOp::Transfer) {
    notifications_->emit("play.refused", target_.name.c_str());
  }
  log_->warn("PLAY", "%s command failed: %s", opName(result.op),
             result.error.c_str());
}

void PlaybackController::onJobCommand(const SpotifyResult& result) {
  // job steps also pull state out of cycle after each command
  requestImmediatePoll();
  // a superseded command must not keep retrying or apply its result
  if (job_.kind != JobKind::None && job_.gen != command_gen_) {
    finishJob();
    return;
  }
  // fall back for results without a job
  if (job_.kind == JobKind::None) {
    onCommand(result);
    return;
  }
  switch (job_.step) {
    case JobStep::PauseOtherResult:
      job_.step = JobStep::StartTransfer;
      return;
    case JobStep::TransferResult:
      // wait for the source after a transfer
      if (result.ok) {
        job_.step = JobStep::WaitSource;
        job_.deadline = millis() + kSourceWaitMs;
        job_.next_ms = millis() + 1000;
        log_->info("PLAY", "transfer sent to '%s'",
                   job_.source_name.c_str());
      } else if (job_.ghost) {
        log_->warn("PLAY",
                   "ghost transfer to '%s' returned an error (%s); still "
                   "waiting for the source",
                   job_.source_name.c_str(), result.error.c_str());
        job_.step = JobStep::WaitSource;
        job_.deadline = millis() + kSourceWaitMs;
        job_.next_ms = millis() + 1000;
      } else {
        notifications_->emit("play.transfer_refused", job_.source_name.c_str());
        last_error_ = String("transfer refused: ") + result.error;
        clearTransientStatus(3);
        display_->setPlaybackState(playbackStateLabel());
        log_->warn("PLAY", "transfer to '%s' refused: %s",
                   job_.source_name.c_str(), result.error.c_str());
        finishJob();
      }
      return;
    case JobStep::ShuffleResult:
      if (job_.play_sent) {
        job_.step = JobStep::WaitPlaying;
        if (job_.deadline == 0) {
          job_.deadline = millis() + kPlayingWaitMs;
        }
        job_.next_ms = millis() + (job_.fast ? 400 : 2500);
      } else {
        job_.step = JobStep::StartPlay;
      }
      return;
    case JobStep::PlayResult:
      if (!result.ok) {
        // a one-call play can fail when the device is asleep; retry once
        // through the original transfer path before reporting a refusal
        if (job_.fast && !job_.fast_fallback) {
          job_.fast = false;
          job_.fast_fallback = true;
          job_.play_sent = false;
          job_.shuffle_sent = false;
          job_.step = JobStep::PauseOthers;
          last_error_ = String("one-call play failed: ") + result.error;
          log_->warn("PLAY",
                     "one-call play on '%s' failed (%s); falling back to the "
                     "transfer path",
                     job_.target_name.c_str(), result.error.c_str());
          return;
        }
        notifications_->emit("play.refused", job_.target_name.c_str());
        last_error_ = String("play refused: ") + result.error;
        log_->warn("PLAY", "play context refused on '%s': %s",
                   job_.target_name.c_str(), result.error.c_str());
        display_->setPlaybackState(playbackStateLabel());
        finishJob();
      } else {
        job_.result_ms = millis();
        noteCommandResult(result.duration_ms);
        record_pending_ = true;
        record_done_ = false;
        record_device_name_ = job_.target_name;
        record_device_id_ = job_.target_id;
        record_playlist_ = job_.playlist;
        record_started_ms_ = millis();
        record_confirmed_ms_ = 0;
        // apply shuffle after the play call so it never delays the start
        if (job_.fast && job_.mode == 1 && !job_.shuffle_sent) {
          job_.step = JobStep::StartShuffle;
          return;
        }
        job_.step = JobStep::WaitPlaying;
        job_.deadline = millis() + kPlayingWaitMs;
        job_.next_ms = millis() + (job_.fast ? 400 : 1000);
        log_->info("PLAY",
                   "play context sent to '%s'; waiting up to %lu s for playing",
                   job_.target_name.c_str(),
                   static_cast<unsigned long>(kPlayingWaitMs / 1000));
      }
      return;
    default:
      onCommand(result);
      return;
  }
}

// request helpers refuse while the worker is busy
bool PlaybackController::requestDevices() {
  if (request_pending_ || spotify_->busy()) {
    return false;
  }
  if (!spotify_->startFetchDevices()) {
    return false;
  }
  request_pending_ = true;
  request_op_ = SpotifyOp::FetchDevices;
  return true;
}

bool PlaybackController::requestPlayer() {
  if (request_pending_ || spotify_->busy()) {
    return false;
  }
  // a poll demanded by a command or state change is tagged as a change; the
  // periodic cadence stays a timer poll
  const bool from_change = poll_from_change_;
  poll_from_change_ = false;
  spotify_->setNextChange(from_change);
  if (!spotify_->startFetchPlayer()) {
    return false;
  }
  request_pending_ = true;
  request_op_ = SpotifyOp::FetchPlayer;
  return true;
}

bool PlaybackController::requestTransfer(const String& device_id, bool play) {
  if (request_pending_ || spotify_->busy()) {
    return false;
  }
  if (!spotify_->startTransfer(device_id, play)) {
    return false;
  }
  request_pending_ = true;
  request_op_ = SpotifyOp::Transfer;
  ++transfers_;
  return true;
}

bool PlaybackController::requestPlayContext(const String& device_id,
                                            const String& uri) {
  if (request_pending_ || spotify_->busy()) {
    return false;
  }
  if (!spotify_->startPlayContext(device_id, uri)) {
    return false;
  }
  request_pending_ = true;
  request_op_ = SpotifyOp::PlayContext;
  ++plays_;
  return true;
}

bool PlaybackController::requestPlayContextAt(const String& device_id,
                                              const String& uri,
                                              long position_ms) {
  if (request_pending_ || spotify_->busy()) {
    return false;
  }
  if (!spotify_->startPlayContextAt(device_id, uri, position_ms)) {
    return false;
  }
  request_pending_ = true;
  request_op_ = SpotifyOp::PlayContext;
  ++plays_;
  return true;
}

// transport requests for the target player
bool PlaybackController::requestResume(const String& device_id) {
  if (request_pending_ || spotify_->busy()) {
    return false;
  }
  logCommandRoute("play", device_id);
  if (!spotify_->startResume(device_id)) {
    return false;
  }
  request_pending_ = true;
  request_op_ = SpotifyOp::Resume;
  return true;
}

bool PlaybackController::requestPause(const String& device_id) {
  if (request_pending_ || spotify_->busy()) {
    return false;
  }
  logCommandRoute("pause", device_id);
  if (!spotify_->startPause(device_id)) {
    return false;
  }
  request_pending_ = true;
  request_op_ = SpotifyOp::Pause;
  return true;
}

// skip requests for the target player
bool PlaybackController::requestNext(const String& device_id) {
  if (request_pending_ || spotify_->busy()) {
    return false;
  }
  logCommandRoute("next", device_id);
  if (!spotify_->startNext(device_id)) {
    return false;
  }
  request_pending_ = true;
  request_op_ = SpotifyOp::Next;
  return true;
}

bool PlaybackController::requestPrevious(const String& device_id) {
  if (request_pending_ || spotify_->busy()) {
    return false;
  }
  logCommandRoute("previous", device_id);
  if (!spotify_->startPrevious(device_id)) {
    return false;
  }
  request_pending_ = true;
  request_op_ = SpotifyOp::Previous;
  return true;
}

bool PlaybackController::requestSeek(const String& device_id,
                                     int position_ms) {
  if (request_pending_ || spotify_->busy()) {
    return false;
  }
  logCommandRoute("seek", device_id);
  if (!spotify_->startSeek(device_id, position_ms)) {
    return false;
  }
  request_pending_ = true;
  request_op_ = SpotifyOp::Seek;
  return true;
}

// setting requests for the target player
bool PlaybackController::requestVolume(const String& device_id, int percent) {
  if (request_pending_ || spotify_->busy()) {
    return false;
  }
  logCommandRoute("volume", device_id);
  if (!spotify_->startSetVolume(device_id, percent)) {
    return false;
  }
  request_pending_ = true;
  request_op_ = SpotifyOp::SetVolume;
  return true;
}

bool PlaybackController::requestShuffle(const String& device_id, bool on) {
  if (request_pending_ || spotify_->busy()) {
    return false;
  }
  logCommandRoute("shuffle", device_id);
  if (!spotify_->startSetShuffle(device_id, on)) {
    return false;
  }
  request_pending_ = true;
  request_op_ = SpotifyOp::SetShuffle;
  return true;
}

// repeat requests for the target player
bool PlaybackController::requestRepeat(const String& device_id,
                                       const String& state) {
  if (request_pending_ || spotify_->busy()) {
    return false;
  }
  logCommandRoute("repeat", device_id);
  if (!spotify_->startSetRepeat(device_id, state)) {
    return false;
  }
  request_pending_ = true;
  request_op_ = SpotifyOp::SetRepeat;
  return true;
}

void PlaybackController::tickJobs() {
  StateGuard guard(__FILE__, __LINE__);
  if (locked()) {
    return;
  }
  // wait until the worker is free and the backoff has passed
  if (job_.kind == JobKind::None || request_pending_ || spotify_->busy()) {
    return;
  }
  uint32_t now = millis();
  if (rateLimited(now)) {
    return;
  }
  switch (job_.step) {
    // ask for player state before touching other players
    case JobStep::PauseOthers:
      if (requestPlayer()) {
        job_.step = JobStep::PauseOthersResult;
      }
      return;
    // transfer the session, or warn for a ghost without an id
    case JobStep::StartTransfer:
      if (job_.ghost && job_.target_id.length() == 0) {
        log_->warn("PLAY",
                   "ghost attempt: no cached device id for '%s'; waiting %lu s "
                   "before warning",
                   job_.source_name.c_str(),
                   static_cast<unsigned long>(kSourceWaitMs / 1000));
        job_.step = JobStep::WaitSource;
        job_.deadline = now + kSourceWaitMs;
        job_.next_ms = now + 1000;
        return;
      }
      if (job_.target_id.length() == 0) {
        failSource();
        return;
      }
      if (requestTransfer(job_.target_id, false)) {
        job_.step = JobStep::TransferResult;
      }
      return;
    // poll until the source takes the session or time runs out
    case JobStep::WaitSource:
      if (static_cast<int32_t>(now - job_.deadline) >= 0) {
        failSource();
        return;
      }
      if (job_.target_id.length() == 0) {
        return;
      }
      if (static_cast<int32_t>(now - job_.next_ms) >= 0) {
        if (requestPlayer()) {
          job_.step = JobStep::WaitSourceResult;
        }
      }
      return;
    // the poll that was meant to advance the job never arrived
    case JobStep::WaitSourceResult:
      if (static_cast<int32_t>(now - job_.deadline) >= 0) {
        failSource();
        return;
      }
      if (static_cast<int32_t>(now - job_.next_ms) >= 0) {
        if (requestPlayer()) {
          job_.next_ms = now + 1000;
        }
      }
      return;
    // the poll that was meant to confirm playback never arrived
    case JobStep::WaitPlayingResult:
      if (static_cast<int32_t>(now - job_.deadline) >= 0) {
        notifications_->emit("play.start_failed", job_.target_name.c_str());
        last_error_ = String("play did not start on ") + job_.target_name;
        log_->warn("PLAY", "playback did not start on '%s'",
                   job_.target_name.c_str());
        display_->setPlaybackState(playbackStateLabel());
        finishJob();
        return;
      }
      if (static_cast<int32_t>(now - job_.next_ms) >= 0) {
        if (requestPlayer()) {
          job_.next_ms = now + (job_.fast ? 1000 : 2500);
        }
      }
      return;
    case JobStep::StartShuffle:
      job_.shuffle_sent = true;
      if (requestShuffle(commandDeviceId(), job_.mode == 1)) {
        job_.step = JobStep::ShuffleResult;
      } else {
        job_.step = job_.play_sent ? JobStep::WaitPlaying : JobStep::StartPlay;
      }
      return;
    // start the playlist, resuming at a stored position
    case JobStep::StartPlay: {
      if (job_.deadline == 0) {
        job_.deadline = now + kPlayingWaitMs;
      }
      if (job_.play_attempts >= kPlayMaxAttempts ||
          static_cast<int32_t>(now - job_.deadline) >= 0) {
        notifications_->emit("play.refused", job_.target_name.c_str());
        last_error_ = String("play command did not take on ") + job_.target_name;
        log_->warn("PLAY", "play command gave up on '%s' after %u attempts",
                   job_.target_name.c_str(),
                   static_cast<unsigned>(job_.play_attempts));
        display_->setPlaybackState(playbackStateLabel());
        finishJob();
        return;
      }
      if (static_cast<int32_t>(now - job_.next_ms) < 0) {
        return;
      }
      bool sent = false;
      if (job_.position_ms > 0) {
        sent = requestPlayContextAt(job_.target_id, job_.playlist,
                                    job_.position_ms);
      } else {
        sent = requestPlayContext(job_.target_id, job_.playlist);
      }
      if (sent) {
        ++job_.play_attempts;
        job_.command_ms = millis();
        job_.play_sent = true;
        noteTagCommand(job_.tag_ms);
        job_.step = JobStep::PlayResult;
      } else {
        // the slot is busy with a poll or another request; wait, never start
        // a different device or fail the tag immediately
        job_.next_ms = millis() + 500;
      }
      return;
    }
    // poll until playback starts or the wait expires
    case JobStep::WaitPlaying:
      if (static_cast<int32_t>(now - job_.deadline) >= 0) {
        notifications_->emit("play.start_failed", job_.target_name.c_str());
        last_error_ = String("play did not start on ") + job_.target_name;
        log_->warn("PLAY", "playback did not start on '%s'",
                   job_.target_name.c_str());
        display_->setPlaybackState(playbackStateLabel());
        finishJob();
        return;
      }
      if (static_cast<int32_t>(now - job_.next_ms) >= 0) {
        if (requestPlayer()) {
          job_.step = JobStep::WaitPlayingResult;
        }
      }
      return;
    default:
      return;
  }
}

// report that the source never took the session
void PlaybackController::failSource() {
  ++state_revision_;
  ++source_failures_;
  notifications_->emit("play.source_unavailable", job_.source_name.c_str());
  display_->showWarning(1);
  last_error_ = String("source unavailable: ") + job_.source_name;
  log_->warn("PLAY", "source '%s' did not take the session",
             job_.source_name.c_str());
  display_->setPlaybackState(playbackStateLabel());
  finishJob();
}

void PlaybackController::finishJob() {
  ++state_revision_;
  if (job_.kind == JobKind::None) {
    return;
  }
  if (job_.gen == command_gen_) {
    if (status_kind_ == 1) {
      clearTransientStatus(1);
    } else if (status_kind_ == 3) {
      clearTransientStatus(3);
    } else if (status_kind_ == 4) {
      clearTransientStatus(4);
    }
  }
  log_->info("PLAY", "job done (%s)",
             job_.kind == JobKind::Play ? "play" : "transfer");
  job_ = Job();
}

void PlaybackController::cancelJob(const char* reason) {
  StateGuard guard(__FILE__, __LINE__);
  if (job_.kind == JobKind::None) {
    return;
  }
  log_->warn("PLAY", "job cancelled (%s)", reason != nullptr ? reason : "request");
  job_ = Job();
}

// true when a user command is waiting for a free request slot
bool PlaybackController::userIntentPending() const {
  // a pending volume or setting push must never block periodic polling
  return pending_pause_ || pending_resume_ || pending_next_ ||
         pending_previous_ || pending_restart_;
}

// send latched user commands before periodic polls
void PlaybackController::maybeSendUserCommands() {
  StateGuard guard(__FILE__, __LINE__);
  if (locked()) {
    return;
  }
  if (!userIntentPending()) {
    poll_cancel_logged_ = false;
    return;
  }
  // a queued periodic poll must not hold the intent back
  if (request_pending_ && job_.kind == JobKind::None &&
      (request_op_ == SpotifyOp::FetchPlayer ||
       request_op_ == SpotifyOp::FetchDevices)) {
    spotify_->cancelPendingPoll();
    if (!poll_cancel_logged_) {
      poll_cancel_logged_ = true;
      ++poll_cancels_;
      log_->debug("PLAY", "periodic poll cancelled for a user command");
    }
    return;
  }
  if (request_pending_ || spotify_->busy()) {
    return;
  }
  if (rateLimited(millis())) {
    return;
  }
  if (!commandDeviceAvailable()) {
    // no command device remains; drop the intent rather than retry forever
    if (pending_pause_ || pending_resume_ || pending_next_ ||
        pending_previous_ || pending_restart_) {
      notifications_->emit("play.no_target", "command");
      last_error_ = "command dropped: no target player";
      log_->info("PLAY", "latched command dropped: no target player");
    }
    pending_pause_ = false;
    pending_resume_ = false;
    pending_next_ = false;
    pending_previous_ = false;
    pending_restart_ = false;
    pending_pause_id_ = "";
    return;
  }
  // play or pause first, then skips
  if (pending_pause_) {
    const String id = pending_pause_id_.length() > 0 ? pending_pause_id_
                                                      : commandDeviceId();
    if (requestPause(id)) {
      pending_pause_ = false;
      pending_pause_id_ = "";
      log_->info("PLAY", "latched pause accepted for '%s'", target_.name.c_str());
    }
    return;
  }
  if (pending_resume_) {
    const bool already = current_.valid && current_.playing &&
                         current_.device_id == target_.id;
    String message;
    const bool ok = resumeSession(message);
    if (ok && (already || request_pending_ || job_.kind != JobKind::None)) {
      pending_resume_ = false;
      log_->info("PLAY", "latched play accepted for '%s'", target_.name.c_str());
    }
    return;
  }
  if (pending_next_) {
    if (requestNext(commandDeviceId())) {
      pending_next_ = false;
      led_->invalidateProgress();
      requestImmediatePoll();
      log_->info("PLAY", "latched next accepted");
    }
    return;
  }
  if (pending_previous_) {
    if (requestPrevious(commandDeviceId())) {
      pending_previous_ = false;
      led_->invalidateProgress();
      requestImmediatePoll();
      log_->info("PLAY", "latched previous accepted");
    }
    return;
  }
  if (pending_restart_) {
    if (requestSeek(commandDeviceId(), 0)) {
      pending_restart_ = false;
      led_->invalidateProgress();
      requestImmediatePoll();
      log_->info("PLAY", "latched restart accepted");
    }
    return;
  }
}

void PlaybackController::maybeRefreshDevices() {
  StateGuard guard(__FILE__, __LINE__);
  // forget devices when spotify is not configured
  if (!spotify_->configured()) {
    devices_valid_ = false;
    devices_.clear();
    devices_due_ = true;
    return;
  }
  // app credentials alone cannot start a session; wait for a user token
  if (!spotify_->hasSessionToken()) {
    return;
  }
  // user commands get the next free slot; defer the periodic refresh
  if (userIntentPending()) {
    return;
  }
  // refresh on schedule or when asked
  uint32_t now = millis();
  if (rateLimited(now)) {
    return;
  }
  if (next_poll_ms_ != 0 && static_cast<int32_t>(now - next_poll_ms_) < 0) {
    return;
  }
  if (!devices_due_ && (now - devices_last_ms_) < kDeviceRefreshMs) {
    return;
  }
  // under the heap floor, non-essential Spotify traffic waits, but never
  // longer than two minutes so a persistent floor cannot starve state
  if (!MemoryGuard::hasHeadroom() && now - devices_last_ms_ < 120000) {
    // give the worker a chance to release TLS buffers, then retry later
    spotify_->requestDropCaches();
    next_poll_ms_ = now + 15000;
    MemoryGuard::notePollDeferred();
    return;
  }
  if (!requestDevices()) {
    return;
  }
  devices_due_ = false;
  devices_last_ms_ = now;
}

// poll interval grows with consecutive transport failures
uint32_t PlaybackController::pollIntervalMs() const {
  if (transport_fail_streak_ == 0) {
    if (!(current_.valid && current_.playing)) {
      return kPollIdleMs;
    }
    // our own target stays responsive; an external player is throttled
    if (target_.id.length() > 0 && current_.device_id == target_.id) {
      return kPollPlayingMs;
    }
    return kPollExternalMs;
  }
  if (transport_fail_streak_ >= 3) {
    return 120000;
  }
  if (transport_fail_streak_ == 2) {
    return 60000;
  }
  return 30000;
}

void PlaybackController::requestImmediatePoll() {
  StateGuard guard(__FILE__, __LINE__);
  next_poll_ms_ = 0;
  have_polled_ = false;
  poll_from_change_ = true;
}

void PlaybackController::maybePoll() {
  StateGuard guard(__FILE__, __LINE__);
  if (!spotify_->configured()) {
    return;
  }
  // app credentials alone cannot start a session; wait for a user token
  if (!spotify_->hasSessionToken()) {
    return;
  }
  // a user command wins over the periodic poll
  if (userIntentPending()) {
    return;
  }
  uint32_t now = millis();
  // the LED progress bar asks for a prompt poll as the song reaches its end
  const bool end_of_song = led_->takeEndPollRequest();
  if (!end_of_song && next_poll_ms_ != 0 &&
      static_cast<int32_t>(now - next_poll_ms_) < 0) {
    return;
  }
  // poll faster while something is playing, slower after transport failures
  uint32_t interval = pollIntervalMs();
  if (!end_of_song && have_polled_ && (now - last_poll_ms_) < interval) {
    return;
  }
  if (rateLimited(now)) {
    return;
  }
  // hard floor: defer the poll and ask the worker to release TLS buffers
  if (!MemoryGuard::hasHeadroom()) {
    spotify_->requestDropCaches();
    next_poll_ms_ = now + 5000;
    MemoryGuard::notePollDeferred();
    return;
  }
  if (!requestPlayer()) {
    return;
  }
  last_poll_ms_ = now;
  have_polled_ = true;
}

void PlaybackController::syncActiveUserToken() {
  // pick the refresh token for the selected user
  int user = 0;
  bool repaired = false;
  const bool valid =
      SelectionStore::parseNumber(selections_->user(),
                                  Registries::kUserCount, user, repaired) &&
      registries_->userUsed(user);
  const int slot = valid ? user : 0;
  // the token only changes with the slot or after a login; avoid NVS every loop
  if (slot == last_user_slot_) {
    return;
  }
  String token;
  String label;
  if (valid) {
    token = registries_->userRefreshToken(user);
    const UserRecord record = registries_->userAt(user - 1);
    label = record.label[0] != '\0' ? String(record.label)
                                    : String(record.account);
  }
  last_user_slot_ = slot;
  last_user_token_ = token;
  spotify_->setActiveRefreshToken(token, label);
  // force a fresh device and player view
  StateGuard guard(__FILE__, __LINE__);
  devices_due_ = true;
  have_polled_ = false;
}

void PlaybackController::loop() {
  // do nothing until setup is done and wifi is up
  if (!begun_) {
    return;
  }
  if (WiFi.status() != WL_CONNECTED) {
    return;
  }
  // retry immediately once NTP finally gives us a wall clock
  const bool time_synced = spotify_->timeSynced();
  if (time_synced && !time_synced_seen_) {
    time_synced_seen_ = true;
    StateGuard guard(__FILE__, __LINE__);
    devices_due_ = true;
    have_polled_ = false;
    last_poll_ms_ = 0;
    next_poll_ms_ = 0;
    transport_fail_streak_ = 0;
  } else if (!time_synced) {
    time_synced_seen_ = false;
  }
  // refresh the token, target and worker results
  syncActiveUserToken();
  {
    StateGuard guard(__FILE__, __LINE__);
    // one-shot startup sync: force a device refresh and an immediate player
    // poll as soon as Spotify has a session token
    if (startup_sync_pending_ && spotify_->configured() &&
        spotify_->hasSessionToken()) {
      startup_sync_pending_ = false;
      devices_due_ = true;
      devices_last_ms_ = 0;
      have_polled_ = false;
      last_poll_ms_ = 0;
      next_poll_ms_ = 0;
      requestImmediatePoll();
      requestDevices();
      display_->setCommandStatus("Logging in...");
      startup_login_status_ = true;
      log_->info("PLAY", "startup sync: device refresh and immediate poll");
    }
  }
  detectTargetChange();

  SpotifyResult result;
  while (spotify_->takeResult(result)) {
    handleSpotifyResult(result);
  }
  // deferred work that must not run under the shared state lock
  flushDeferredWrites();

  // user commands first, then jobs, then periodic polls
  maybeSendUserCommands();
  maybeSendPendingTransfer();
  tickJobs();
  maybeRefreshDevices();
  maybePoll();
  maybeSendVolumeStep();
  maybePushRepeat();
  maybePushShuffle();
  detectTargetChange();
  expireTransientStatus(millis());
  maybeHealth();
  maybeAuthNotice();
}

bool PlaybackController::playContext(const String& playlist_uri,
                                     const String& source_name, uint8_t mode,
                                     String& message, long position_ms) {
  StateGuard guard(__FILE__, __LINE__);
  syncActiveUserToken();
  // consume the tag origin once so a failed attempt cannot leak it later
  const uint32_t tag_origin = tag_origin_ms_;
  tag_origin_ms_ = 0;
  message = "";
  if (locked()) {
    message = "locked: resolve the tag conflict";
    return false;
  }
  if (playlist_uri.length() == 0) {
    message = "playlist is empty";
    return false;
  }
  if (!spotify_->configured()) {
    message = "spotify is not configured";
    return false;
  }
  if (rateLimited(millis())) {
    message = "rate limited";
    return false;
  }
  if (job_.kind != JobKind::None) {
    cancelJob("superseded by a new play");
  }
  // a periodic poll must not delay the play command
  if (request_pending_ &&
      (request_op_ == SpotifyOp::FetchPlayer ||
       request_op_ == SpotifyOp::FetchDevices)) {
    spotify_->cancelPendingPoll();
  }
  // use the named source or fall back to the current target
  Target chosen;
  if (source_name.length() > 0) {
    // a selected device is the only legal target for a named play
    if (!selectionAllowsPlayer(source_name, message)) {
      return false;
    }
    SpotifyDeviceInfo device;
    bool online = false;
    if (deviceByName(source_name, device, &online) && !device.restricted &&
        device.id.length() > 0) {
      chosen.found = true;
      chosen.online = online;
      chosen.restricted = false;
      chosen.name = device.name;
      chosen.id = device.id;
      chosen.source = "named";
    } else {
      // no live entry: use the cached id, then the active player, and only
      // leave the device refresh to the background loop
      String cached_id;
      if (deviceIdByName(source_name, cached_id)) {
        chosen.found = true;
        chosen.online = true;
        chosen.restricted = false;
        chosen.name = source_name;
        chosen.id = cached_id;
        chosen.source = "cache";
      } else if (current_.valid && current_.device_id.length() > 0) {
        chosen.found = true;
        chosen.online = true;
        chosen.restricted = false;
        chosen.name = current_.device_name;
        chosen.id = current_.device_id;
        chosen.source = "active";
      } else {
        notifications_->emit("play.source_unavailable", source_name.c_str());
        display_->showWarning(1);
        message = String("source unavailable: ") + source_name;
        return false;
      }
    }
  } else {
    chosen = target_;
    if (!targetOnline()) {
      message = deviceSelected() ? selectedDeviceUnavailable()
                                 : String("no target player");
      return false;
    }
  }
  // queue a one-call play job for the chosen device
  job_ = Job();
  job_.kind = JobKind::Play;
  job_.step = JobStep::StartPlay;
  job_.fast = true;
  job_.playlist = playlist_uri;
  job_.source_name = chosen.name;
  job_.target_id = chosen.id;
  job_.target_name = chosen.name;
  job_.mode = mode;
  job_.position_ms = position_ms > 0 ? position_ms : 0;
  job_.next_ms = millis();
  job_.tag_ms = tag_origin != 0 ? tag_origin : millis();
  job_.gen = ++command_gen_;
  pending_pause_ = false;
  pending_resume_ = false;
  showTransientStatus(1, "Starting...", 30000);
  last_job_started_ms_ = millis();
  message = String("play context queued for ") + chosen.name;
  log_->info("PLAY", "play queued: '%s' -> '%s' (mode %u, one-call)",
             playlist_uri.c_str(), chosen.name.c_str(),
             static_cast<unsigned>(mode));
  return true;
}

bool PlaybackController::resumeSession(String& message) {
  StateGuard guard(__FILE__, __LINE__);
  syncActiveUserToken();
  message = "";
  if (locked()) {
    tag_origin_ms_ = 0;
    message = "locked: resolve the tag conflict";
    return false;
  }
  // refuse when no command device is available or rate limited
  if (!commandDeviceAvailable()) {
    tag_origin_ms_ = 0;
    message = deviceSelected() ? selectedDeviceUnavailable()
                               : String("no target player");
    return false;
  }
  if (rateLimited(millis())) {
    tag_origin_ms_ = 0;
    message = "rate limited";
    return false;
  }
  if (current_.valid && current_.playing &&
      current_.device_id == target_.id) {
    tag_origin_ms_ = 0;
    message = "already playing";
    return true;
  }
  
  
  
  
  // resume the current context at its position
  if (current_.valid && current_.context_uri.length() > 0) {
    return playContext(current_.context_uri, target_.name,
                       config_->config().play_mode, message,
                       current_.progress_ms);
  }
  // fall back to the last playlist, then a plain resume
  if (last_playlist_.length() > 0) {
    return playContext(last_playlist_, target_.name, config_->config().play_mode,
                       message);
  }
  // a periodic poll must not delay the resume command
  if (request_pending_ &&
      (request_op_ == SpotifyOp::FetchPlayer ||
       request_op_ == SpotifyOp::FetchDevices)) {
    spotify_->cancelPendingPoll();
  }
  const uint32_t origin =
      tag_origin_ms_ != 0
          ? tag_origin_ms_
          : (pending_resume_tag_ms_ != 0 ? pending_resume_tag_ms_ : millis());
  // a plain resume has no job; show and clear its status from the command
  showTransientStatus(1, "Starting...", 30000);
  if (requestResume(commandDeviceId())) {
    tag_origin_ms_ = 0;
    pending_resume_tag_ms_ = origin;
    message = "resume queued";
    return true;
  }
  // the request slot is busy; latch the intent for the next free slot
  pending_resume_ = true;
  pending_resume_tag_ms_ = origin;
  tag_origin_ms_ = 0;
  message = "play queued";
  return true;
}

// queue a pause for the target
bool PlaybackController::pausePlayback(String& message) {
  StateGuard guard(__FILE__, __LINE__);
  syncActiveUserToken();
  message = "";
  if (locked()) {
    message = "locked: resolve the tag conflict";
    return false;
  }
  if (!commandDeviceAvailable()) {
    message = deviceSelected() ? selectedDeviceUnavailable()
                               : String("no target player");
    return false;
  }
  if (rateLimited(millis())) {
    message = "rate limited";
    return false;
  }
  // a periodic poll must not delay the pause
  if (request_pending_ &&
      (request_op_ == SpotifyOp::FetchPlayer ||
       request_op_ == SpotifyOp::FetchDevices)) {
    spotify_->cancelPendingPoll();
  }
  const String device = commandDeviceId();
  if (requestPause(device)) {
    message = "pause queued";
    ++command_gen_;
    pending_resume_ = false;
    showTransientStatus(2, "Stopping...", 30000);
    return true;
  }
  // the request slot is busy; latch the intent for the next free slot and
  // re-resolve the active device when the latch fires
  pending_pause_ = true;
  pending_pause_id_ = "";
  message = "pause queued";
  ++command_gen_;
  pending_resume_ = false;
  showTransientStatus(2, "Stopping...", 30000);
  return true;
}

// look up a user device and whether it can play
bool PlaybackController::userPlayer(const String& account, const String& label,
                                    String& name, bool& online) const {
  StateGuard guard(__FILE__, __LINE__);
  name = "";
  online = false;
  SpotifyDeviceInfo device;
  if (!userDevice(account, label, device)) {
    return false;
  }
  name = device.name;
  online = !device.restricted && device.id.length() > 0;
  return true;
}

// look up the device for the selected user
bool PlaybackController::selectedUserPlayer(String& name, bool& online) const {
  StateGuard guard(__FILE__, __LINE__);
  name = "";
  online = false;
  int user = 0;
  bool repaired = false;
  if (!SelectionStore::parseNumber(selections_->user(),
                                   Registries::kUserCount, user, repaired) ||
      !registries_->userUsed(user)) {
    return false;
  }
  const UserRecord& record = registries_->userAt(user - 1);
  return userPlayer(record.account, record.label, name, online);
}

// report the source name of the selected device
bool PlaybackController::selectedDeviceSource(String& source) const {
  StateGuard guard(__FILE__, __LINE__);
  source = "";
  int device = 0;
  bool repaired = false;
  if (!SelectionStore::parseNumber(selections_->device(),
                                   Registries::kDeviceCount, device,
                                   repaired) ||
      !registries_->deviceUsed(device)) {
    return false;
  }
  source = registries_->deviceAt(device - 1).source;
  source.trim();
  return source.length() > 0;
}

// report the device that spotify says is playing
bool PlaybackController::realPlaying(String& player) const {
  StateGuard guard(__FILE__, __LINE__);
  player = "";
  if (!current_.valid || !current_.playing) {
    return false;
  }
  player = current_.device_name;
  return player.length() > 0;
}

// true when playback runs on the selected device
bool PlaybackController::playingToSelectedDevice(String& player) const {
  StateGuard guard(__FILE__, __LINE__);
  player = "";
  String source;
  if (!selectedDeviceSource(source)) {
    return false;
  }
  String playing;
  if (!realPlaying(playing)) {
    return false;
  }
  if (Registries::normalizeDeviceName(playing) !=
      Registries::normalizeDeviceName(source)) {
    return false;
  }
  player = playing;
  return true;
}

// true when playback runs on the selected user player
bool PlaybackController::userPlayerPlaying() const {
  StateGuard guard(__FILE__, __LINE__);
  String player;
  bool online = false;
  if (!selectedUserPlayer(player, online) || !online) {
    return false;
  }
  String playing;
  if (!realPlaying(playing)) {
    return false;
  }
  return Registries::normalizeDeviceName(playing) ==
         Registries::normalizeDeviceName(player);
}

// true when a device is online and usable
bool PlaybackController::deviceAvailable(const String& name) const {
  StateGuard guard(__FILE__, __LINE__);
  SpotifyDeviceInfo device;
  bool online = false;
  return deviceByName(name, device, &online) && online && !device.restricted &&
         device.id.length() > 0;
}

bool PlaybackController::pauseDeviceByName(const String& name,
                                           String& message) {
  StateGuard guard(__FILE__, __LINE__);
  syncActiveUserToken();
  message = "";
  if (locked()) {
    message = "locked: resolve the tag conflict";
    return false;
  }
  String trimmed = name;
  trimmed.trim();
  if (trimmed.length() == 0) {
    message = "device name is empty";
    return false;
  }
  // when a device is selected, pause only that device; never another player
  if (!selectionAllowsPlayer(trimmed, message)) {
    return false;
  }
  if (rateLimited(millis())) {
    message = "rate limited";
    return false;
  }
  // find the device id from the live list or cache
  String id;
  SpotifyDeviceInfo device;
  bool online = false;
  if (deviceByName(trimmed, device, &online) && online &&
      !device.restricted && device.id.length() > 0) {
    id = device.id;
  } else if (!deviceIdByName(trimmed, id)) {
    if (target_.found && target_.id.length() > 0 &&
        Registries::normalizeDeviceName(target_.name) ==
            Registries::normalizeDeviceName(trimmed)) {
      id = target_.id;
    }
  }
  // refuse when no id can be found
  if (id.length() == 0) {
    message = String("device unavailable: ") + trimmed;
    return false;
  }
  // queue the pause
  if (requestPause(id)) {
    message = String("pause queued for ") + trimmed;
    ++command_gen_;
    pending_resume_ = false;
    showTransientStatus(2, "Stopping...", 30000);
    return true;
  }
  // the request slot is busy; latch the intent for the next free slot
  pending_pause_ = true;
  pending_pause_id_ = id;
  message = String("pause queued for ") + trimmed;
  ++command_gen_;
  pending_resume_ = false;
  showTransientStatus(2, "Stopping...", 30000);
  return true;
}


// route a play or pause request
bool PlaybackController::playPause(bool playing) {
  StateGuard guard(__FILE__, __LINE__);
  syncActiveUserToken();
  if (locked()) {
    log_->warn("PLAY", "play/pause refused: reader lockout");
    return false;
  }
  // allow optimistic play when no command device is known
  if (!commandDeviceAvailable()) {
    if (deviceSelected()) {
      log_->warn("PLAY", "play/pause refused: %s",
                 selectedDeviceUnavailable().c_str());
      return false;
    }
    log_->info("PLAY", "play/pause optimistic only (%s), no target player",
               playing ? "play" : "pause");
    return true;
  }
  // route to pause or resume
  String message;
  if (!playing) {
    return pausePlayback(message);
  }
  return resumeSession(message);
}

bool PlaybackController::next() {
  StateGuard guard(__FILE__, __LINE__);
  syncActiveUserToken();
  if (locked()) {
    log_->warn("PLAY", "next refused: reader lockout");
    return false;
  }
  // refuse without a command device or during backoff
  if (!commandDeviceAvailable()) {
    notifications_->emit("play.no_target", "next track");
    return false;
  }
  if (rateLimited(millis())) {
    log_->info("PLAY", "next skipped: rate-limit backoff");
    return false;
  }
  // queue the skip when the worker is free
  if (requestNext(commandDeviceId())) {
    // drop the local progress clock until the immediate poll rebases it
    led_->invalidateProgress();
    requestImmediatePoll();
    return true;
  }
  // the request slot is busy; latch the intent for the next free slot
  pending_next_ = true;
  led_->invalidateProgress();
  requestImmediatePoll();
  log_->info("PLAY", "next latched: Spotify request in flight");
  return true;
}

bool PlaybackController::previous() {
  StateGuard guard(__FILE__, __LINE__);
  syncActiveUserToken();
  if (locked()) {
    log_->warn("PLAY", "previous refused: reader lockout");
    return false;
  }
  // refuse without a command device or during backoff
  if (!commandDeviceAvailable()) {
    notifications_->emit("play.no_target", "previous track");
    return false;
  }
  if (rateLimited(millis())) {
    log_->info("PLAY", "previous skipped: rate-limit backoff");
    return false;
  }
  // queue the skip when the worker is free
  if (requestPrevious(commandDeviceId())) {
    led_->invalidateProgress();
    requestImmediatePoll();
    return true;
  }
  // the request slot is busy; latch the intent for the next free slot
  pending_previous_ = true;
  led_->invalidateProgress();
  requestImmediatePoll();
  log_->info("PLAY", "previous latched: Spotify request in flight");
  return true;
}

bool PlaybackController::restartTrack() {
  StateGuard guard(__FILE__, __LINE__);
  syncActiveUserToken();
  if (locked()) {
    log_->warn("PLAY", "restart refused: reader lockout");
    return false;
  }
  if (!commandDeviceAvailable()) {
    notifications_->emit("play.no_target", "restart track");
    return false;
  }
  if (rateLimited(millis())) {
    log_->info("PLAY", "restart skipped: rate-limit backoff");
    return false;
  }
  // seek to the start of the current track
  if (requestSeek(commandDeviceId(), 0)) {
    led_->invalidateProgress();
    requestImmediatePoll();
    return true;
  }
  pending_restart_ = true;
  led_->invalidateProgress();
  requestImmediatePoll();
  log_->info("PLAY", "restart latched: Spotify request in flight");
  return true;
}

bool PlaybackController::volumeStep(float delta) {
  StateGuard guard(__FILE__, __LINE__);
  syncActiveUserToken();
  (void)delta;
  if (locked()) {
    return false;
  }
  // latch the stored level; it is sent as soon as a target is available
  float level = config_->config().stored_volume;
  if (level < 0.0f) {
    level = 0.0f;
  }
  if (level > 1.0f) {
    level = 1.0f;
  }
  volume_step_percent_ = static_cast<int>(lround(level * 100.0f));
  volume_step_pending_ = true;
  volume_step_attempts_ = 0;
  volume_step_retry_ms_ = 0;
  return true;
}

// transient line-two command text; the status renderer fits or marquees it
void PlaybackController::showTransientStatus(uint8_t kind, const String& text,
                                             uint32_t timeout_ms) {
  status_kind_ = kind;
  status_until_ms_ = millis() + timeout_ms;
  display_->setCommandStatus(text);
  log_->debug("PLAY", "transient status %u: %s", static_cast<unsigned>(kind),
              text.c_str());
}

void PlaybackController::clearTransientStatus(uint8_t kind) {
  if (kind != 0 && status_kind_ != kind) {
    return;
  }
  status_kind_ = 0;
  status_until_ms_ = 0;
  display_->setCommandStatus("");
}

void PlaybackController::expireTransientStatus(uint32_t now) {
  StateGuard guard(__FILE__, __LINE__);
  if (status_kind_ == 0 || status_until_ms_ == 0) {
    return;
  }
  if (static_cast<int32_t>(now - status_until_ms_) < 0) {
    return;
  }
  clearTransientStatus(status_kind_);
}

// the selected user's label for the "Playing as" line
String PlaybackController::selectedUserDisplayLabel() const {
  int user = 0;
  bool repaired = false;
  if (!SelectionStore::parseNumber(selections_->user(), Registries::kUserCount,
                                   user, repaired) ||
      !registries_->userUsed(user)) {
    return String("user");
  }
  const UserRecord& record = registries_->userAt(user - 1);
  return record.label[0] != '\0' ? String(record.label)
                                 : String(record.account);
}

// the selected device's display alias for the "Playing on" line
String PlaybackController::selectedDeviceDisplayLabel() const {
  int device = 0;
  bool repaired = false;
  if (SelectionStore::parseNumber(selections_->device(),
                                  Registries::kDeviceCount, device, repaired) &&
      registries_->deviceUsed(device)) {
    const DeviceRecord& record = registries_->deviceAt(device - 1);
    String name = record.displayName();
    if (name.length() > 0) {
      return name;
    }
  }
  return target_.found ? target_.name : String("device");
}

// keep a transfer that could not be queued yet; retry until sent or reselected
void PlaybackController::latchPendingTransfer(const String& id,
                                              const String& name) {
  pending_transfer_ = id.length() > 0;
  pending_transfer_id_ = id;
  pending_transfer_name_ = name;
  pending_transfer_retry_ms_ = 0;
}

void PlaybackController::maybeSendPendingTransfer() {
  StateGuard guard(__FILE__, __LINE__);
  if (!pending_transfer_ || locked()) {
    return;
  }
  // a new online target means the selection moved somewhere else
  if (target_.id.length() > 0 && target_.id != pending_transfer_id_) {
    pending_transfer_ = false;
    log_->info("PLAY", "pending transfer to '%s' dropped: selection changed",
               pending_transfer_name_.c_str());
    return;
  }
  if (!targetOnline() || target_.id.length() == 0) {
    return;
  }
  if (job_.kind != JobKind::None) {
    return;
  }
  const uint32_t now = millis();
  if (rateLimited(now) ||
      static_cast<int32_t>(now - pending_transfer_retry_ms_) < 0) {
    return;
  }
  if (request_pending_ || spotify_->busy()) {
    pending_transfer_retry_ms_ = now + 500;
    return;
  }
  if (requestTransfer(pending_transfer_id_, true)) {
    pending_transfer_ = false;
    log_->info("PLAY", "latched transfer to '%s' sent", target_.name.c_str());
  } else {
    pending_transfer_retry_ms_ = now + 1000;
  }
}

// move the active session to the selected device, latching while the worker is
// busy. Returns true when the move was queued or latched.
bool PlaybackController::moveSessionToSelectedDevice() {
  if (!targetOnline() || target_.id.length() == 0) {
    log_->debug("PLAY", "device follow skipped: target unavailable");
    return false;
  }
  if (!current_.valid || current_.device_id.length() == 0) {
    return false;
  }
  if (current_.device_id == target_.id) {
    return false;
  }
  if (!current_.playing && current_.track_name.length() == 0) {
    return false;
  }
  if (requestTransfer(target_.id, true)) {
    log_->info("PLAY", "session moved to selected device '%s'",
               target_.name.c_str());
    return true;
  }
  latchPendingTransfer(target_.id, target_.name);
  log_->info("PLAY", "transfer to '%s' latched while the worker is busy",
             target_.name.c_str());
  return true;
}

// move playback to the selected user's player using the current context
bool PlaybackController::followSelectedUser(String& message) {
  // a selected device is the only target; never move playback to a user player
  if (deviceSelected()) {
    log_->debug("PLAY", "user follow skipped: a device is selected");
    return false;
  }
  if (selections_->user().length() == 0) {
    log_->debug("PLAY", "user follow skipped: no user selected");
    return false;
  }
  String player;
  bool online = false;
  if (!selectedUserPlayer(player, online) || !online) {
    notifications_->emit("play.follow_unavailable");
    log_->warn("PLAY", "user follow refused: the new user's player is offline");
    return false;
  }
  String playing;
  if (!realPlaying(playing)) {
    log_->debug("PLAY", "user follow skipped: nothing is playing");
    return false;
  }
  if (Registries::normalizeDeviceName(player) ==
      Registries::normalizeDeviceName(playing)) {
    log_->debug("PLAY", "user follow: already on '%s'", player.c_str());
    return false;
  }
  String uri = current_.valid ? current_.context_uri : String();
  if (uri.length() == 0) {
    uri = last_playlist_;
  }
  if (uri.length() == 0) {
    log_->debug("PLAY", "user follow skipped: no current context");
    return false;
  }
  if (!playContext(uri, player, config_->config().play_mode, message)) {
    notifications_->emit("play.follow_unavailable");
    log_->warn("PLAY", "user follow failed: %s", message.c_str());
    return false;
  }
  return true;
}

// put the repeat icon back on the player's real state after a failed push
void PlaybackController::revertRepeatFromPlayer() {
  if (!current_.valid || current_.repeat.length() == 0) {
    return;
  }
  const uint8_t actual = repeatValueFromState(current_.repeat);
  config_->setRepeatLive(actual);
  last_repeat_ = actual;
}

// shared selection-change path for menu commits, tags, cartridges and web
bool PlaybackController::selectionChanged(bool user_changed,
                                          bool device_changed,
                                          bool start_playback) {
  StateGuard guard(__FILE__, __LINE__);
  syncActiveUserToken();
  if (locked()) {
    log_->warn("PLAY", "selection change refused: reader lockout");
    return false;
  }
  if (!user_changed && !device_changed) {
    return false;
  }
  // re-resolve the target immediately and suppress the automatic transfer so
  // this path owns the play/transfer command
  suppress_target_transfer_once_ = true;
  detectTargetChange();
  suppress_target_transfer_once_ = false;
  if (pending_transfer_ && target_.id.length() > 0 &&
      target_.id != pending_transfer_id_) {
    pending_transfer_ = false;
    log_->info("PLAY", "pending transfer dropped: selection changed");
  }
  // optimistic line two: the selected device wins when both changed
  if (device_changed) {
    showTransientStatus(3, String("Playing on ") + selectedDeviceDisplayLabel(),
                        10000);
  } else {
    showTransientStatus(4, String("Playing as ") + selectedUserDisplayLabel(),
                        10000);
  }
  bool queued = false;
  String message;
  if (start_playback) {
    queued = device_changed ? moveSessionToSelectedDevice()
                            : followSelectedUser(message);
  }
  if (queued) {
    // assume success on screen until the immediate poll confirms or reverts
    display_->setPlaybackState("playing");
    display_->setActivePlaybackDevice(String(), false);
  }
  // the follow command may have set "Starting..."; keep the selection message
  if (device_changed) {
    showTransientStatus(3, String("Playing on ") + selectedDeviceDisplayLabel(),
                        10000);
  } else {
    showTransientStatus(4, String("Playing as ") + selectedUserDisplayLabel(),
                        10000);
  }
  requestImmediatePoll();
  return queued;
}

void PlaybackController::ensureSelectedDevicePlaying() {
  StateGuard guard(__FILE__, __LINE__);
  selectionChanged(false, true, true);
}

void PlaybackController::ensureSelectedUserPlaying() {
  StateGuard guard(__FILE__, __LINE__);
  selectionChanged(true, false, true);
}

// show the selected device on line two after a boot auto-start
void PlaybackController::showPlayingOnSelectedDevice() {
  StateGuard guard(__FILE__, __LINE__);
  if (locked()) {
    return;
  }
  showTransientStatus(3,
                      String("Playing on ") + selectedDeviceDisplayLabel(),
                      10000);
  requestImmediatePoll();
}

bool PlaybackController::toggleShuffle() {
  StateGuard guard(__FILE__, __LINE__);
  syncActiveUserToken();
  if (locked()) {
    log_->warn("PLAY", "shuffle toggle refused: reader lockout");
    return false;
  }
  // cycle: shuffle on -> off -> shuffle on ...
  const uint8_t current = shuffle_state_;
  const uint8_t next = current == 1 ? 0 : 1;
  const bool command_on = next != 0;
  // set what we want locally and show it before the command is confirmed
  shuffle_state_ = next;
  shuffle_toggle_pending_ = true;
  shuffle_toggle_state_ = next;
  shuffle_toggle_until_ = millis() + 10000;
  config_->setPlayMode(next == 0 ? 0 : 1);
  config_->setShuffle(next != 0);
  display_->setShuffleState(next);
  led_->setShuffleState(next);
  if (!commandDeviceAvailable()) {
    log_->warn("PLAY", "shuffle toggle refused: no command device");
    requestImmediatePoll();
    return false;
  }
  if (rateLimited(millis())) {
    requestImmediatePoll();
    return false;
  }
  const String device = commandDeviceId();
  if (requestShuffle(device, command_on)) {
    last_mode_ = command_on ? 1 : 0;
    shuffle_push_pending_ = false;
    requestImmediatePoll();
    log_->info("PLAY", "shuffle %s sent to '%s'",
               command_on ? "on" : "off",
               commandDeviceName(device).c_str());
  } else {
    shuffle_push_pending_ = true;
    shuffle_pending_mode_ = command_on ? 1 : 0;
    shuffle_retry_ms_ = 0;
    requestImmediatePoll();
    log_->info("PLAY", "shuffle %s latched for retry",
               command_on ? "on" : "off");
  }
  return true;
}

bool PlaybackController::setVolumeAbsolute(float level, String& message) {
  StateGuard guard(__FILE__, __LINE__);
  syncActiveUserToken();
  message = "";
  if (locked()) {
    message = "locked: resolve the tag conflict";
    return false;
  }
  if (level < 0.0f) {
    level = 0.0f;
  }
  if (level > 1.0f) {
    level = 1.0f;
  }
  // a user change always stores; it is sent now or when a target appears
  config_->setStoredVolume(level);
  volume_step_percent_ = static_cast<int>(lround(level * 100.0f));
  volume_step_pending_ = true;
  volume_step_attempts_ = 0;
  volume_step_retry_ms_ = 0;
  if (!commandDeviceAvailable()) {
    message = deviceSelected() ? selectedDeviceUnavailable() + "; stored"
                               : String("stored, no target");
    return true;
  }
  message = "volume queued";
  return true;
}

bool PlaybackController::setShuffleNow(bool on, String& message) {
  StateGuard guard(__FILE__, __LINE__);
  syncActiveUserToken();
  message = "";
  if (locked()) {
    message = "locked: resolve the tag conflict";
    return false;
  }
  // optimistic state exactly like the Random button
  const uint8_t next = on ? 1 : 0;
  shuffle_state_ = next;
  config_->setShuffle(on);
  config_->setPlayMode(next);
  last_mode_ = next;
  shuffle_toggle_pending_ = true;
  shuffle_toggle_state_ = next;
  shuffle_toggle_until_ = millis() + 10000;
  shuffle_push_pending_ = false;
  shuffle_push_from_config_ = false;
  display_->setShuffleState(next);
  led_->setShuffleState(next);
  if (!commandDeviceAvailable()) {
    message = deviceSelected() ? selectedDeviceUnavailable() + "; stored"
                               : String("stored, no target");
    requestImmediatePoll();
    return false;
  }
  if (rateLimited(millis())) {
    message = "rate limited; stored";
    requestImmediatePoll();
    return false;
  }
  // queue the shuffle state; remember the target mode until it confirms
  shuffle_pending_mode_ = next;
  shuffle_retry_ms_ = millis() + 5000;
  shuffle_no_target_stage_ = 0;
  shuffle_no_target_retry_ms_ = 0;
  shuffle_no_target_logged_ = false;
  if (requestShuffle(commandDeviceId(), on)) {
    shuffle_push_pending_ = false;
    message = "shuffle queued";
    requestImmediatePoll();
    return true;
  }
  // the request slot is busy; latch the intent for the next free slot
  shuffle_push_pending_ = true;
  shuffle_push_from_config_ = false;
  message = "shuffle queued";
  requestImmediatePoll();
  return true;
}

// apply a web/debug play-mode change through the Random button state machine
bool PlaybackController::setPlayModeNow(uint8_t mode, String& message) {
  StateGuard guard(__FILE__, __LINE__);
  syncActiveUserToken();
  message = "";
  if (locked()) {
    message = "locked: resolve the tag conflict";
    return false;
  }
  if (mode > 1) {
    message = "play mode must be 0 or 1";
    return false;
  }
  const uint8_t next = mode;
  // optimistic display first: icon and LED family before the command
  shuffle_state_ = next;
  config_->setPlayMode(mode);
  config_->setShuffle(mode != 0);
  last_mode_ = mode;
  shuffle_push_pending_ = false;
  shuffle_push_from_config_ = false;
  display_->setShuffleState(next);
  led_->setShuffleState(next);
  shuffle_toggle_pending_ = true;
  shuffle_toggle_state_ = next;
  shuffle_toggle_until_ = millis() + 10000;
  shuffle_pending_mode_ = next;
  if (!commandDeviceAvailable()) {
    message = deviceSelected() ? selectedDeviceUnavailable() + "; stored"
                               : String("stored, no target");
    requestImmediatePoll();
    return true;
  }
  if (rateLimited(millis())) {
    message = "rate limited; stored";
    requestImmediatePoll();
    return true;
  }
  shuffle_retry_ms_ = millis() + 5000;
  shuffle_no_target_stage_ = 0;
  shuffle_no_target_retry_ms_ = 0;
  shuffle_no_target_logged_ = false;
  if (requestShuffle(commandDeviceId(), mode == 1)) {
    message = "play mode queued";
    requestImmediatePoll();
    return true;
  }
  // the request slot is busy; latch the intent for the next free slot
  shuffle_push_pending_ = true;
  shuffle_push_from_config_ = false;
  message = "play mode queued";
  requestImmediatePoll();
  return true;
}

// store the repeat value and queue a push
bool PlaybackController::setRepeatNow(uint8_t value, String& message) {
  StateGuard guard(__FILE__, __LINE__);
  syncActiveUserToken();
  message = "";
  if (locked()) {
    message = "locked: resolve the tag conflict";
    return false;
  }
  if (value > 2) {
    value = 2;
  }
  if (!commandDeviceAvailable() && deviceSelected()) {
    // refuse a repeat push to a selected-but-offline device
    message = selectedDeviceUnavailable();
    return false;
  }
  config_->setRepeat(value);
  last_repeat_ = value;
  repeat_push_pending_ = true;
  repeat_push_attempts_ = 0;
  repeat_push_no_target_stage_ = 0;
  repeat_push_no_target_retry_ms_ = 0;
  repeat_push_no_target_logged_ = false;
  message = "repeat queued";
  return true;
}

// force a device refresh
bool PlaybackController::refreshDevicesNow(String& message) {
  StateGuard guard(__FILE__, __LINE__);
  syncActiveUserToken();
  if (!MemoryGuard::hasHeadroom()) {
    spotify_->requestDropCaches();
    message = "low memory";
    return false;
  }
  devices_due_ = true;
  if (requestDevices()) {
    devices_due_ = false;
    devices_last_ms_ = millis();
    // a real Spotify device fetch, then confirm player state out of cycle
    requestImmediatePoll();
    message = "device refresh queued";
    return true;
  }
  message = spotify_->busy() ? "busy" : "not configured";
  return false;
}

// force a player poll
bool PlaybackController::pollNow(String& message) {
  StateGuard guard(__FILE__, __LINE__);
  syncActiveUserToken();
  if (requestPlayer()) {
    last_poll_ms_ = millis();
    have_polled_ = true;
    message = "poll queued";
    return true;
  }
  message = spotify_->busy() ? "busy" : "not configured";
  return false;
}

bool PlaybackController::transferTo(const String& source_name,
                                    bool ghost_allowed, String& message) {
  StateGuard guard(__FILE__, __LINE__);
  syncActiveUserToken();
  message = "";
  if (locked()) {
    message = "locked: resolve the tag conflict";
    return false;
  }
  // reject bad names and supersede the current job
  if (!spotify_->configured()) {
    message = "spotify is not configured";
    return false;
  }
  if (source_name.length() == 0) {
    message = "source name is empty";
    return false;
  }
  // a selected device is the only legal transfer target
  if (!selectionAllowsPlayer(source_name, message)) {
    return false;
  }
  if (rateLimited(millis())) {
    message = "rate limited";
    return false;
  }
  if (job_.kind != JobKind::None) {
    cancelJob("superseded by a new transfer");
  }
  // transfer immediately when the device is online
  SpotifyDeviceInfo device;
  bool online = false;
  if (deviceByName(source_name, device, &online) && online &&
      !device.restricted && device.id.length() > 0) {
    job_ = Job();
    job_.kind = JobKind::Transfer;
    job_.step = JobStep::StartTransfer;
    job_.source_name = device.name;
    job_.target_name = device.name;
    job_.target_id = device.id;
    job_.ghost = false;
    job_.next_ms = millis();
    last_job_started_ms_ = millis();
    message = String("transfer queued for ") + device.name;
    return true;
  }
  if (!ghost_allowed) {
    notifications_->emit("play.source_unavailable", source_name.c_str());
    display_->showWarning(1);
    message = String("source unavailable: ") + source_name;
    return false;
  }
  // otherwise queue a ghost transfer for the cached id
  String cached;
  bool has_cached = deviceIdByName(source_name, cached);
  job_ = Job();
  job_.kind = JobKind::Transfer;
  job_.step = JobStep::StartTransfer;
  job_.source_name = source_name;
  job_.target_name = source_name;
  job_.target_id = has_cached ? cached : String();
  job_.ghost = true;
  job_.next_ms = millis();
  last_job_started_ms_ = millis();
  message = String("ghost transfer queued for ") + source_name;
  return true;
}

String PlaybackController::statusJson() {
  // build the json response
  String out;
  out.reserve(1600);
  appendStatusJson(out);
  return out;
}

void PlaybackController::appendStatusJson(String& out) {
  StateGuard guard(__FILE__, __LINE__);
  out += "{\"available\":";
  out += available() ? "true" : "false";
  out += ",\"devices\":[";
  for (size_t i = 0; i < devices_.size(); ++i) {
    if (i != 0) {
      out += ',';
    }
    const SpotifyDeviceInfo& device = devices_[i];
    out += "{\"name\":\"";
    appendEscaped(out, device.name);
    out += "\",\"type\":\"";
    appendEscaped(out, device.type);
    out += "\",\"active\":";
    out += device.active ? "true" : "false";
    out += ",\"restricted\":";
    out += device.restricted ? "true" : "false";
    out += ",\"id_set\":";
    out += device.id.length() > 0 ? "true" : "false";
    out += ",\"volume\":";
    out += device.volume_percent;
    out += '}';
  }
  // device count and error
  out += "],\"device_count\":";
  out += static_cast<unsigned>(devices_.size());
  out += ",\"device_error\":\"";
  appendEscaped(out, devices_error_);
  // target player
  out += "\",\"target\":{\"found\":";
  out += target_.found ? "true" : "false";
  out += ",\"online\":";
  out += target_.online ? "true" : "false";
  out += ",\"name\":\"";
  appendEscaped(out, target_.name);
  out += "\",\"source\":\"";
  appendEscaped(out, target_.source);
  out += "\",\"id_set\":";
  out += target_.id.length() > 0 ? "true" : "false";
  out += ",\"id\":\"";
  appendEscaped(out, target_.id);
  // resolved command route: active playback device, else the target
  const String command_id = commandDeviceId();
  const String command_name = commandDeviceName(command_id);
  const bool command_active =
      current_.valid && current_.device_id.length() > 0;
  const bool command_differs =
      command_active && target_.id.length() > 0 &&
      current_.device_id != target_.id;
  out += "\"},\"command_device\":{\"id\":\"";
  appendEscaped(out, command_id);
  out += "\",\"name\":\"";
  appendEscaped(out, command_name.length() > 0 ? command_name
                                               : String("none"));
  out += "\",\"active\":";
  out += command_active ? "true" : "false";
  out += ",\"differs\":";
  out += command_differs ? "true" : "false";
  // current player state
  out += "},\"playing\":";
  out += (current_.valid && current_.playing) ? "true" : "false";
  out += ",\"player\":{\"valid\":";
  out += current_.valid ? "true" : "false";
  out += ",\"device\":\"";
  appendEscaped(out, current_.device_name);
  out += "\",\"device_id\":\"";
  appendEscaped(out, current_.device_id);
  out += "\",\"track\":\"";
  appendEscaped(out, current_.track_name);
  out += "\",\"artist\":\"";
  appendEscaped(out, current_.artist_name);
  out += "\",\"context\":\"";
  appendEscaped(out, current_.context_uri);
  out += "\",\"progress_ms\":";
  out += current_.progress_ms;
  out += ",\"duration_ms\":";
  out += current_.duration_ms;
  out += ",\"volume\":";
  out += current_.volume_percent;
  out += ",\"shuffle\":";
  out += current_.shuffle ? "true" : "false";
  out += ",\"repeat\":\"";
  appendEscaped(out, current_.repeat);
  // stored volume and poll timing
  out += "\"},\"stored_volume\":";
  out += String(config_->config().stored_volume, 2);
  out += ",\"poll_ms\":";
  out += static_cast<unsigned long>(pollIntervalMs());
  out += ",\"last_poll_ms\":";
  out += static_cast<unsigned long>(last_poll_ms_);
  // request and last result
  out += ",\"request\":{\"pending\":";
  out += request_pending_ ? "true" : "false";
  out += ",\"op\":\"";
  out += opName(request_op_);
  out += "\"},\"last_result\":{\"op\":\"";
  out += opName(last_result_op_);
  out += "\",\"ok\":";
  out += last_result_ok_ ? "true" : "false";
  out += ",\"error\":\"";
  appendEscaped(out, last_result_error_);
  out += "\",\"ms\":";
  out += static_cast<unsigned long>(last_result_ms_);
  // job and last played
  out += "},\"job\":\"";
  out += job_.kind == JobKind::None
             ? "none"
             : (job_.kind == JobKind::Play ? "play" : "transfer");
  out += "\",\"job_step\":\"";
  out += jobStepName(static_cast<int>(job_.step));
  out += "\",\"last_player\":\"";
  appendEscaped(out, last_player_);
  out += "\",\"last_playlist\":\"";
  appendEscaped(out, last_playlist_);
  out += "\",\"last_recorded_ms\":";
  out += static_cast<unsigned long>(last_recorded_ms_);
  // rate limit and counters
  out += ",\"rate_limit_ms\":";
  out += static_cast<unsigned long>(
      rateLimited(millis()) ? next_allowed_ms_ - millis() : 0);
  out += ",\"counters\":{\"device_refreshes\":";
  out += static_cast<unsigned long>(device_refreshes_);
  out += ",\"polls\":";
  out += static_cast<unsigned long>(polls_);
  out += ",\"transfers\":";
  out += static_cast<unsigned long>(transfers_);
  out += ",\"plays\":";
  out += static_cast<unsigned long>(plays_);
  out += ",\"source_failures\":";
  out += static_cast<unsigned long>(source_failures_);
  out += ",\"volume_pushes\":";
  out += static_cast<unsigned long>(volume_pushes_);
  out += ",\"rate_limits\":";
  out += static_cast<unsigned long>(rate_limit_events_);
  // latency counters raised by the tag path
  out += "},\"latency\":{\"tag_to_command_ms\":";
  out += static_cast<unsigned long>(last_tag_to_command_ms_);
  out += ",\"command_to_result_ms\":";
  out += static_cast<unsigned long>(last_command_to_result_ms_);
  out += ",\"tag_to_playing_ms\":";
  out += static_cast<unsigned long>(last_tag_to_playing_ms_);
  out += ",\"samples\":";
  out += static_cast<unsigned long>(latency_samples_);
  out += ",\"cancelled_polls\":";
  out += static_cast<unsigned long>(poll_cancels_);
  // last error
  out += "},\"last_error\":\"";
  appendEscaped(out, last_error_);
  // reader lockout state and the explicit two-part text
  out += "\",\"lockout\":{\"kind\":";
  out += static_cast<unsigned>(lockout_kind_);
  out += ",\"line1\":\"";
  appendEscaped(out, lockout_line1_);
  out += "\",\"line2\":\"";
  appendEscaped(out, lockout_line2_);
  out += "\",\"message\":\"";
  appendEscaped(out, lockout_message_);
  out += "\"}";
  out += '}';
}

bool PlaybackController::debugCommand(const JsonValue* root, String& message) {
  StateGuard guard(__FILE__, __LINE__);
  message = "";
  // require an operation object and a known op
  if (root == nullptr || !root->isObject()) {
    message = "body must be an object";
    return false;
  }
  String op = jsonString(root->get("op"), "");
  if (op.length() == 0) {
    message = "op is required";
    return false;
  }
  // a reader lockout refuses every playback command but keeps diagnostics
  if (locked() &&
      (op == "play_context" || op == "resume" || op == "play" ||
       op == "pause" || op == "next" || op == "previous" ||
       op == "transfer" || op == "ghost" || op == "volume" ||
       op == "shuffle" || op == "repeat")) {
    message = "locked: resolve the tag conflict";
    return false;
  }

  // playback operations
  if (op == "play_context") {
    String playlist = jsonString(root->get("playlist"), "");
    String source = jsonString(root->get("source"), "");
    long mode = jsonLong(root->get("mode"), config_->config().play_mode);
    return playContext(playlist, source, static_cast<uint8_t>(mode), message);
  }
  if (op == "resume") {
    return resumeSession(message);
  }
  // transport operations
  if (op == "play" || op == "pause") {
    bool playing = op == "play";
    bool ok = playPause(playing);
    message = ok ? (playing ? "play queued" : "pause queued") : "refused";
    return ok;
  }
  if (op == "next") {
    bool ok = next();
    message = ok ? "next queued" : "next refused";
    return ok;
  }
  if (op == "previous") {
    bool ok = previous();
    message = ok ? "previous queued" : "previous refused";
    return ok;
  }
  // device and volume operations
  if (op == "transfer" || op == "ghost") {
    String source = jsonString(root->get("source"), "");
    bool ghost = op == "ghost";
    const JsonValue* ghost_node = root->get("ghost");
    if (ghost_node != nullptr && ghost_node->type == JsonValue::kBool &&
        ghost_node->boolean) {
      ghost = true;
    }
    return transferTo(source, ghost, message);
  }
  if (op == "volume") {
    const JsonValue* value = root->get("value");
    if (value == nullptr || !value->isNumber()) {
      message = "value must be a number 0-1";
      return false;
    }
    return setVolumeAbsolute(static_cast<float>(value->number), message);
  }
  // shuffle and repeat operations
  if (op == "shuffle") {
    const JsonValue* on = root->get("on");
    if (on == nullptr || on->type != JsonValue::kBool) {
      message = "on must be true or false";
      return false;
    }
    return setShuffleNow(on->boolean, message);
  }
  if (op == "repeat") {
    long value = jsonLong(root->get("value"), -1);
    if (value < 0 || value > 2) {
      message = "value must be 0, 1 or 2";
      return false;
    }
    return setRepeatNow(static_cast<uint8_t>(value), message);
  }
  // debug-only state injection for the two-device display and routing checks
  if (op == "inject_player") {
    auto boolMember = [&](const char* key, bool fallback) {
      const JsonValue* value = root->get(key);
      return value != nullptr && value->type == JsonValue::kBool
                 ? value->boolean
                 : fallback;
    };
    SpotifyPlayerState state;
    state.valid = boolMember("valid", true);
    state.playing = boolMember("playing", true);
    state.device_id = jsonString(root->get("device_id"), "");
    state.device_name = jsonString(root->get("device_name"), "");
    state.track_name = jsonString(root->get("track"), "Injected Track");
    state.artist_name = jsonString(root->get("artist"), "");
    state.context_uri = jsonString(root->get("context"), "");
    state.volume_percent =
        static_cast<int>(jsonLong(root->get("volume"), -1));
    applyPlayerState(state);
    message = "player state injected";
    return true;
  }
  if (op == "command_route") {
    const String id = commandDeviceId();
    const String name = commandDeviceName(id);
    message = String("command device ") +
              (name.length() > 0 ? name : String("unknown")) + " (" + id + ")";
    return true;
  }
  // status and refresh operations
  if (op == "poll") {
    return pollNow(message);
  }
  if (op == "refresh_devices") {
    return refreshDevicesNow(message);
  }
  if (op == "expire_token") {
    spotify_->debugExpireToken();
    message = spotify_->busy() ? "worker busy" : "token expiry forced";
    return true;
  }
  if (op == "force_429") {
    long seconds = jsonLong(root->get("seconds"), 5);
    spotify_->debugForceRateLimit(static_cast<int>(seconds));
    message = "next request will return 429";
    return true;
  }
  if (op == "force_worker_stall") {
    long ms = jsonLong(root->get("ms"), 60000);
    spotify_->debugForceWorkerStall(static_cast<uint32_t>(ms));
    message = "next worker job will stall";
    return true;
  }
  if (op == "drop_caches") {
    spotify_->requestDropCaches();
    message = "cache drop queued for the worker";
    return true;
  }
  if (op == "force_5xx") {
    long code = jsonLong(root->get("code"), 503);
    spotify_->debugForceServerError(static_cast<int>(code));
    message = "next request will return a synthetic 5xx";
    return true;
  }
  if (op == "set_ip") {
    String host = jsonString(root->get("host"), "");
    String ip = jsonString(root->get("ip"), "");
    bool ok = spotify_->debugSetHostIp(host, ip);
    message = ok ? String("pinned ") + host + " to " + ip
                 : String("invalid host or ip, or worker busy");
    return ok;
  }
  // dns diagnostics
  if (op == "dns") {
    IPAddress accounts;
    IPAddress api;
    uint32_t started = millis();
    bool accounts_ok = false;
    bool api_ok = false;
    {
      // the lwIP resolver is shared and not reentrant
      DnsGuard guard;
      accounts_ok = WiFi.hostByName("accounts.spotify.com", accounts);
    }
    uint32_t accounts_ms = millis() - started;
    started = millis();
    {
      DnsGuard guard;
      api_ok = WiFi.hostByName("api.spotify.com", api);
    }
    uint32_t api_ms = millis() - started;
    message = String("dns0=") + WiFi.dnsIP(0).toString() + " dns1=" +
              WiFi.dnsIP(1).toString() + " accounts=" +
              (accounts_ok ? accounts.toString() : String("fail")) + " (" +
              accounts_ms + " ms) api=" +
              (api_ok ? api.toString() : String("fail")) + " (" + api_ms +
              " ms)";
    return accounts_ok && api_ok;
  }
  // bookkeeping operations
  if (op == "set_last") {
    String player = jsonString(root->get("player"), "");
    String playlist = jsonString(root->get("playlist"), "");
    setLastPlayed(player, playlist);
    message = "last played set";
    return true;
  }
  if (op == "clear_last") {
    setLastPlayed("", "");
    message = "last played cleared";
    return true;
  }
  if (op == "cancel") {
    cancelJob("debug");
    message = "job cancelled";
    return true;
  }
  if (op == "status") {
    message = "ok";
    return true;
  }
  // fall through for unknown operations
  message = String("unknown op '") + op + "'";
  return false;
}

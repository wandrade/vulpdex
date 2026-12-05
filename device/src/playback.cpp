#include "playback.h"

#include <WiFi.h>
#include <math.h>
#include <stdio.h>

#include "config_store.h"
#include "display.h"
#include "json_util.h"
#include "led.h"
#include "log.h"
#include "state_lock.h"
#include "notification.h"
#include "selections.h"

namespace {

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

const char* repeatStateName(uint8_t value) {
  if (value == 1) {
    return "context";
  }
  if (value == 2) {
    return "track";
  }
  return "off";
}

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
    case SpotifyOp::SetVolume:
      return "volume";
    case SpotifyOp::SetShuffle:
      return "shuffle";
    case SpotifyOp::SetRepeat:
      return "repeat";
    case SpotifyOp::FetchLike:
      return "fetch_like";
    case SpotifyOp::SetLike:
      return "set_like";
    case SpotifyOp::None:
    default:
      return "none";
  }
}

}  // namespace

void PlaybackController::begin(LogService& log, NotificationService& notifications,
                               ConfigStore& config, Registries& registries,
                               SelectionStore& selections, DisplayService& display,
                               LedService& led, SpotifyClient& spotify) {
  log_ = &log;
  notifications_ = &notifications;
  config_ = &config;
  registries_ = &registries;
  selections_ = &selections;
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

void PlaybackController::loadLastPlayed() {
  last_nvs_ = last_prefs_.begin("last", false);
  if (!last_nvs_) {
    log_->warn("PLAY", "cannot open NVS namespace 'last'; last-played RAM only");
    return;
  }
  last_player_ = last_prefs_.getString("player", "");
  last_playlist_ = last_prefs_.getString("playlist", "");
}

void PlaybackController::saveLastPlayed() {
  if (!last_nvs_) {
    return;
  }
  if (last_player_.length() == 0) {
    last_prefs_.remove("player");
  } else {
    last_prefs_.putString("player", last_player_);
  }
  if (last_playlist_.length() == 0) {
    last_prefs_.remove("playlist");
  } else {
    last_prefs_.putString("playlist", last_playlist_);
  }
}

void PlaybackController::setLastPlayed(const String& player,
                                       const String& playlist) {
  StateGuard guard(__FILE__, __LINE__);
  last_player_ = player;
  last_playlist_ = playlist;
  saveLastPlayed();
  log_->info("PLAY", "last played set to player='%s' playlist='%s'",
             last_player_.c_str(), last_playlist_.c_str());
}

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

bool PlaybackController::hasTarget() const {
  StateGuard guard(__FILE__, __LINE__);
  return targetOnline();
}

bool PlaybackController::targetOnline() const {
  return target_.found && target_.online && !target_.restricted &&
         target_.id.length() > 0;
}

String PlaybackController::targetName() const {
  StateGuard guard(__FILE__, __LINE__);
  return target_.found ? target_.name : String("none");
}

bool PlaybackController::rateLimited(uint32_t now) const {
  return static_cast<int32_t>(next_allowed_ms_ - now) > 0;
}

void PlaybackController::noteRateLimit(int retry_after) {
  uint32_t seconds = retry_after > 0 ? static_cast<uint32_t>(retry_after) : 1;
  if (seconds > 300) {
    seconds = 300;
  }
  next_allowed_ms_ = millis() + seconds * 1000UL;
  ++rate_limit_events_;
  last_error_ = String("rate limited for ") + seconds + " s";
  log_->warn("PLAY", "Spotify 429: pausing requests for %lu s",
             static_cast<unsigned long>(seconds));
  if (!rate_limit_notified_) {
    rate_limit_notified_ = true;
    notifications_->emit("spotify.rate_limited",
                         static_cast<unsigned long>(seconds));
  }
}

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

bool PlaybackController::userDevice(const String& account, const String& label,
                                    SpotifyDeviceInfo& out) const {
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
  if (spotify_ == nullptr || !spotify_->configured()) {
    return target;
  }

  // Feature 55: a selected device that is online is the target. The user's
  // player is the fallback for transport/volume when no device is selected,
  // not an override for a media start.
  if (registries_ != nullptr && selections_ != nullptr) {
    int device = 0;
    bool repaired = false;
    if (SelectionStore::parseNumber(selections_->device(),
                                    Registries::kDeviceCount, device,
                                    repaired) &&
        registries_->deviceUsed(device)) {
      String source = registries_->deviceAt(device - 1).source;
      source.trim();
      if (source.length() > 0) {
        SpotifyDeviceInfo selected;
        bool online = false;
        if (deviceByName(source, selected, &online) && online &&
            !selected.restricted && selected.id.length() > 0) {
          target.found = true;
          target.online = true;
          target.restricted = false;
          target.name = selected.name;
          target.id = selected.id;
          target.source = "device";
          return target;
        }
      }
    }
  }

  if (registries_ != nullptr && selections_ != nullptr) {
    int user = 0;
    bool repaired = false;
    if (SelectionStore::parseNumber(selections_->user(),
                                    Registries::kUserCount, user, repaired) &&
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
  }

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

void PlaybackController::detectTargetChange() {
  Target next = resolveTarget();
  String key;
  if (next.found) {
    key = next.source + "|" + next.name + "|" + next.id + "|" +
          (next.online ? "1" : "0") + "|" + (next.restricted ? "1" : "0");
  } else {
    key = "none";
  }
  bool changed = key != target_key_;
  target_ = next;
  target_key_ = key;
  if (!changed) {
    return;
  }
  ++state_revision_;
  if (target_.found) {
    log_->info("PLAY", "target -> '%s' (%s, %s, id %s)", target_.name.c_str(),
               target_.source.c_str(), target_.online ? "online" : "offline",
               target_.id.length() > 0 ? "set" : "none");
  } else {
    log_->info("PLAY", "target -> none");
  }
  if (targetOnline()) {
    volume_push_pending_ = true;
    repeat_push_pending_ = true;
    volume_push_retry_ms_ = 0;
    repeat_push_retry_ms_ = 0;
  }
}

void PlaybackController::maybeSendVolumeStep() {
  if (!volume_step_pending_ || request_pending_ || spotify_->busy()) {
    return;
  }
  if (!targetOnline() || rateLimited(millis())) {
    return;
  }
  int percent = volume_step_percent_;
  if (percent < 0) {
    percent = 0;
  }
  if (percent > 100) {
    percent = 100;
  }
  if (requestVolume(target_.id, percent)) {
    volume_step_pending_ = false;
    last_volume_command_ms_ = millis();
    log_->info("PLAY", "volume step %d%% queued for '%s'", percent,
               target_.name.c_str());
  }
}

void PlaybackController::maybePushVolume() {
  if (!volume_push_pending_ || request_pending_ || spotify_->busy()) {
    return;
  }
  if (!targetOnline() || rateLimited(millis())) {
    return;
  }
  uint32_t now = millis();
  if (static_cast<int32_t>(volume_push_retry_ms_ - now) > 0) {
    return;
  }
  float stored = config_->config().stored_volume;
  if (stored > 0.0f && !have_polled_) {
    log_->debug("PLAY", "stored volume push deferred until the first poll");
    return;
  }
  if (stored > 0.0f && current_.valid && current_.playing &&
      current_.device_id == target_.id) {
    log_->info("PLAY", "stored volume push deferred: '%s' is playing",
               target_.name.c_str());
    return;
  }
  int percent = static_cast<int>(lround(stored * 100.0f));
  if (percent < 0) {
    percent = 0;
  }
  if (percent > 100) {
    percent = 100;
  }
  last_volume_command_ms_ = now;
  if (requestVolume(target_.id, percent)) {
    volume_push_pending_ = false;
    log_->info("PLAY", "stored volume %.2f queued for '%s' (%d%%)",
               static_cast<double>(stored), target_.name.c_str(), percent);
  } else {
    volume_push_retry_ms_ = now + 5000;
  }
}

void PlaybackController::maybePushRepeat() {
  uint8_t repeat = config_->config().repeat;
  if (repeat != last_repeat_) {
    last_repeat_ = repeat;
    repeat_push_pending_ = true;
  }
  if (!repeat_push_pending_ || !targetOnline() || request_pending_ ||
      spotify_->busy() || rateLimited(millis())) {
    return;
  }
  uint32_t now = millis();
  if (static_cast<int32_t>(repeat_push_retry_ms_ - now) > 0) {
    return;
  }
  const char* state = repeatStateName(repeat);
  if (requestRepeat(target_.id, state)) {
    repeat_push_pending_ = false;
    log_->info("PLAY", "repeat %s queued for '%s'", state,
               target_.name.c_str());
  } else {
    repeat_push_retry_ms_ = now + 5000;
  }
}

void PlaybackController::maybePushShuffle() {
  uint8_t mode = config_->config().play_mode;
  if (mode == last_mode_) {
    return;
  }
  last_mode_ = mode;
  if (rateLimited(millis())) {
    return;
  }
  if (!targetOnline()) {
    log_->info("PLAY", "play mode %u changed with no target; shuffle not sent",
               static_cast<unsigned>(mode));
    return;
  }
  if (mode == 2) {
    log_->info("PLAY", "shuffle skipped (Random Enhanced)");
    return;
  }
  uint32_t now = millis();
  if (static_cast<int32_t>(shuffle_retry_ms_ - now) > 0) {
    return;
  }
  if (request_pending_ || spotify_->busy()) {
    return;
  }
  if (requestShuffle(target_.id, mode == 1)) {
    log_->info("PLAY", "shuffle %s queued for '%s'", mode == 1 ? "on" : "off",
               target_.name.c_str());
  } else {
    shuffle_retry_ms_ = now + 5000;
  }
}

void PlaybackController::maybeHealth() {
  if (display_ == nullptr || spotify_ == nullptr) {
    return;
  }
  bool token = spotify_->hasToken();
  int status = spotify_->lastStatus();
  bool reachable = status >= 0;
  if (reachable) {
    if (!transport_ok_) {
      log_->info("PLAY", "Spotify reachable again");
    }
    transport_ok_ = true;
    display_->setSpotifyUnreachable(false, token);
  } else {
    if (transport_ok_) {
      log_->warn("PLAY", "Spotify unreachable; link-down timer started");
    }
    transport_ok_ = false;
    display_->setSpotifyUnreachable(true, token);
  }
}

void PlaybackController::maybeAuthNotice() {
  if (spotify_ == nullptr) {
    return;
  }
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

void PlaybackController::applyPlayerState(const SpotifyPlayerState& state) {
  ++state_revision_;
  const bool track_changed = state.track_id != like_track_id_;
  current_ = state;
  if (track_changed) {
    resetLikeState();
    like_track_id_ = state.track_id;
  }
  bool playing = state.valid && state.playing;
  // A real state change wins over the Play tap's optimistic display. Only a
  // change is reported: a poll that confirms the optimistic result must not
  // clear it before the action has had a chance to start.
  if (state.valid) {
    if (!real_state_seen_ || playing != last_real_playing_) {
      real_state_seen_ = true;
      last_real_playing_ = playing;
      if (buttons_ != nullptr) {
        buttons_->noteRealPlayback(playing);
      }
    }
  }
  if (display_ != nullptr) {
    display_->setPlaybackState(!state.valid ? "stopped"
                                            : (playing ? "playing" : "paused"));
    String text;
    if (state.valid && state.track_name.length() > 0) {
      text = state.track_name;
      if (state.artist_name.length() > 0) {
        text += " - ";
        text += state.artist_name;
      }
    }
    display_->setNowPlaying(text);
    display_->setLikeState(liked_, likeSupported());
    display_->setPlaybackProgress(state.progress_ms, state.duration_ms);
  }
  if (led_ != nullptr) {
    led_->setPlaybackPlaying(playing);
  }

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
        log_->info("PLAY", "last-played: '%s' confirmed playing, waiting %lu s",
                   record_device_name_.c_str(),
                   static_cast<unsigned long>(kRecordPlayingMs / 1000));
      }
      if (!record_done_ &&
          (now - record_confirmed_ms_) >= kRecordPlayingMs) {
        record_done_ = true;
        record_pending_ = false;
        last_player_ = record_device_name_;
        last_playlist_ = record_playlist_;
        last_recorded_ms_ = now;
        saveLastPlayed();
        log_->info("PLAY", "last played recorded: '%s' / '%s'",
                   last_player_.c_str(), last_playlist_.c_str());
      }
    }
  }

  if (!targetOnline() || !state.valid) {
    return;
  }
  if (state.device_id != target_.id || state.volume_percent < 0) {
    return;
  }
  if (state.volume_percent == 0) {
    return;
  }
  float external = static_cast<float>(state.volume_percent) / 100.0f;
  float stored = config_->config().stored_volume;
  if (fabsf(external - stored) <= kExternalThreshold) {
    return;
  }
  uint32_t now = millis();
  if (buttons_ != nullptr && buttons_->volumeRampActive()) {
    return;
  }
  if ((now - last_volume_command_ms_) < kExternalGuardMs) {
    return;
  }
  config_->setStoredVolume(external);
  last_volume_command_ms_ = now;
  ++volume_adoptions_;
  if (display_ != nullptr) {
    display_->showVolume(2000);
  }
  log_->info("PLAY", "external volume %.2f adopted on '%s' (stored was %.2f)",
             static_cast<double>(external), target_.name.c_str(),
             static_cast<double>(stored));
}

void PlaybackController::advanceJobAfterPlayer(const SpotifyPlayerState& state) {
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
    if (job_.step == JobStep::WaitSourceResult) {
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
        finishJob();
      } else {
        job_.next_ms = millis() + 2500;
      }
      return;
    }
  } else if (job_.kind == JobKind::Transfer &&
             job_.step == JobStep::WaitSourceResult) {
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
  request_pending_ = false;
  last_result_op_ = result.op;
  last_result_ok_ = result.ok;
  last_result_error_ = result.error;
  last_result_ms_ = millis();

  if (!result.ok && result.status == 429) {
    noteRateLimit(result.retry_after);
  }

  switch (result.op) {
    case SpotifyOp::FetchDevices:
      onDevices(result);
      return;
    case SpotifyOp::FetchPlayer:
      onPlayer(result);
      return;
    case SpotifyOp::SetVolume:
      last_volume_command_ms_ = millis();
      if (result.ok) {
        ++volume_pushes_;
        log_->info("PLAY", "volume command ok");
      } else {
        log_->warn("PLAY", "volume command failed: %s", result.error.c_str());
      }
      return;
    case SpotifyOp::SetRepeat:
      if (result.ok) {
        log_->info("PLAY", "repeat command ok");
      } else {
        log_->warn("PLAY", "repeat command failed: %s", result.error.c_str());
      }
      return;
    case SpotifyOp::SetShuffle:
      if (job_.kind == JobKind::Play && job_.step == JobStep::ShuffleResult) {
        onJobCommand(result);
      } else if (result.ok) {
        log_->info("PLAY", "shuffle command ok");
      } else {
        log_->warn("PLAY", "shuffle command failed: %s", result.error.c_str());
      }
      return;
    case SpotifyOp::FetchLike:
    case SpotifyOp::SetLike:
      onLike(result);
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
  ++state_revision_;
  devices_last_ms_ = millis();
  if (!result.ok) {
    devices_error_ = result.error;
    last_error_ = String("device refresh: ") + result.error;
    log_->warn("PLAY", "device refresh failed: %s", result.error.c_str());
    maybeHealth();
    return;
  }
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
  log_->info("PLAY", "device refresh: %u available (%s)",
             static_cast<unsigned>(devices_.size()),
             names.length() > 0 ? names.c_str() : "none");
  last_error_.clear();
  maybeHealth();
}

void PlaybackController::onPlayer(const SpotifyResult& result) {
  last_poll_ms_ = millis();
  if (!result.ok) {
    poll_error_ = result.error;
    last_error_ = String("player poll: ") + result.error;
    log_->debug("PLAY", "player poll failed: %s", result.error.c_str());
    maybeHealth();
    return;
  }
  ++polls_;
  poll_error_.clear();
  applyPlayerState(result.player);
  last_error_.clear();
  rate_limit_notified_ = false;
  maybeHealth();
  advanceJobAfterPlayer(result.player);
}

void PlaybackController::onCommand(const SpotifyResult& result) {
  if (result.ok) {
    log_->info("PLAY", "%s command ok", opName(result.op));
    return;
  }
  if (result.op == SpotifyOp::Next || result.op == SpotifyOp::Previous ||
      result.op == SpotifyOp::Resume || result.op == SpotifyOp::Pause) {
    notifications_->emit("play.refused", target_.name.c_str());
  }
  log_->warn("PLAY", "%s command failed: %s", opName(result.op),
             result.error.c_str());
}

void PlaybackController::onJobCommand(const SpotifyResult& result) {
  if (job_.kind == JobKind::None) {
    onCommand(result);
    return;
  }
  switch (job_.step) {
    case JobStep::PauseOtherResult:
      job_.step = JobStep::StartTransfer;
      return;
    case JobStep::TransferResult:
      if (result.ok) {
        job_.step = JobStep::WaitSource;
        job_.deadline = millis() + kSourceWaitMs;
        job_.next_ms = millis() + 1000;
        log_->info("PLAY", "transfer sent to '%s'; waiting up to %lu s",
                   job_.source_name.c_str(),
                   static_cast<unsigned long>(kSourceWaitMs / 1000));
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
        log_->warn("PLAY", "transfer to '%s' refused: %s",
                   job_.source_name.c_str(), result.error.c_str());
        finishJob();
      }
      return;
    case JobStep::ShuffleResult:
      job_.step = JobStep::StartPlay;
      return;
    case JobStep::PlayResult:
      if (!result.ok) {
        notifications_->emit("play.refused", job_.target_name.c_str());
        last_error_ = String("play refused: ") + result.error;
        log_->warn("PLAY", "play context refused on '%s': %s",
                   job_.target_name.c_str(), result.error.c_str());
        finishJob();
      } else {
        job_.step = JobStep::WaitPlaying;
        job_.deadline = millis() + kPlayingWaitMs;
        job_.next_ms = millis() + 2500;
        record_pending_ = true;
        record_done_ = false;
        record_device_name_ = job_.target_name;
        record_device_id_ = job_.target_id;
        record_playlist_ = job_.playlist;
        record_started_ms_ = millis();
        record_confirmed_ms_ = 0;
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

bool PlaybackController::requestResume(const String& device_id) {
  if (request_pending_ || spotify_->busy()) {
    return false;
  }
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
  if (!spotify_->startPause(device_id)) {
    return false;
  }
  request_pending_ = true;
  request_op_ = SpotifyOp::Pause;
  return true;
}

bool PlaybackController::requestNext(const String& device_id) {
  if (request_pending_ || spotify_->busy()) {
    return false;
  }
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
  if (!spotify_->startPrevious(device_id)) {
    return false;
  }
  request_pending_ = true;
  request_op_ = SpotifyOp::Previous;
  return true;
}

bool PlaybackController::requestVolume(const String& device_id, int percent) {
  if (request_pending_ || spotify_->busy()) {
    return false;
  }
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
  if (!spotify_->startSetShuffle(device_id, on)) {
    return false;
  }
  request_pending_ = true;
  request_op_ = SpotifyOp::SetShuffle;
  return true;
}

bool PlaybackController::requestRepeat(const String& device_id,
                                       const String& state) {
  if (request_pending_ || spotify_->busy()) {
    return false;
  }
  if (!spotify_->startSetRepeat(device_id, state)) {
    return false;
  }
  request_pending_ = true;
  request_op_ = SpotifyOp::SetRepeat;
  return true;
}

void PlaybackController::tickJobs() {
  if (job_.kind == JobKind::None || request_pending_ || spotify_->busy()) {
    return;
  }
  uint32_t now = millis();
  if (rateLimited(now)) {
    return;
  }
  switch (job_.step) {
    case JobStep::PauseOthers:
      if (requestPlayer()) {
        job_.step = JobStep::PauseOthersResult;
      }
      return;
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
    case JobStep::StartShuffle:
      if (job_.mode == 2) {
        log_->info("PLAY", "shuffle skipped (Random Enhanced)");
        job_.step = JobStep::StartPlay;
        return;
      }
      if (requestShuffle(job_.target_id, job_.mode == 1)) {
        job_.step = JobStep::ShuffleResult;
      } else {
        job_.step = JobStep::StartPlay;
      }
      return;
    case JobStep::StartPlay:
      if (job_.position_ms > 0) {
        if (requestPlayContextAt(job_.target_id, job_.playlist,
                                 job_.position_ms)) {
          job_.step = JobStep::PlayResult;
        } else {
          notifications_->emit("play.refused", job_.target_name.c_str());
          finishJob();
        }
        return;
      }
      if (requestPlayContext(job_.target_id, job_.playlist)) {
        job_.step = JobStep::PlayResult;
      } else {
        notifications_->emit("play.refused", job_.target_name.c_str());
        finishJob();
      }
      return;
    case JobStep::WaitPlaying:
      if (static_cast<int32_t>(now - job_.deadline) >= 0) {
        notifications_->emit("play.start_failed", job_.target_name.c_str());
        last_error_ = String("play did not start on ") + job_.target_name;
        log_->warn("PLAY", "playback did not start on '%s' within %lu s",
                   job_.target_name.c_str(),
                   static_cast<unsigned long>(kPlayingWaitMs / 1000));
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

void PlaybackController::failSource() {
  ++state_revision_;
  ++source_failures_;
  notifications_->emit("play.source_unavailable", job_.source_name.c_str());
  if (display_ != nullptr) {
    display_->showWarning(1);
  }
  last_error_ = String("source unavailable: ") + job_.source_name;
  log_->warn("PLAY", "source '%s' did not take the session within %lu s",
             job_.source_name.c_str(),
             static_cast<unsigned long>(kSourceWaitMs / 1000));
  finishJob();
}

void PlaybackController::finishJob() {
  ++state_revision_;
  if (job_.kind == JobKind::None) {
    return;
  }
  log_->info("PLAY", "job done (%s)",
             job_.kind == JobKind::Play ? "play" : "transfer");
  job_ = Job();
  job_pause_other_sent_ = false;
}

void PlaybackController::cancelJob(const char* reason) {
  StateGuard guard(__FILE__, __LINE__);
  if (job_.kind == JobKind::None) {
    return;
  }
  log_->warn("PLAY", "job cancelled (%s)", reason != nullptr ? reason : "request");
  job_ = Job();
  job_pause_other_sent_ = false;
}

void PlaybackController::maybeRefreshDevices() {
  if (spotify_ == nullptr || !spotify_->configured()) {
    devices_valid_ = false;
    devices_.clear();
    devices_due_ = true;
    return;
  }
  uint32_t now = millis();
  if (rateLimited(now)) {
    return;
  }
  if (!devices_due_ && (now - devices_last_ms_) < kDeviceRefreshMs) {
    return;
  }
  if (!requestDevices()) {
    return;
  }
  devices_due_ = false;
  devices_last_ms_ = now;
}

void PlaybackController::maybePoll() {
  if (spotify_ == nullptr || !spotify_->configured()) {
    return;
  }
  uint32_t now = millis();
  uint32_t interval = (current_.valid && current_.playing) ? kPollPlayingMs
                                                           : kPollIdleMs;
  if (have_polled_ && (now - last_poll_ms_) < interval) {
    return;
  }
  if (rateLimited(now)) {
    return;
  }
  if (!requestPlayer()) {
    return;
  }
  last_poll_ms_ = now;
  have_polled_ = true;
}

void PlaybackController::resetLikeState() {
  liked_ = false;
  like_known_ = false;
  like_request_active_ = false;
  like_toggle_queued_ = false;
  like_inflight_target_ = false;
  like_track_id_.clear();
  like_error_.clear();
  like_retry_ms_ = 0;
}

bool PlaybackController::requestLikeCheck(const String& track_id) {
  if (request_pending_ || spotify_->busy()) {
    return false;
  }
  if (!spotify_->startFetchLike(track_id)) {
    return false;
  }
  request_pending_ = true;
  request_op_ = SpotifyOp::FetchLike;
  return true;
}

bool PlaybackController::requestSetLike(const String& track_id, bool liked) {
  if (request_pending_ || spotify_->busy()) {
    return false;
  }
  if (!spotify_->startSetLike(track_id, liked)) {
    return false;
  }
  request_pending_ = true;
  request_op_ = SpotifyOp::SetLike;
  like_inflight_target_ = liked;
  return true;
}

void PlaybackController::maybeLike() {
  if (spotify_ == nullptr || !spotify_->configured()) {
    return;
  }
  if (!likeSupported()) {
    return;
  }
  if (like_request_active_) {
    return;
  }
  const uint32_t now = millis();
  if (like_retry_ms_ != 0 &&
      static_cast<int32_t>(now - like_retry_ms_) < 0) {
    return;
  }
  if (request_pending_ || spotify_->busy() || rateLimited(now)) {
    return;
  }
  if (like_toggle_queued_) {
    const bool target = liked_;
    if (!requestSetLike(like_track_id_, target)) {
      return;
    }
    like_request_active_ = true;
    like_toggle_queued_ = false;
    log_->info("PLAY", "like %s queued for '%s'",
               target ? "save" : "remove", current_.track_name.c_str());
    return;
  }
  if (!like_known_) {
    if (!requestLikeCheck(like_track_id_)) {
      return;
    }
    like_request_active_ = true;
  }
}

void PlaybackController::onLike(const SpotifyResult& result) {
  like_request_active_ = false;
  if (like_track_id_.length() == 0 || result.track_id != like_track_id_ ||
      result.track_id != current_.track_id) {
    return;
  }
  if (result.op == SpotifyOp::FetchLike) {
    if (!result.ok) {
      like_known_ = false;
      like_error_ = result.error;
      like_retry_ms_ = millis() + 30000;
      notifications_->emit("like.error", result.error.c_str());
      log_->warn("PLAY", "like state failed: %s", result.error.c_str());
    } else {
      if (!like_toggle_queued_) {
        liked_ = result.liked;
      }
      like_known_ = true;
      like_error_.clear();
      like_retry_ms_ = 0;
      log_->debug("PLAY", "like state for '%s': %s",
                  current_.track_name.c_str(),
                  result.liked ? "liked" : "not liked");
    }
  } else if (result.op == SpotifyOp::SetLike) {
    if (result.ok) {
      if (!like_toggle_queued_) {
        liked_ = result.liked;
      }
      like_known_ = true;
      like_error_.clear();
      like_retry_ms_ = 0;
      notifications_->emit(result.liked ? "like.liked" : "like.unliked",
                           current_.track_name.c_str());
      log_->info("PLAY", "%s '%s'",
                 result.liked ? "liked" : "unliked",
                 current_.track_name.c_str());
    } else {
      like_toggle_queued_ = false;
      liked_ = !result.liked;
      like_known_ = true;
      like_error_ = result.error;
      like_retry_ms_ = millis() + 5000;
      notifications_->emit("like.error", result.error.c_str());
      log_->warn("PLAY", "like toggle failed: %s", result.error.c_str());
    }
  }
  if (display_ != nullptr) {
    display_->setLikeState(liked_, like_known_ && likeSupported());
  }
  ++state_revision_;
  maybeLike();
}

bool PlaybackController::toggleLike(String& error) {
  StateGuard guard(__FILE__, __LINE__);
  error = "";
  if (spotify_ == nullptr || !spotify_->configured()) {
    error = "Spotify is not configured";
    notifications_->emit("like.error", error.c_str());
    return false;
  }
  if (!likeSupported()) {
    error = "No current track to like";
    notifications_->emit("like.no_track");
    return false;
  }
  liked_ = !liked_;
  like_known_ = true;
  like_toggle_queued_ = true;
  like_error_.clear();
  like_retry_ms_ = 0;
  ++state_revision_;
  if (display_ != nullptr) {
    display_->setLikeState(liked_, true);
  }
  maybeLike();
  return true;
}

bool PlaybackController::toggleLike() {
  String error;
  const bool ok = toggleLike(error);
  if (!ok) {
    log_->info("PLAY", "like tap ignored: %s", error.c_str());
  }
  return ok;
}

void PlaybackController::syncActiveUserToken() {
  if (spotify_ == nullptr || selections_ == nullptr || registries_ == nullptr) {
    return;
  }
  int user = 0;
  bool repaired = false;
  const bool valid =
      SelectionStore::parseNumber(selections_->user(),
                                  Registries::kUserCount, user, repaired) &&
      registries_->userUsed(user);
  String token;
  String label;
  const int slot = valid ? user : 0;
  if (valid) {
    token = registries_->userRefreshToken(user);
    const UserRecord record = registries_->userAt(user - 1);
    label = record.label[0] != '\0' ? String(record.label)
                                    : String(record.account);
  }
  if (slot == last_user_slot_ && token == last_user_token_) {
    return;
  }
  last_user_slot_ = slot;
  last_user_token_ = token;
  spotify_->setActiveRefreshToken(token, label);
  // The device union, player session and liked state belong to the account
  // whose token is now active. Force all three on the next pass.
  devices_due_ = true;
  have_polled_ = false;
  resetLikeState();
}

void PlaybackController::loop() {
  StateGuard guard(__FILE__, __LINE__);
  if (!begun_) {
    return;
  }
  if (WiFi.status() != WL_CONNECTED) {
    return;
  }
  syncActiveUserToken();
  detectTargetChange();

  SpotifyResult result;
  while (spotify_->takeResult(result)) {
    handleSpotifyResult(result);
  }

  tickJobs();
  maybeRefreshDevices();
  maybePoll();
  maybeLike();
  maybeSendVolumeStep();
  maybePushVolume();
  maybePushRepeat();
  maybePushShuffle();
  detectTargetChange();
  maybeAuthNotice();
}

bool PlaybackController::playContext(const String& playlist_uri,
                                     const String& source_name, uint8_t mode,
                                     String& message, long position_ms) {
  StateGuard guard(__FILE__, __LINE__);
  syncActiveUserToken();
  message = "";
  if (playlist_uri.length() == 0) {
    message = "playlist is empty";
    return false;
  }
  if (spotify_ == nullptr || !spotify_->configured()) {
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
  Target chosen;
  if (source_name.length() > 0) {
    SpotifyDeviceInfo device;
    bool online = false;
    if (!deviceByName(source_name, device, &online) || !online ||
        device.restricted || device.id.length() == 0) {
      notifications_->emit("play.source_unavailable", source_name.c_str());
      if (display_ != nullptr) {
        display_->showWarning(1);
      }
      message = String("source unavailable: ") + source_name;
      return false;
    }
    chosen.found = true;
    chosen.online = true;
    chosen.restricted = false;
    chosen.name = device.name;
    chosen.id = device.id;
    chosen.source = "named";
  } else {
    chosen = target_;
    if (!targetOnline()) {
      message = "no target player";
      return false;
    }
  }
  job_ = Job();
  job_.kind = JobKind::Play;
  job_.step = JobStep::PauseOthers;
  job_.playlist = playlist_uri;
  job_.source_name = chosen.name;
  job_.target_id = chosen.id;
  job_.target_name = chosen.name;
  job_.mode = mode;
  job_.position_ms = position_ms > 0 ? position_ms : 0;
  job_.next_ms = millis();
  last_job_started_ms_ = millis();
  message = String("play context queued for ") + chosen.name;
  log_->info("PLAY", "play queued: '%s' -> '%s' (mode %u)", playlist_uri.c_str(),
             chosen.name.c_str(), static_cast<unsigned>(mode));
  return true;
}

bool PlaybackController::resumeSession(String& message) {
  StateGuard guard(__FILE__, __LINE__);
  syncActiveUserToken();
  message = "";
  if (!targetOnline()) {
    message = "no target player";
    return false;
  }
  if (rateLimited(millis())) {
    message = "rate limited";
    return false;
  }
  if (current_.valid && current_.playing &&
      current_.device_id == target_.id) {
    message = "already playing";
    return true;
  }
  // Resume the current context at the position it had. A bare play returned
  // 200 but did not wake an inactive Connect device, so run the normal play
  // job: pause others, transfer to the target, wait for the source, then play
  // the context at the recorded position.
  if (current_.valid && current_.context_uri.length() > 0) {
    return playContext(current_.context_uri, target_.name,
                       config_->config().play_mode, message,
                       current_.progress_ms);
  }
  if (last_playlist_.length() > 0) {
    return playContext(last_playlist_, target_.name, config_->config().play_mode,
                       message);
  }
  if (requestResume(target_.id)) {
    message = "resume queued";
    return true;
  }
  message = "busy";
  return false;
}

bool PlaybackController::pausePlayback(String& message) {
  StateGuard guard(__FILE__, __LINE__);
  syncActiveUserToken();
  message = "";
  if (!targetOnline()) {
    message = "no target player";
    return false;
  }
  if (rateLimited(millis())) {
    message = "rate limited";
    return false;
  }
  if (requestPause(target_.id)) {
    message = "pause queued";
    return true;
  }
  message = "busy";
  return false;
}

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

bool PlaybackController::selectedUserPlayer(String& name, bool& online) const {
  StateGuard guard(__FILE__, __LINE__);
  name = "";
  online = false;
  if (selections_ == nullptr || registries_ == nullptr) {
    return false;
  }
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

bool PlaybackController::selectedDeviceSource(String& source) const {
  StateGuard guard(__FILE__, __LINE__);
  source = "";
  if (selections_ == nullptr || registries_ == nullptr) {
    return false;
  }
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

bool PlaybackController::realPlaying(String& player) const {
  StateGuard guard(__FILE__, __LINE__);
  player = "";
  if (!current_.valid || !current_.playing) {
    return false;
  }
  player = current_.device_name;
  return player.length() > 0;
}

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
  String trimmed = name;
  trimmed.trim();
  if (trimmed.length() == 0) {
    message = "device name is empty";
    return false;
  }
  if (rateLimited(millis())) {
    message = "rate limited";
    return false;
  }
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
  if (id.length() == 0) {
    message = String("device unavailable: ") + trimmed;
    return false;
  }
  if (requestPause(id)) {
    message = String("pause queued for ") + trimmed;
    return true;
  }
  message = "busy";
  return false;
}


bool PlaybackController::playPause(bool playing) {
  StateGuard guard(__FILE__, __LINE__);
  syncActiveUserToken();
  if (spotify_ == nullptr) {
    return false;
  }
  if (!targetOnline()) {
    log_->info("PLAY", "play/pause optimistic only (%s), no target player",
               playing ? "play" : "pause");
    return true;
  }
  String message;
  if (!playing) {
    return pausePlayback(message);
  }
  return resumeSession(message);
}

bool PlaybackController::next() {
  StateGuard guard(__FILE__, __LINE__);
  syncActiveUserToken();
  if (!targetOnline()) {
    notifications_->emit("play.no_target", "next track");
    return false;
  }
  if (rateLimited(millis())) {
    log_->info("PLAY", "next skipped: rate-limit backoff");
    return false;
  }
  if (requestNext(target_.id)) {
    return true;
  }
  log_->info("PLAY", "next skipped: Spotify request in flight");
  return false;
}

bool PlaybackController::previous() {
  StateGuard guard(__FILE__, __LINE__);
  syncActiveUserToken();
  if (!targetOnline()) {
    notifications_->emit("play.no_target", "previous track");
    return false;
  }
  if (rateLimited(millis())) {
    log_->info("PLAY", "previous skipped: rate-limit backoff");
    return false;
  }
  if (requestPrevious(target_.id)) {
    return true;
  }
  log_->info("PLAY", "previous skipped: Spotify request in flight");
  return false;
}

bool PlaybackController::volumeStep(float delta) {
  StateGuard guard(__FILE__, __LINE__);
  syncActiveUserToken();
  (void)delta;
  if (!targetOnline()) {
    notifications_->emit("play.no_target", "volume change");
    return false;
  }
  float level = config_->config().stored_volume;
  if (level < 0.0f) {
    level = 0.0f;
  }
  if (level > 1.0f) {
    level = 1.0f;
  }
  volume_step_percent_ = static_cast<int>(lround(level * 100.0f));
  volume_step_pending_ = true;
  return true;
}

bool PlaybackController::setVolumeAbsolute(float level, String& message) {
  StateGuard guard(__FILE__, __LINE__);
  syncActiveUserToken();
  message = "";
  if (level < 0.0f) {
    level = 0.0f;
  }
  if (level > 1.0f) {
    level = 1.0f;
  }
  config_->setStoredVolume(level);
  if (!targetOnline()) {
    message = "stored, no target";
    return true;
  }
  volume_step_percent_ = static_cast<int>(lround(level * 100.0f));
  volume_step_pending_ = true;
  message = "volume queued";
  return true;
}

bool PlaybackController::setShuffleNow(bool on, String& message) {
  StateGuard guard(__FILE__, __LINE__);
  syncActiveUserToken();
  message = "";
  if (!targetOnline()) {
    message = "no target player";
    return false;
  }
  if (config_->config().play_mode == 2) {
    last_mode_ = 2;
    message = "shuffle skipped (Random Enhanced)";
    log_->info("PLAY", "shuffle skipped (Random Enhanced)");
    return false;
  }
  if (rateLimited(millis())) {
    message = "rate limited";
    return false;
  }
  if (requestShuffle(target_.id, on)) {
    message = "shuffle queued";
    return true;
  }
  message = "busy";
  return false;
}

bool PlaybackController::setRepeatNow(uint8_t value, String& message) {
  StateGuard guard(__FILE__, __LINE__);
  syncActiveUserToken();
  message = "";
  if (value > 2) {
    value = 2;
  }
  config_->setRepeat(value);
  last_repeat_ = value;
  repeat_push_pending_ = true;
  message = "repeat queued";
  return true;
}

bool PlaybackController::refreshDevicesNow(String& message) {
  StateGuard guard(__FILE__, __LINE__);
  syncActiveUserToken();
  devices_due_ = true;
  if (requestDevices()) {
    devices_due_ = false;
    devices_last_ms_ = millis();
    message = "device refresh queued";
    return true;
  }
  message = spotify_->busy() ? "busy" : "not configured";
  return false;
}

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
  if (spotify_ == nullptr || !spotify_->configured()) {
    message = "spotify is not configured";
    return false;
  }
  if (source_name.length() == 0) {
    message = "source name is empty";
    return false;
  }
  if (rateLimited(millis())) {
    message = "rate limited";
    return false;
  }
  if (job_.kind != JobKind::None) {
    cancelJob("superseded by a new transfer");
  }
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
    if (display_ != nullptr) {
      display_->showWarning(1);
    }
    message = String("source unavailable: ") + source_name;
    return false;
  }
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
  StateGuard guard(__FILE__, __LINE__);
  String out;
  out.reserve(1600);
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
  out += "],\"device_count\":";
  out += static_cast<unsigned>(devices_.size());
  out += ",\"device_error\":\"";
  appendEscaped(out, devices_error_);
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
  out += "},\"playing\":";
  out += (current_.valid && current_.playing) ? "true" : "false";
  out += ",\"player\":{\"valid\":";
  out += current_.valid ? "true" : "false";
  out += ",\"device\":\"";
  appendEscaped(out, current_.device_name);
  out += "\",\"track\":\"";
  appendEscaped(out, current_.track_name);
  out += "\",\"track_id\":\"";
  appendEscaped(out, current_.track_id);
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
  out += "\"},\"liked\":";
  out += liked_ ? "true" : "false";
  out += ",\"like_known\":";
  out += like_known_ ? "true" : "false";
  out += ",\"like_supported\":";
  out += likeSupported() ? "true" : "false";
  out += ",\"like_pending\":";
  out += (like_request_active_ || like_toggle_queued_) ? "true" : "false";
  out += ",\"like_error\":\"";
  appendEscaped(out, like_error_);
  out += "\",\"stored_volume\":";
  out += String(config_->config().stored_volume, 2);
  out += ",\"poll_ms\":";
  out += static_cast<unsigned long>(
      (current_.valid && current_.playing) ? kPollPlayingMs : kPollIdleMs);
  out += ",\"last_poll_ms\":";
  out += static_cast<unsigned long>(last_poll_ms_);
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
  out += ",\"volume_adoptions\":";
  out += static_cast<unsigned long>(volume_adoptions_);
  out += ",\"rate_limits\":";
  out += static_cast<unsigned long>(rate_limit_events_);
  out += "},\"last_error\":\"";
  appendEscaped(out, last_error_);
  out += "\"}";
  return out;
}

bool PlaybackController::debugCommand(const JsonValue* root, String& message) {
  StateGuard guard(__FILE__, __LINE__);
  message = "";
  if (root == nullptr || !root->isObject()) {
    message = "body must be an object";
    return false;
  }
  String op = jsonString(root->get("op"), "");
  if (op.length() == 0) {
    message = "op is required";
    return false;
  }

  if (op == "play_context") {
    String playlist = jsonString(root->get("playlist"), "");
    String source = jsonString(root->get("source"), "");
    long mode = jsonLong(root->get("mode"), config_->config().play_mode);
    return playContext(playlist, source, static_cast<uint8_t>(mode), message);
  }
  if (op == "resume") {
    return resumeSession(message);
  }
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
  if (op == "set_ip") {
    String host = jsonString(root->get("host"), "");
    String ip = jsonString(root->get("ip"), "");
    bool ok = spotify_->debugSetHostIp(host, ip);
    message = ok ? String("pinned ") + host + " to " + ip
                 : String("invalid host or ip, or worker busy");
    return ok;
  }
  if (op == "dns") {
    IPAddress accounts;
    IPAddress api;
    uint32_t started = millis();
    bool accounts_ok = WiFi.hostByName("accounts.spotify.com", accounts);
    uint32_t accounts_ms = millis() - started;
    started = millis();
    bool api_ok = WiFi.hostByName("api.spotify.com", api);
    uint32_t api_ms = millis() - started;
    message = String("dns0=") + WiFi.dnsIP(0).toString() + " dns1=" +
              WiFi.dnsIP(1).toString() + " accounts=" +
              (accounts_ok ? accounts.toString() : String("fail")) + " (" +
              accounts_ms + " ms) api=" +
              (api_ok ? api.toString() : String("fail")) + " (" + api_ms +
              " ms)";
    return accounts_ok && api_ok;
  }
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
  message = String("unknown op '") + op + "'";
  return false;
}

#include "tag_handler.h"

#include <esp_system.h>

#include <vector>

#include "config_store.h"
#include "display.h"
#include "led.h"
#include "log.h"
#include "state_lock.h"
#include "notification.h"
#include "playback.h"
#include "reader.h"
#include "registries.h"
#include "registration.h"
#include "selections.h"
#include "slots.h"

namespace {

// registration helper shared by this file
RegistrationService registration;

// media types accepted as playable
bool acceptedType(const String& type) {
  return type == "playlist" || type == "album" || type == "artist" ||
         type == "track" || type == "show" || type == "episode";
}

// append a json escaped string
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

// format a small number with two digits
String twoDigit(int number) {
  char value[4];
  snprintf(value, sizeof(value), "%02d", number);
  return String(value);
}

}  

// wire up the services and restore selections
void TagHandler::begin(LogService& log, ReaderService& reader, SlotStore& slots,
                       Registries& registries, SelectionStore& selections,
                       PlaybackController& playback, ConfigStore& config,
                       NotificationService& notifications, DisplayService& display,
                       LedService& led) {
  log_ = &log;
  reader_ = &reader;
  slots_ = &slots;
  registries_ = &registries;
  selections_ = &selections;
  playback_ = &playback;
  config_ = &config;
  notifications_ = &notifications;
  display_ = &display;
  led_ = &led;
  // start the registration helper
  registration.begin(log, notifications, registries, playback);
  last_user_value_ = selections.user();
  last_device_value_ = selections.device();
  begun_ = true;
  log_->info("TAGS", "handler ready: last tag '%s', user '%s', device '%s'",
             last_tag_.c_str(), last_user_value_.c_str(),
             last_device_value_.c_str());
}

// copy and trim a string
String TagHandler::trimCopy(const String& value) {
  String out = value;
  out.trim();
  return out;
}

// take the first whitespace separated word
String TagHandler::firstWord(const String& value) {
  String trimmed = trimCopy(value);
  int space = trimmed.indexOf(' ');
  if (space < 0) {
    space = trimmed.indexOf('\t');
  }
  if (space >= 0) {
    trimmed = trimmed.substring(0, space);
  }
  return trimmed;
}

// reduce a media player account to its tail
String TagHandler::accountTail(const String& account) {
  String value = trimCopy(account);
  if (value.startsWith("media_player.")) {
    value = value.substring(13);
  }
  int cut = value.lastIndexOf('_');
  if (cut >= 0) {
    value = value.substring(cut + 1);
  }
  int dot = value.lastIndexOf('.');
  if (dot >= 0) {
    value = value.substring(dot + 1);
  }
  return value;
}

// map a playlist value to a tag kind
TagHandler::Kind TagHandler::kindOfPlaylist(const String& input) {
  String value = trimCopy(input);
  // empty cartridges have no kind
  if (value.length() == 0) {
    return Kind::Empty;
  }
  // literal command cartridges
  if (value == "resume") {
    return Kind::Resume;
  }
  if (value == "random") {
    return Kind::Random;
  }
  // user and device command prefixes
  if (value.startsWith("user:")) {
    return Kind::UserCommand;
  }
  if (value.startsWith("device:")) {
    return Kind::DeviceCommand;
  }
  // spotify uris need a media type
  if (value.startsWith("spotify:")) {
    int first = value.indexOf(':');
    int second = value.indexOf(':', first + 1);
    if (second > first + 1 &&
        acceptedType(value.substring(first + 1, second))) {
      return Kind::Media;
    }
    return Kind::Other;
  }
  // bare media type prefixes
  int colon = value.indexOf(':');
  if (colon > 0 && acceptedType(value.substring(0, colon))) {
    return Kind::Media;
  }
  return Kind::Other;
}

// true when a cartridge holds playable content
bool TagHandler::isPlaybackCartridge(const String& playlist) {
  Kind kind = kindOfPlaylist(playlist);
  if (kind == Kind::Empty || kind == Kind::UserCommand ||
      kind == Kind::DeviceCommand) {
    return false;
  }
  return true;
}

// turn a slot playlist into a spotify uri
String TagHandler::playlistUri(const String& playlist) {
  String value = trimCopy(playlist);
  if (value.startsWith("spotify:")) {
    return value;
  }
  // prefix bare media types
  if (value.indexOf(':') > 0) {
    return String("spotify:") + value;
  }
  return "";
}

// look up the playlist for a tag
String TagHandler::playlistForUid(const String& uid, int& slot) const {
  slot = 0;
  if (uid.length() == 0) {
    return "";
  }
  int index = -1;
  if (!slots_->findByUid(uid, index)) {
    return "";
  }
  // slot numbers are one based
  slot = index + 1;
  return trimCopy(String(slots_->at(index).playlist));
}

// derive the kind for a tag
TagHandler::Kind TagHandler::kindForUid(const String& uid,
                                        String& playlist) const {
  int slot = 0;
  playlist = playlistForUid(uid, slot);
  return kindOfPlaylist(playlist);
}

// true when the reader still holds the tag
bool TagHandler::present(const String& uid) const {
  return uid.length() > 0 && reader_->isPresent(uid);
}

// start the green ack pulse and remember the tag that earned it
void TagHandler::acknowledgeFor(const String& uid, uint32_t now) {
  led_->acknowledge();
  ack_uid_ = uid;
  ack_tracking_ = true;
  ack_presence_ = present(uid);
  ack_deadline_ = now + kAckFallbackMs;
}

// clear the acknowledgement once its tag leaves or the fallback expires
void TagHandler::clearAckIfDone(uint32_t now) {
  if (!ack_tracking_) {
    return;
  }
  const bool expired =
      static_cast<int32_t>(now - ack_deadline_) >= 0;
  const bool gone = ack_presence_ && !present(ack_uid_);
  if (!expired && !gone) {
    return;
  }
  ack_tracking_ = false;
  ack_uid_ = "";
  ack_presence_ = false;
  led_->clearTagFeedback();
}

// true when the reader is enabled and ready
bool TagHandler::readerAvailable() const {
  StateGuard guard(__FILE__, __LINE__);
  return reader_->enabled() && reader_->initialized();
}

// prefer the first published tag
String TagHandler::firstPublishedTag() const {
  if (reader_->tag1().length() > 0) {
    return reader_->tag1();
  }
  return reader_->tag2();
}

// find any present media cartridge
bool TagHandler::presentMediaPlaylist(String& playlist) const {
  String ignored;
  return presentMediaPlaylist(playlist, ignored);
}

// return the first present media playlist and uid
bool TagHandler::presentMediaPlaylist(String& playlist, String& uid) const {
  playlist = "";
  uid = "";
  // check both published tags
  const String tags[2] = {reader_->tag1(), reader_->tag2()};
  for (const String& tag : tags) {
    if (tag.length() == 0) {
      continue;
    }
    String value;
    Kind kind = kindForUid(tag, value);
    if (kind == Kind::Media) {
      playlist = value;
      uid = tag;
      return true;
    }
  }
  return false;
}

// true when any present tag is a playback cartridge
bool TagHandler::presentPlaybackCartridge() const {
  const String tags[2] = {reader_->tag1(), reader_->tag2()};
  for (const String& tag : tags) {
    if (tag.length() == 0) {
      continue;
    }
    String value;
    kindForUid(tag, value);
    if (isPlaybackCartridge(value)) {
      return true;
    }
  }
  return false;
}

// remember and show the random pick
void TagHandler::setRandomPick(const String& name) {
  random_pick_ = trimCopy(name);
  display_->setRandomPick(random_pick_);
}

// drop the random pick if set
void TagHandler::clearRandomPick() {
  if (random_pick_.length() == 0) {
    return;
  }
  random_pick_ = "";
  display_->setRandomPick("");
}

// drive tag changes and pending actions
void TagHandler::loop() {
  StateGuard guard(__FILE__, __LINE__);
  // wait until begin has run
  if (!begun_) {
    return;
  }
  uint32_t now = millis();

  // ignore tags until the first poll settles
  if (!startup_done_) {
    if (reader_->successes() == 0) {
      return;
    }
    startup_done_ = true;
    presence_[0] = Presence();
    presence_[1] = Presence();
    const String tags[2] = {reader_->tag1(), reader_->tag2()};
    // seed presence from the first poll
    for (int i = 0; i < 2; ++i) {
      if (tags[i].length() > 0) {
        presence_[i].uid = tags[i];
        presence_[i].since = now;
      }
    }
    log_->info("TAGS",
               "initial reader snapshot settled: '%s' / '%s'; boot tags do "
               "not start, pause or register",
               presence_[0].uid.length() > 0 ? presence_[0].uid.c_str() : "none",
               presence_[1].uid.length() > 0 ? presence_[1].uid.c_str() : "none");
    return;
  }

  // reconcile presence then run pending actions
  reconcile(now);
  clearAckIfDone(now);
  processPair(now);
  processRemoval(now);
  processFollow(now);
}

// sync presence with the published tags
void TagHandler::reconcile(uint32_t now) {
  String pub[2] = {reader_->tag1(), reader_->tag2()};

  
  // remove tags that are no longer published
  for (int i = 0; i < 2; ++i) {
    if (presence_[i].uid.length() == 0) {
      continue;
    }
    bool found = presence_[i].uid == pub[0] || presence_[i].uid == pub[1];
    if (!found) {
      String removed = presence_[i].uid;
      presence_[i] = Presence();
      onRemoval(removed, now);
    }
  }

  
  // handle tags that appeared
  for (int p = 0; p < 2; ++p) {
    const String& uid = pub[p];
    if (uid.length() == 0) {
      continue;
    }
    bool known = false;
    for (int i = 0; i < 2; ++i) {
      if (presence_[i].uid == uid) {
        known = true;
        break;
      }
    }
    if (known) {
      continue;
    }

    // find the other tag still present
    String other;
    uint32_t other_since = 0;
    for (int i = 0; i < 2; ++i) {
      if (presence_[i].uid.length() == 0 || presence_[i].uid == uid) {
        continue;
      }
      if (presence_[i].uid == pub[0] || presence_[i].uid == pub[1]) {
        other = presence_[i].uid;
        other_since = presence_[i].since;
        break;
      }
    }

    onAddition(uid, now, other, other_since);

    for (int i = 0; i < 2; ++i) {
      if (presence_[i].uid.length() == 0) {
        presence_[i].uid = uid;
        presence_[i].since = now;
        break;
      }
    }
  }
}

// act on a tag that just appeared
void TagHandler::onAddition(const String& uid, uint32_t now,
                            const String& other_uid, uint32_t other_since) {
  ++additions_;
  log_->info("TAGS", "tag %s placed (other '%s' age %lu ms)", uid.c_str(),
             other_uid.length() > 0 ? other_uid.c_str() : "none",
             static_cast<unsigned long>(
                 other_uid.length() > 0 ? now - other_since : 0));

  // ignore a repeat of the current mapping
  if (uid == last_tag_) {
    ++duplicate_suppressions_;
    log_->info("TAGS", "duplicate of current mapping %s suppressed",
               uid.c_str());
    return;
  }

  int slot = 0;
  String playlist = playlistForUid(uid, slot);
  if (slot == 0) {
    
    // tags without a slot go to the add path
    ++unknown_skips_;
    log_->info("TAGS", "tag %s has no slot; add path owns it", uid.c_str());
    return;
  }

  // decide what this tag does
  Kind kind = kindOfPlaylist(playlist);

  
  
  
  // register a person tag read
  if (kind == Kind::UserCommand) {
    int cartridge_user = resolveUser(playlist.substring(5), *registries_);
    registration.onPersonTagRead(uid, cartridge_user, slot);
  }

  
  
  
  // queue a command and media pair
  if (other_uid.length() > 0 && other_uid != uid &&
      (now - other_since) > kPairOtherAgeMs) {
    String other_playlist;
    Kind other_kind = kindForUid(other_uid, other_playlist);
    bool trigger_command =
        kind == Kind::UserCommand || kind == Kind::DeviceCommand;
    bool other_command =
        other_kind == Kind::UserCommand || other_kind == Kind::DeviceCommand;
    bool combo = (kind == Kind::Media && other_command) ||
                 (trigger_command && other_kind == Kind::Media);
    if (combo) {
      pair_.active = true;
      pair_.trigger = uid;
      pair_.media = kind == Kind::Media ? uid : other_uid;
      pair_.command_uid = trigger_command ? uid : other_uid;
      pair_.command_playlist = trigger_command ? playlist : other_playlist;
      pair_.due = now + kPairSettleMs;
      log_->info("TAGS",
                 "pair queued: command %s over media %s in %lu ms",
                 pair_.command_playlist.c_str(), pair_.media.c_str(),
                 static_cast<unsigned long>(kPairSettleMs));
      return;
    }
  }

  // otherwise run the tag on its own
  processIndividual(uid, kind, playlist, slot);
}

// run a single tag by its kind
void TagHandler::processIndividual(const String& uid, Kind kind,
                                   const String& playlist, int slot) {
  switch (kind) {
    // user command cartridges
    case Kind::UserCommand: {
      String arg = playlist.substring(5);
      applyUserCommand(arg, false, uid);
      return;
    }
    case Kind::DeviceCommand: {
      String arg = playlist.substring(7);
      applyDeviceCommand(arg, false, uid);
      return;
    }
    // resume and random cartridges
    case Kind::Resume:
      playback_->setTagLatencyOrigin(reader_->lastChangeMs());
      handleResume(uid);
      return;
    case Kind::Random:
      playback_->setTagLatencyOrigin(reader_->lastChangeMs());
      handleRandom(uid);
      return;
    // media cartridges start playback
    case Kind::Media:
      playback_->setTagLatencyOrigin(reader_->lastChangeMs());
      startMedia(uid, playlist, slot > 0 ? String(slots_->at(slot - 1).name) : "",
                 false);
      return;
    case Kind::Empty:
      // empty and unknown cartridges do nothing
      log_->info("TAGS", "tag %s is an empty cartridge; nothing to play",
                 uid.c_str());
      return;
    case Kind::Other:
    default:
      log_->info("TAGS", "tag %s has no playable or command value '%s'",
                 uid.c_str(), playlist.c_str());
      return;
  }
}

// apply a paired command once it settles
void TagHandler::processPair(uint32_t now) {
  if (!pair_.active || static_cast<int32_t>(now - pair_.due) < 0) {
    return;
  }
  pair_.active = false;
  // discard the pair if any tag left
  if (!present(pair_.trigger) || !present(pair_.media) ||
      !present(pair_.command_uid)) {
    log_->info("TAGS", "pair discarded: a tag left before the settle");
    return;
  }
  String command_playlist;
  // the command tag must still be a command
  Kind kind = kindForUid(pair_.command_uid, command_playlist);
  if (kind != Kind::UserCommand && kind != Kind::DeviceCommand) {
    log_->info("TAGS", "pair discarded: command no longer present");
    return;
  }
  bool ok = false;
  if (kind == Kind::UserCommand) {
    // a pair only changes the selection
    ok = applyUserCommand(command_playlist.substring(5), true, pair_.command_uid);
  } else {
    ok = applyDeviceCommand(command_playlist.substring(7), true,
                            pair_.command_uid);
  }
  if (ok) {
    ++pairs_;
    log_->info("TAGS", "pair applied: command only, no start or pause");
  }
}

// clear tag state when a tag leaves
void TagHandler::onRemoval(const String& uid, uint32_t now) {
  ++removals_;
  // only a cartridge we started should auto-pause
  const bool had_mapping = last_tag_.length() > 0;
  // clear the last tag and random pick
  last_tag_ = "";
  clearRandomPick();
  log_->info("TAGS", "tag %s removed; last tag and random pick cleared",
             uid.c_str());

  // stop removal if another cartridge remains
  if (presentPlaybackCartridge()) {
    removal_pending_ = false;
    removal_player_ = "";
    log_->info("TAGS", "removal: a playback cartridge remains; no pause");
    return;
  }

  // pause the player that is actually playing after a settle delay
  String player;
  if (had_mapping && playback_->realPlaying(player)) {
    removal_pending_ = true;
    removal_player_ = player;
    removal_due_ = now + kRemovalSettleMs;
    removal_retry_at_ = 0;
    removal_deadline_ = now + kRemovalSettleMs + kRemovalTimeoutMs;
    log_->info("TAGS", "removal: '%s' is really playing; pause in %lu ms",
               player.c_str(),
               static_cast<unsigned long>(kRemovalSettleMs));
  } else {
    // nothing to pause
    removal_pending_ = false;
    removal_player_ = "";
    log_->info("TAGS", "removal: nothing started by a tag is playing");
  }
}

// pause after the removal settle, retrying while the request slot is busy
void TagHandler::processRemoval(uint32_t now) {
  if (!removal_pending_ || static_cast<int32_t>(now - removal_due_) < 0) {
    return;
  }
  // cancel if a cartridge returned
  if (presentPlaybackCartridge()) {
    removal_pending_ = false;
    removal_player_ = "";
    log_->info("TAGS", "auto-pause cancelled: a playback cartridge returned");
    return;
  }
  if (static_cast<int32_t>(now - removal_retry_at_) < 0) {
    return;
  }
  // pause the player that removed the tag
  String message;
  if (playback_->pauseDeviceByName(removal_player_, message)) {
    ++auto_pauses_;
    log_->info("TAGS", "auto-pause queued for '%s' after the removal settle",
               removal_player_.c_str());
    removal_pending_ = false;
    removal_player_ = "";
    return;
  }
  // keep the intent and retry; a transient busy slot must not lose it
  if (static_cast<int32_t>(now - removal_deadline_) >= 0) {
    removal_pending_ = false;
    log_->warn("TAGS", "auto-pause gave up for '%s' after %lu s: %s",
               removal_player_.c_str(),
               static_cast<unsigned long>(kRemovalTimeoutMs / 1000),
               message.c_str());
    notifications_->emit("play.refused", removal_player_.c_str());
    removal_player_ = "";
    return;
  }
  removal_retry_at_ = now + kRemovalRetryMs;
  log_->debug("TAGS", "auto-pause deferred for '%s': %s (retry in %lu ms)",
              removal_player_.c_str(), message.c_str(),
              static_cast<unsigned long>(kRemovalRetryMs));
}

// match a user by number, label or account
int TagHandler::resolveUser(const String& input, Registries& registries) {
  String arg = trimCopy(input);
  if (arg.length() == 0) {
    return 0;
  }
  bool digits = true;
  for (size_t i = 0; i < arg.length(); ++i) {
    if (arg[i] < '0' || arg[i] > '9') {
      digits = false;
      break;
    }
  }
  // numeric input is a user number
  if (digits) {
    int number = arg.toInt();
    if (number < 1 || number > Registries::kUserCount) {
      return 0;
    }
    return registries.userUsed(number) ? number : 0;
  }
  // otherwise match by label or account
  String target = Registries::normalizeDeviceName(arg);
  for (int i = 1; i <= Registries::kUserCount; ++i) {
    if (!registries.userUsed(i)) {
      continue;
    }
    const UserRecord& record = registries.userAt(i - 1);
    if (Registries::normalizeDeviceName(String(record.label)) == target ||
        Registries::normalizeDeviceName(String(record.account)) == target ||
        Registries::normalizeDeviceName(accountTail(String(record.account))) ==
            target) {
      return i;
    }
  }
  return 0;
}

// match a device by number, alias or source
int TagHandler::resolveDevice(const String& input, Registries& registries) {
  String arg = trimCopy(input);
  if (arg.length() == 0) {
    return 0;
  }
  bool digits = true;
  for (size_t i = 0; i < arg.length(); ++i) {
    if (arg[i] < '0' || arg[i] > '9') {
      digits = false;
      break;
    }
  }
  // numeric input is a device number
  if (digits) {
    int number = arg.toInt();
    if (number < 1 || number > Registries::kDeviceCount) {
      return 0;
    }
    return registries.deviceUsed(number) ? number : 0;
  }
  String target = Registries::normalizeDeviceName(arg);
  
  // try aliases first
  for (int i = 1; i <= Registries::kDeviceCount; ++i) {
    if (!registries.deviceUsed(i)) {
      continue;
    }
    const DeviceRecord device = registries.deviceAt(i - 1);
    if (device.alias[0] != '\0' &&
        Registries::normalizeDeviceName(String(device.alias)) == target) {
      return i;
    }
  }
  
  
  // then match the raw source
  for (int i = 1; i <= Registries::kDeviceCount; ++i) {
    if (!registries.deviceUsed(i)) {
      continue;
    }
    if (Registries::normalizeDeviceName(
            String(registries.deviceAt(i - 1).source)) == target) {
      return i;
    }
  }
  return 0;
}

// resolve and apply a user selection
bool TagHandler::applyUserCommand(const String& arg, bool pair,
                                  const String& trigger) {
  int user = resolveUser(arg, *registries_);
  // report an unknown user
  if (user == 0) {
    notifications_->emit(pair ? "cmd.unknown_user_tag" : "cmd.unknown_user",
                         pair ? trigger.c_str() : arg.c_str());
    log_->warn("TAGS", "unknown user '%s'%s", arg.c_str(),
               pair ? " from the paired command tag" : "");
    return false;
  }
  // store the selection and acknowledge it
  selections_->setUser(SelectionStore::canonical(user), nullptr, "user-tag");
  clearRandomPick();
  acknowledgeFor(trigger, millis());
  ++user_commands_;
  // a paired command only sets the selection
  if (pair) {
    last_user_value_ = selections_->user();
    user_follow_pending_ = false;
  }
  log_->info("TAGS", "user command '%s' -> %02d%s", arg.c_str(), user,
             pair ? " (pair: selection only)" : "");
  return true;
}

// resolve and apply a device selection
bool TagHandler::applyDeviceCommand(const String& arg, bool pair,
                                    const String& trigger) {
  int device = resolveDevice(arg, *registries_);
  // report an unknown device
  if (device == 0) {
    notifications_->emit(pair ? "cmd.unknown_device_tag" : "cmd.unknown_device",
                         pair ? trigger.c_str() : arg.c_str());
    log_->warn("TAGS", "unknown device '%s'%s", arg.c_str(),
               pair ? " from the paired command tag" : "");
    return false;
  }
  // store the selection and acknowledge it
  selections_->setDevice(SelectionStore::canonical(device), nullptr,
                         "device-tag");
  clearRandomPick();
  acknowledgeFor(trigger, millis());
  ++device_commands_;
  // a paired command only sets the selection
  if (pair) {
    last_device_value_ = selections_->device();
    device_follow_pending_ = false;
  }
  log_->info("TAGS", "device command '%s' -> %02d%s", arg.c_str(), device,
             pair ? " (pair: selection only)" : "");
  return true;
}

// resume the current user's last session
bool TagHandler::handleResume(const String& uid) {
  int user = 0;
  bool repaired = false;
  // refuse without a valid current user
  if (!SelectionStore::parseNumber(selections_->user(),
                                   Registries::kUserCount, user, repaired) ||
      !registries_->userUsed(user)) {
    notifications_->emit("cmd.no_current_user");
    log_->info("TAGS", "resume refused: no current user");
    return false;
  }
  String player;
  bool online = false;
  if (!playback_->deviceSelected()) {
    // with no device selected, the user player is the target and must be
    // online
    if (!playback_->selectedUserPlayer(player, online) || !online) {
      notifications_->emit("cmd.user_unavailable");
      log_->warn("TAGS", "resume refused: user %02d is unavailable", user);
      return false;
    }
  }
  String message;
  // resume and report failures
  if (!playback_->resumeSession(message)) {
    if (message.indexOf("device.unavailable") == 0) {
      notifications_->emit("cmd.user_unavailable");
    } else if (message == "no target player") {
      notifications_->emit("cmd.user_unavailable");
    } else {
      notifications_->emit("play.refused", player.c_str());
    }
    log_->warn("TAGS", "resume refused: %s", message.c_str());
    return false;
  }
  // accept the tag immediately: green ack and an optimistic display start
  acknowledgeFor(uid, millis());
  display_->setPlaybackState("playing");
  last_tag_ = uid;
  clearRandomPick();
  ++resumes_;
  const String accepted_on =
      player.length() > 0 ? player : playback_->targetName();
  log_->info("TAGS", "resume command accepted on '%s'", accepted_on.c_str());
  return true;
}

// start a random media cartridge
bool TagHandler::handleRandom(const String& uid) {
  clearRandomPick();
  // collect media cartridges with a tag
  std::vector<int> candidates;
  candidates.reserve(slots_->count());
  for (int i = 0; i < slots_->count(); ++i) {
    if (slots_->at(i).rfid[0] == '\0') {
      continue;
    }
    String playlist = trimCopy(String(slots_->at(i).playlist));
    if (kindOfPlaylist(playlist) == Kind::Media) {
      candidates.push_back(i);
    }
  }
  // refuse when nothing qualifies
  if (candidates.empty()) {
    notifications_->emit("cmd.no_music_cartridge");
    log_->info("TAGS", "random refused: no qualifying music cartridge");
    return false;
  }
  // pick one at random
  uint32_t pick = esp_random() % static_cast<uint32_t>(candidates.size());
  int index = candidates[pick];
  String playlist = trimCopy(String(slots_->at(index).playlist));
  String name = trimCopy(String(slots_->at(index).name));
  // fall back to the slot number as a name
  if (name.length() == 0) {
    name = twoDigit(index + 1);
  }
  log_->info("TAGS", "random picked slot %02d '%s' (%s) of %u candidates",
             index + 1, name.c_str(), playlist.c_str(),
             static_cast<unsigned>(candidates.size()));
  // start the pick as a media cartridge
  if (!startMedia(uid, playlist, name, true)) {
    log_->warn("TAGS", "random pick %02d could not start", index + 1);
    return false;
  }
  ++randoms_;
  return true;
}

// start playback for a media cartridge
bool TagHandler::startMedia(const String& uid, const String& playlist,
                            const String& name, bool random) {
  // refuse an empty playlist
  if (playlist.length() == 0) {
    notifications_->emit("play.refused", name.length() > 0 ? name.c_str()
                                                          : "empty slot");
    log_->warn("TAGS", "media tag %s has an empty playlist", uid.c_str());
    return false;
  }
  // require a valid current user
  int user = 0;
  bool repaired = false;
  if (!SelectionStore::parseNumber(selections_->user(),
                                   Registries::kUserCount, user, repaired) ||
      !registries_->userUsed(user)) {
    notifications_->emit("cmd.no_current_user");
    log_->warn("TAGS", "media tag %s refused: no current user", uid.c_str());
    return false;
  }
  
  
  // the owner's device selection is authoritative: when a device is selected
  // it is the only target. Fall back to the user's player only when no device
  // is selected at all.
  String source;
  if (playback_->deviceSelected()) {
    if (!playback_->selectedDeviceSource(source) ||
        !playback_->deviceAvailable(source)) {
      notifications_->emit("play.refused",
                           name.length() > 0 ? name.c_str() : "device");
      log_->warn("TAGS", "media tag %s refused: %s", uid.c_str(),
                 playback_->selectedDeviceUnavailable().c_str());
      return false;
    }
  } else {
    String user_player;
    bool user_online = false;
    if (playback_->selectedUserPlayer(user_player, user_online) && user_online) {
      source = user_player;
    } else {
      source = "";
    }
  }
  // start playback and report refusals
  String message;
  if (!playback_->playContext(playlistUri(playlist), source,
                              config_->config().play_mode, message)) {
    notifications_->emit("play.refused", name.length() > 0 ? name.c_str()
                                                          : "no target player");
    log_->warn("TAGS", "media tag %s play refused: %s", uid.c_str(),
               message.c_str());
    return false;
  }
  // accept the tag immediately: green ack and an optimistic display start
  acknowledgeFor(uid, millis());
  display_->setPlaybackState("playing");
  display_->setNowPlaying(name.length() > 0 ? name : String("Starting..."));
  // record the mapping after a successful start
  last_tag_ = uid;
  ++media_starts_;
  if (random) {
    setRandomPick(name);
  } else {
    clearRandomPick();
  }
  log_->info("TAGS", "media '%s' (%s) queued on '%s' for user %02d%s",
             name.c_str(), playlist.c_str(),
             source.length() > 0 ? source.c_str() : "last player", user,
             random ? " (random)" : "");
  return true;
}

// move playback to the new user's player
void TagHandler::followUser() {
  // a selected device is the only target; do not move playback to a user
  // player while one is selected
  if (playback_->deviceSelected()) {
    log_->info("TAGS", "follow user skipped: a device is selected (target is "
                       "that device only)");
    return;
  }
  String playlist;
  String media_uid;
  // need a media cartridge present
  if (!presentMediaPlaylist(playlist, media_uid)) {
    log_->info("TAGS", "follow user skipped: no media cartridge present");
    return;
  }
  String playing;
  // and something currently playing
  if (!playback_->realPlaying(playing)) {
    log_->info("TAGS", "follow user skipped: nothing is playing");
    return;
  }
  String new_player;
  bool online = false;
  // the new user's player must be online
  if (!playback_->selectedUserPlayer(new_player, online) || !online) {
    ++follow_refusals_;
    notifications_->emit("play.follow_unavailable");
    log_->warn("TAGS", "follow user refused: the new user's player is "
                       "unavailable");
    return;
  }
  // skip when it is the same player
  if (Registries::normalizeDeviceName(new_player) ==
      Registries::normalizeDeviceName(playing)) {
    log_->info("TAGS", "follow user: same player '%s', no-op",
               new_player.c_str());
    return;
  }
  // restart the cartridge on the new player
  String message;
  if (!playback_->playContext(playlistUri(playlist), new_player,
                              config_->config().play_mode, message)) {
    ++follow_refusals_;
    log_->warn("TAGS", "follow user failed: %s", message.c_str());
    notifications_->emit("play.follow_unavailable");
    return;
  }
  ++user_follows_;
  log_->info("TAGS",
             "follow user: moving '%s' from '%s' to '%s' (pause, transfer, "
             "shuffle, restart)",
             playlist.c_str(), playing.c_str(), new_player.c_str());
}

// move playback to the selected device
void TagHandler::followDevice() {
  String source;
  // need a valid selected device
  if (!playback_->selectedDeviceSource(source)) {
    log_->info("TAGS", "follow device skipped: no valid device selected");
    return;
  }
  String playing;
  // and something currently playing
  if (!playback_->realPlaying(playing)) {
    log_->info("TAGS", "follow device skipped: nothing is playing");
    return;
  }
  // the current user's player must be playing
  if (!playback_->userPlayerPlaying()) {
    log_->info("TAGS", "follow device skipped: the selected user's player is "
                       "not playing");
    return;
  }
  // skip when it is the same player
  if (Registries::normalizeDeviceName(source) ==
      Registries::normalizeDeviceName(playing)) {
    log_->info("TAGS", "follow device: same player '%s', no-op", source.c_str());
    return;
  }
  // refuse an unavailable device
  if (!playback_->deviceAvailable(source)) {
    ++follow_refusals_;
    display_->showWarning(1);
    notifications_->emit("play.follow_unavailable");
    log_->warn("TAGS", "follow device refused: '%s' is unavailable",
               source.c_str());
    return;
  }
  String message;
  // transfer without starting playback
  if (!playback_->transferTo(source, false, message)) {
    ++follow_refusals_;
    notifications_->emit("play.follow_unavailable");
    log_->warn("TAGS", "follow device transfer failed: %s", message.c_str());
    return;
  }
  ++device_follows_;
  log_->info("TAGS", "follow device: transfer only to '%s', no start",
             source.c_str());
}

// follow selection changes after a settle
void TagHandler::processFollow(uint32_t now) {
  String user = selections_->user();
  String device = selections_->device();
  // detect a user change
  if (user != last_user_value_) {
    last_user_value_ = user;
    user_follow_pending_ = true;
    user_follow_due_ = now + kFollowSettleMs;
    log_->info("TAGS", "user change to '%s'; follow settles in %lu ms",
               user.c_str(), static_cast<unsigned long>(kFollowSettleMs));
  }
  // detect a device change
  if (device != last_device_value_) {
    last_device_value_ = device;
    device_follow_pending_ = true;
    device_follow_due_ = now + kFollowSettleMs;
    log_->info("TAGS", "device change to '%s'; follow settles in %lu ms",
               device.c_str(), static_cast<unsigned long>(kFollowSettleMs));
  }
  // run each follow when its settle ends
  if (user_follow_pending_ &&
      static_cast<int32_t>(now - user_follow_due_) >= 0) {
    user_follow_pending_ = false;
    followUser();
  }
  if (device_follow_pending_ &&
      static_cast<int32_t>(now - device_follow_due_) >= 0) {
    device_follow_pending_ = false;
    followDevice();
  }
}

// handle a play or pause tap
bool TagHandler::playStop(String& message, bool& playing) {
  StateGuard guard(__FILE__, __LINE__);
  message = "";
  playing = false;
  // refuse when the tag sensor is down
  if (!readerAvailable()) {
    notifications_->emit("play.tag_sensor_unavailable");
    message = "tag sensor unavailable";
    log_->warn("TAGS", "play tap ignored: tag sensor unavailable");
    return false;
  }

  
  // pause whatever is actually playing, not only the selected device
  String player;
  if (playback_->realPlaying(player)) {
    String pause_message;
    if (!playback_->pauseDeviceByName(player, pause_message)) {
      // do not report a pause the device refused
      notifications_->emit("play.refused", player.c_str());
      message = pause_message.length() > 0 ? pause_message : "pause failed";
      log_->warn("TAGS", "play tap pause failed: %s", message.c_str());
      return false;
    }
    playing = false;
    message = String("pause ") + player;
    return true;
  }

  
  // otherwise start the present cartridge
  String uid = firstPublishedTag();
  if (uid.length() > 0) {
    String playlist;
    Kind kind = kindForUid(uid, playlist);
    if (kind == Kind::Media) {
      int slot = 0;
      playlistForUid(uid, slot);
      String name = slot > 0 ? trimCopy(String(slots_->at(slot - 1).name)) : "";
      bool ok = startMedia(uid, playlist, name, false);
      playing = ok;
      message = ok ? "start cartridge" : "cartridge refused";
      return ok;
    }
    if (kind == Kind::Resume) {
      bool ok = handleResume(uid);
      playing = ok;
      message = ok ? "resume cartridge" : "resume refused";
      return ok;
    }
    if (kind == Kind::Random) {
      bool ok = handleRandom(uid);
      playing = ok;
      message = ok ? "random cartridge" : "random refused";
      return ok;
    }
  }

  
  // fall back to resuming the last session
  bool ok = playback_->resumeSession(message);
  if (!ok) {
    notifications_->emit("play.no_target", "Play");
    log_->info("TAGS", "play tap: no last session to resume (%s)",
               message.c_str());
    return false;
  }
  playing = true;
  message = "resume last session";
  return true;
}

// debug entry point for tag commands
bool TagHandler::debugCommand(const String& op, const String& arg,
                              String& message) {
  StateGuard guard(__FILE__, __LINE__);
  return command(op, arg, message, "debug");
}

// dispatch a tag command by name
bool TagHandler::command(const String& op, const String& arg, String& message,
                         const String& source) {
  StateGuard guard(__FILE__, __LINE__);
  message = "";
  // resume command
  if (op == "resume") {
    message = handleResume(source) ? "resume accepted" : "resume refused";
    return message == "resume accepted";
  }
  // random command
  if (op == "random") {
    message = handleRandom(source) ? "random accepted" : "random refused";
    return message == "random accepted";
  }
  // selection commands
  if (op == "user") {
    message = applyUserCommand(arg, false, source) ? "user applied"
                                                   : "unknown user";
    return message == "user applied";
  }
  if (op == "device") {
    message = applyDeviceCommand(arg, false, source) ? "device applied"
                                                     : "unknown device";
    return message == "device applied";
  }
  // status command
  if (op == "status") {
    message = "ok";
    return true;
  }
  // reject an unknown op
  message = String("unknown op '") + op + "'";
  return false;
}

// build the status json
String TagHandler::statusJson() {
  StateGuard guard(__FILE__, __LINE__);
  // reserve space for the response
  String out;
  out.reserve(900);
  // reader and presence state
  out += "{\"startup_done\":";
  out += startup_done_ ? "true" : "false";
  out += ",\"reader_available\":";
  out += readerAvailable() ? "true" : "false";
  out += ",\"initial\":[\"";
  appendEscaped(out, presence_[0].uid);
  out += "\",\"";
  appendEscaped(out, presence_[1].uid);
  out += "\"],\"initial_age_ms\":[";
  uint32_t now = millis();
  out += presence_[0].uid.length() > 0 ? static_cast<unsigned long>(now - presence_[0].since) : 0UL;
  out += ',';
  out += presence_[1].uid.length() > 0 ? static_cast<unsigned long>(now - presence_[1].since) : 0UL;
  // last tag and random pick
  out += "],\"last_tag\":\"";
  appendEscaped(out, last_tag_);
  out += "\",\"random_pick\":\"";
  appendEscaped(out, random_pick_);
  // pending pair and removal state
  out += "\",\"pair\":{\"active\":";
  out += pair_.active ? "true" : "false";
  out += ",\"trigger\":\"";
  appendEscaped(out, pair_.trigger);
  out += "\",\"media\":\"";
  appendEscaped(out, pair_.media);
  out += "\",\"command\":\"";
  appendEscaped(out, pair_.command_playlist);
  out += "\",\"remaining_ms\":";
  out += pair_.active && static_cast<int32_t>(pair_.due - now) > 0
             ? static_cast<unsigned long>(pair_.due - now)
             : 0UL;
  out += "},\"removal\":{\"pending\":";
  out += removal_pending_ ? "true" : "false";
  out += ",\"player\":\"";
  appendEscaped(out, removal_player_);
  out += "\",\"remaining_ms\":";
  out += removal_pending_ && static_cast<int32_t>(removal_due_ - now) > 0
             ? static_cast<unsigned long>(removal_due_ - now)
             : 0UL;
  out += ",\"playback_cartridge\":";
  out += presentPlaybackCartridge() ? "true" : "false";
  // follow state
  out += "},\"follow\":{\"user_pending\":";
  out += user_follow_pending_ ? "true" : "false";
  out += ",\"device_pending\":";
  out += device_follow_pending_ ? "true" : "false";
  out += ",\"user\":\"";
  appendEscaped(out, last_user_value_);
  out += "\",\"device\":\"";
  appendEscaped(out, last_device_value_);
  // activity counters
  out += "\"},\"counters\":{\"additions\":";
  out += static_cast<unsigned long>(additions_);
  out += ",\"media_starts\":";
  out += static_cast<unsigned long>(media_starts_);
  out += ",\"resumes\":";
  out += static_cast<unsigned long>(resumes_);
  out += ",\"randoms\":";
  out += static_cast<unsigned long>(randoms_);
  out += ",\"user_commands\":";
  out += static_cast<unsigned long>(user_commands_);
  out += ",\"device_commands\":";
  out += static_cast<unsigned long>(device_commands_);
  out += ",\"pairs\":";
  out += static_cast<unsigned long>(pairs_);
  out += ",\"removals\":";
  out += static_cast<unsigned long>(removals_);
  out += ",\"auto_pauses\":";
  out += static_cast<unsigned long>(auto_pauses_);
  out += ",\"user_follows\":";
  out += static_cast<unsigned long>(user_follows_);
  out += ",\"device_follows\":";
  out += static_cast<unsigned long>(device_follows_);
  out += ",\"follow_refusals\":";
  out += static_cast<unsigned long>(follow_refusals_);
  out += ",\"duplicate_suppressions\":";
  out += static_cast<unsigned long>(duplicate_suppressions_);
  out += ",\"unknown_skips\":";
  out += static_cast<unsigned long>(unknown_skips_);
  // registration counters
  out += "},\"registration\":{\"attempts\":";
  out += static_cast<unsigned long>(registration.attempts());
  out += ",\"refreshed\":";
  out += static_cast<unsigned long>(registration.refreshed());
  out += ",\"appended\":";
  out += static_cast<unsigned long>(registration.appended());
  out += ",\"not_registered\":";
  out += static_cast<unsigned long>(registration.notRegistered());
  out += "}}";
  return out;
}

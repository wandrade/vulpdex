#include "notification.h"

#include <stdio.h>
#include <string.h>

#include "log.h"
#include "state_lock.h"

namespace {

// log-friendly name for a toast level
const char* levelName(NotifyLevel level) {
  switch (level) {
    case NotifyLevel::Warn:
      return "warn";
    case NotifyLevel::Error:
      return "error";
    case NotifyLevel::Info:
    default:
      return "info";
  }
}

// escape a string for json output
void appendEscaped(String& out, const String& text) {
  for (size_t i = 0; i < text.length(); ++i) {
    unsigned char c = static_cast<unsigned char>(text[i]);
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

// escape a c string for json output
void appendEscapedC(String& out, const char* text) {
  appendEscaped(out, String(text != nullptr ? text : ""));
}

// fallback code for unknown notifications
const char* const kUnknownCode = "unknown";




// catalogue of every notification the device can emit
const NotificationService::Definition kCatalogue[] = {
    
    
    // registration notices
    {"reg.user_not_registered", "user not registered", NotifyLevel::Warn, true,
     8, true, "Tag %s is not registered and no user entry is free.",
     "Tag AA-BB-CC-DD is not registered and no user entry is free."},
    {"reg.user_registered_new", "user registered (new)", NotifyLevel::Info,
     false, 8, true, "User %02d (%s) was registered.",
     "User 07 (Werner) was registered."},
    {"reg.user_registered_refreshed", "user registered (refreshed)",
     NotifyLevel::Info, false, 8, true,
     "User %02d (%s) label was refreshed.", "User 07 (Werner) label was refreshed."},
    {"reg.user_list_full", "user list full", NotifyLevel::Warn, true, 8, true,
     "All 12 user slots are in use. %s was not added.",
     "All 12 user slots are in use. Marcela was not added."},

    
    // slot notices
    {"slot.invalid", "invalid slot", NotifyLevel::Warn, true, 3, true,
     "'%d' is not a slot number 01-32. Nothing was removed.",
     "'33' is not a slot number 01-32. Nothing was removed."},
    {"slot.device_unavailable", "device unavailable", NotifyLevel::Warn, true,
     7, false,
     "The selected device is unavailable, so slot %02d was not removed.",
     "The selected device is unavailable, so slot 05 was not removed."},
    {"slot.already_empty", "slot already empty", NotifyLevel::Warn, true, 3,
     true, "Slot %02d has no cartridge, name or playlist. Nothing was removed.",
     "Slot 09 has no cartridge, name or playlist. Nothing was removed."},
    {"slot.removed", "slot removed", NotifyLevel::Info, false, 3, true,
     "Slot %02d is now empty.", "Slot 09 is now empty."},

    
    // user notices
    {"user.invalid", "invalid user", NotifyLevel::Warn, true, 3, true,
     "'%d' is not a user number 01-12. Nothing was removed.",
     "'13' is not a user number 01-12. Nothing was removed."},
    {"user.device_unavailable", "device unavailable", NotifyLevel::Warn, true,
     7, false,
     "The selected device is unavailable, so user %02d was not removed.",
     "The selected device is unavailable, so user 02 was not removed."},
    {"user.already_empty", "user already empty", NotifyLevel::Warn, true, 3,
     true, "User %02d is not registered. Nothing was removed.",
     "User 02 is not registered. Nothing was removed."},
    {"user.removed", "user removed", NotifyLevel::Info, false, 3, true,
     "User %02d was removed.", "User 02 was removed."},

    
    // device notices
    {"device.invalid", "invalid device", NotifyLevel::Warn, true, 3, true,
     "'%d' is not a device number 01-24. Nothing was removed.",
     "'25' is not a device number 01-24. Nothing was removed."},
    {"device.unavailable", "device unavailable", NotifyLevel::Warn, true, 7,
     false, "Device %02d is unavailable and was not removed.",
     "Device 02 is unavailable and was not removed."},
    {"device.already_empty", "device already empty", NotifyLevel::Warn, true, 3,
     true, "Device %02d has no entry. Nothing was removed.",
     "Device 02 has no entry. Nothing was removed."},
    {"device.removed", "device removed", NotifyLevel::Info, false, 3, true,
     "Device %02d (%s) was removed. Its number stays a gap.",
     "Device 02 (Kitchen Speaker) was removed. Its number stays a gap."},
    {"device.removal_unavailable", "device removal unavailable",
     NotifyLevel::Warn, true, 7, false,
     "The device registry cannot be changed while no player is available.",
     "The device registry cannot be changed while no player is available."},

    
    // cartridge add notices
    {"add.new_cartridge", "new cartridge", NotifyLevel::Info, false, 3, true,
     "Tag %s registered in slot %02d. Lift and replace it to use it.",
     "Tag EE-EE-EE-EE registered in slot 05. Lift and replace it to use it."},
    {"add.not_added", "cartridge not added", NotifyLevel::Warn, true, 3, true,
     "Slot %02d read back '%s' after writing %s.",
     "Slot 05 read back '' after writing EE-EE-EE-EE."},
    {"add.no_free_slots", "no free slots", NotifyLevel::Warn, true, 3, true,
     "No free slot for tag %s; all 32 RFID fields are in use.",
     "No free slot for tag FF-FF-FF-FF; all 32 RFID fields are in use."},

    
    // command notices
    {"cmd.no_current_user", "no current user", NotifyLevel::Warn, true, 8,
     true, "No current user. Select a user before using this cartridge.",
     "No current user. Select a user before using this cartridge."},
    {"cmd.user_unavailable", "user unavailable", NotifyLevel::Warn, true, 8,
     true, "The selected user's player is unavailable.",
     "The selected user's player is unavailable."},
    {"cmd.no_music_cartridge", "no music cartridge", NotifyLevel::Warn, true,
     8, true, "No music cartridge is available for random play.",
     "No music cartridge is available for random play."},
    {"cmd.unknown_user", "unknown user", NotifyLevel::Warn, true, 8, true,
     "Unknown user '%s'.", "Unknown user 'Werner'."},
    {"cmd.unknown_device", "unknown device", NotifyLevel::Warn, true, 8,
     true, "Unknown device '%s'.", "Unknown device 'Kitchen'."},
    {"cmd.unknown_user_tag", "unknown user tag", NotifyLevel::Warn, true, 8,
     true, "Unknown user tag %s.", "Unknown user tag CC-4C-23-49."},
    {"cmd.unknown_device_tag", "unknown device tag", NotifyLevel::Warn, true,
     8, true, "Unknown device tag %s.", "Unknown device tag AA-00-11-22."},

    
    // playback notices
    {"play.source_unavailable", "device unavailable (source)",
     NotifyLevel::Warn, true, 7, false,
     "Device '%s' is unavailable as a playback source.",
     "Device 'Soundbar' is unavailable as a playback source."},
    {"play.start_failed", "start failed", NotifyLevel::Warn, true, 7, false,
     "Playback did not start on '%s'.", "Playback did not start on 'Soundbar'."},
    {"play.refused", "playback refused", NotifyLevel::Warn, true, 7, false,
     "Playback was refused by '%s'.", "Playback was refused by 'Soundbar'."},
    {"play.no_target", "no target player", NotifyLevel::Warn, true, 5, true,
     "No target player yet; %s was ignored.",
     "No target player yet; volume up was ignored."},
    {"play.tag_sensor_unavailable", "tag sensor unavailable",
     NotifyLevel::Warn, true, 8, true,
     "The tag sensor is unavailable; the playback command was ignored.",
     "The tag sensor is unavailable; the playback command was ignored."},
    {"play.transfer_refused", "device transfer refused", NotifyLevel::Warn,
     true, 7, false, "The device transfer was refused by '%s'.",
     "The device transfer was refused by 'Soundbar'."},
    {"play.follow_unavailable", "device unavailable (follow)",
     NotifyLevel::Warn, true, 8, true,
     "The followed device is unavailable.", "The followed device is unavailable."},

    
    
    // spotify notices
    {"spotify.auth_error", "Spotify authentication failed", NotifyLevel::Warn,
     true, 7, true,
     "Spotify rejected the credentials: %s. Fix them on the Spotify page.",
     "Spotify rejected the credentials: invalid_grant. Fix them on the Spotify "
     "page."},
    {"spotify.rate_limited", "Spotify rate limited", NotifyLevel::Info, false,
     7, true,
     "Spotify asked the device to wait %lu s before the next request.",
     "Spotify asked the device to wait 5 s before the next request."},

    
    
    // like notices
    {"like.liked", "liked", NotifyLevel::Info, false, 17, true,
     "Liked \"%s\".", "Liked \"Pine and Resin\"."},
    {"like.unliked", "removed from Liked Songs", NotifyLevel::Info, false, 17,
     true, "Removed \"%s\" from Liked Songs.",
     "Removed \"Pine and Resin\" from Liked Songs."},
    {"like.error", "like failed", NotifyLevel::Warn, true, 17, true,
     "Spotify could not change the like: %s",
     "Spotify could not change the like: user-library-modify scope missing; "
     "re-authenticate this user (Add User again)."},
    {"like.no_track", "no current track", NotifyLevel::Warn, true, 17, true,
     "No current track to like.", "No current track to like."},

    
    // registry notices
    {"registry.device_full", "device registry full", NotifyLevel::Warn, true,
     3, true,
     "No free device number for: %s. The registry holds 24 numbers. Existing "
     "numbers were not changed.",
     "No free device number for: Office Speaker. The registry holds 24 numbers. "
     "Existing numbers were not changed."},
    {"registry.device_pruned", "device pruned", NotifyLevel::Info, false, 3,
     true,
     "Device %02d (%s) was absent for %lu days and was removed. If it returns "
     "it takes the lowest free number.",
     "Device 02 (Kitchen Speaker) was absent for 14 days and was removed. If it "
     "returns it takes the lowest free number."},
    {"registry.device_selection_cleared", "device selection cleared",
     NotifyLevel::Info, false, 3, true,
     "The selected device was removed, so no device is selected now.",
     "The selected device was removed, so no device is selected now."},

    
    // slot move notices
    {"slot.moved", "slot moved", NotifyLevel::Info, false, 3, true,
     "Slot %02d moved to %02d.", "Slot 05 moved to 12."},
    {"slot.swapped", "slot swapped", NotifyLevel::Info, false, 3, true,
     "Slots %02d and %02d were swapped.", "Slots 05 and 12 were swapped."},
    {"slot.move_failed", "move failed", NotifyLevel::Warn, true, 3, true,
     "Move %02d to %02d was not applied: %s.",
     "Move 05 to 12 was not applied: source slot empty."},
};

// number of catalogue entries
constexpr size_t kCatalogueCount =
    sizeof(kCatalogue) / sizeof(kCatalogue[0]);

}  

// look up a catalogue entry by code
const NotificationService::Definition* NotificationService::find(
    const char* code) {
  if (code == nullptr) {
    return nullptr;
  }
  for (size_t i = 0; i < kCatalogueCount; ++i) {
    if (strcmp(kCatalogue[i].code, code) == 0) {
      return &kCatalogue[i];
    }
  }
  return nullptr;
}

// expose the catalogue size
size_t NotificationService::catalogueCount() { return kCatalogueCount; }

// store one entry and log it
void NotificationService::addFormatted(NotifyLevel level, const char* title,
                                       const char* code, bool persistent,
                                       const char* message) {
  Entry& entry = entries_[next_];
  entry.seq = ++total_;
  entry.ms = millis();
  entry.level = level;
  entry.code = code != nullptr ? code : kUnknownCode;
  entry.persistent = persistent;
  entry.title = title != nullptr ? title : "";
  entry.message = message != nullptr ? message : "";
  next_ = (next_ + 1) % kMax;
  if (size_ < kMax) {
    ++size_;
  }

  // mirror the entry to the log at the matching level
  Log.logf(level == NotifyLevel::Info
               ? LogLevel::Info
               : (level == NotifyLevel::Warn ? LogLevel::Warn : LogLevel::Error),
           "NOTIFY", "%s: %s [%s]", entry.title.c_str(), entry.message.c_str(),
           entry.code.c_str());
}

// format a message and store it
void NotificationService::add(NotifyLevel level, const char* title,
                              const char* code, bool persistent,
                              const char* fmt, va_list ap) {
  char message[224];
  vsnprintf(message, sizeof(message), fmt != nullptr ? fmt : "", ap);
  addFormatted(level, title, code, persistent, message);
}

// emit a notification by code
void NotificationService::emit(const char* code, ...) {
  StateGuard guard(__FILE__, __LINE__);
  const Definition* def = find(code);
  // unknown codes become an internal error
  if (def == nullptr) {
    Log.error("NOTIFY", "unknown notification code '%s'",
              code != nullptr ? code : "");
    char message[96];
    snprintf(message, sizeof(message), "Unknown notification code '%s'.",
             code != nullptr ? code : "");
    addFormatted(NotifyLevel::Error, "internal error", kUnknownCode, true,
                 message);
    return;
  }
  va_list ap;
  va_start(ap, code);
  add(def->level, def->title, def->code, def->persistent, def->fmt, ap);
  va_end(ap);
}

// emit the sample text for a code
bool NotificationService::emitDemo(const char* code) {
  StateGuard guard(__FILE__, __LINE__);
  const Definition* def = find(code);
  if (def == nullptr) {
    return false;
  }
  addFormatted(def->level, def->title, def->code, def->persistent, def->demo);
  return true;
}

// append one entry as json
void appendEntryJson(String& out, const NotificationService::Entry& entry) {
  out += "{\"seq\":";
  out += static_cast<unsigned long>(entry.seq);
  out += ",\"ms\":";
  out += static_cast<unsigned long>(entry.ms);
  out += ",\"level\":\"";
  out += levelName(entry.level);
  out += "\",\"code\":\"";
  appendEscaped(out, entry.code);
  out += "\",\"persistent\":";
  out += entry.persistent ? "true" : "false";
  out += ",\"title\":\"";
  appendEscaped(out, entry.title);
  out += "\",\"message\":\"";
  appendEscaped(out, entry.message);
  out += "\"}";
}

// serialise the ring oldest first
String NotificationService::json() const {
  StateGuard guard(__FILE__, __LINE__);
  String out;
  out.reserve(128 + size_ * 220);
  out += "{\"count\":";
  out += static_cast<unsigned long>(total_);
  out += ",\"items\":[";
  
  for (size_t i = 0; i < size_; ++i) {
    size_t index = (next_ + kMax - size_ + i) % kMax;
    if (i != 0) {
      out += ',';
    }
    appendEntryJson(out, entries_[index]);
  }
  out += "]}";
  return out;
}

// serialise the newest entry
String NotificationService::lastJson() const {
  StateGuard guard(__FILE__, __LINE__);
  if (size_ == 0) {
    return "null";
  }
  size_t index = (next_ + kMax - 1) % kMax;
  String out;
  out.reserve(260);
  appendEntryJson(out, entries_[index]);
  return out;
}

// serialise the full catalogue
String NotificationService::catalogueJson() {
  String out;
  out.reserve(256 + kCatalogueCount * 190);
  out += "{\"count\":";
  out += static_cast<unsigned long>(kCatalogueCount);
  out += ",\"items\":[";
  for (size_t i = 0; i < kCatalogueCount; ++i) {
    const Definition& def = kCatalogue[i];
    if (i != 0) {
      out += ',';
    }
    out += "{\"code\":\"";
    appendEscapedC(out, def.code);
    out += "\",\"title\":\"";
    appendEscapedC(out, def.title);
    out += "\",\"level\":\"";
    out += levelName(def.level);
    out += "\",\"persistent\":";
    out += def.persistent ? "true" : "false";
    out += ",\"phase\":";
    out += static_cast<unsigned>(def.phase);
    out += ",\"wired\":";
    out += def.wired ? "true" : "false";
    out += '}';
  }
  out += "]}";
  return out;
}

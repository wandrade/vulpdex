#include "registration.h"

#include "log.h"
#include "notification.h"
#include "playback.h"
#include "registries.h"
#include "selections.h"

namespace {

String trimCopy(const String& input) {
  String value = input;
  value.trim();
  return value;
}

}  // namespace

void RegistrationService::begin(LogService& log,
                                NotificationService& notifications,
                                Registries& registries,
                                SelectionStore& selections,
                                PlaybackController& playback) {
  log_ = &log;
  notifications_ = &notifications;
  registries_ = &registries;
  selections_ = &selections;
  playback_ = &playback;
}

String RegistrationService::firstWord(const String& value) {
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

String RegistrationService::accountTail(const String& account) {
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

void RegistrationService::onPersonTagRead(const String& uid) {
  ++attempts_;
  if (registries_ == nullptr || selections_ == nullptr || playback_ == nullptr) {
    return;
  }

  int user = 0;
  bool repaired = false;
  if (!SelectionStore::parseNumber(selections_->user(),
                                   Registries::kUserCount, user, repaired) ||
      !registries_->userUsed(user)) {
    ++not_registered_;
    notifications_->emit("reg.user_not_registered", uid.c_str());
    log_->info("REG", "tag %s has no selected user to register", uid.c_str());
    return;
  }

  const UserRecord& selected = registries_->userAt(user - 1);
  String account = trimCopy(String(selected.account));
  if (account.length() == 0) {
    ++not_registered_;
    notifications_->emit("reg.user_not_registered", uid.c_str());
    log_->info("REG", "tag %s: selected user %02d has no account", uid.c_str(),
               user);
    return;
  }

  String player_name;
  bool online = false;
  if (!playback_->userPlayer(account, String(selected.label), player_name,
                             online)) {
    ++not_registered_;
    notifications_->emit("reg.user_not_registered", uid.c_str());
    log_->info("REG", "tag %s: account '%s' does not resolve to a player",
               uid.c_str(), account.c_str());
    return;
  }

  // Label precedence, plan feature 35.
  String caller = firstWord(String(selected.label));
  int existing = registries_->userIndexForAccount(account);
  String mapped;
  if (existing > 0) {
    mapped = firstWord(String(registries_->userAt(existing - 1).label));
  }
  String friendly = trimCopy(player_name);
  String tail = accountTail(account);

  String label = caller;
  const char* source = "caller name";
  if (label.length() == 0) {
    label = mapped;
    source = "mapped player label";
  }
  if (label.length() == 0) {
    label = friendly;
    source = "player friendly name";
  }
  if (label.length() == 0) {
    label = tail;
    source = "account tail";
  }
  if (label.length() == 0) {
    ++not_registered_;
    notifications_->emit("reg.user_not_registered", uid.c_str());
    log_->warn("REG", "tag %s: no label could be derived", uid.c_str());
    return;
  }

  if (existing > 0) {
    bool changed = false;
    if (!registries_->refreshUserLabel(existing, label, changed)) {
      log_->warn("REG", "tag %s: cannot refresh user %02d", uid.c_str(),
                 existing);
      return;
    }
    ++refreshed_;
    notifications_->emit("reg.user_registered_refreshed", existing,
                         label.c_str());
    log_->info("REG",
               "tag %s: user %02d refreshed from %s to '%s'%s",
               uid.c_str(), existing, source, label.c_str(),
               changed ? "" : " (unchanged)");
    return;
  }

  int slot = 0;
  String message;
  if (registries_->appendUser(account, label, slot, message)) {
    ++appended_;
    log_->info("REG", "tag %s: user %02d appended for '%s'", uid.c_str(), slot,
               account.c_str());
  } else {
    log_->info("REG", "tag %s: append failed: %s", uid.c_str(),
               message.c_str());
  }
}

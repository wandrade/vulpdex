#include "registration.h"

#include "log.h"
#include "notification.h"
#include "playback.h"
#include "registries.h"

namespace {

// copy and trim a label
String trimCopy(const String& input) {
  String value = input;
  value.trim();
  return value;
}

}  

// keep the service references
void RegistrationService::begin(LogService& log,
                                NotificationService& notifications,
                                Registries& registries,
                                PlaybackController& playback) {
  log_ = &log;
  notifications_ = &notifications;
  registries_ = &registries;
  playback_ = &playback;
}

// take the first word of a label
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

// derive a short label from the account name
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

// refresh or append a user when a person tag is read
void RegistrationService::onPersonTagRead(const String& uid, int cartridge_user,
                                           int slot) {
  ++attempts_;



  // require a valid cartridge user command
  int user = 0;
  if (cartridge_user >= 1 && cartridge_user <= Registries::kUserCount &&
      registries_->userUsed(cartridge_user)) {
    user = cartridge_user;
  }
  if (user == 0) {
    ++not_registered_;
    notifications_->emit("reg.user_not_registered", uid.c_str());
    log_->info("REG",
               "tag %s slot %02d: no cartridge user command; registration "
               "skipped",
               uid.c_str(), slot);
    return;
  }

  const UserRecord caller_record = registries_->userAt(user - 1);
  String account = trimCopy(String(caller_record.account));
  String caller_label = trimCopy(String(caller_record.label));
  // the cartridge user must have an account
  if (account.length() == 0) {
    ++not_registered_;
    notifications_->emit("reg.user_not_registered", uid.c_str());
    log_->info("REG", "tag %s: cartridge user %02d has no account", uid.c_str(),
               user);
    return;
  }

  
  
  
  // shared accounts cannot supply one label
  const int account_users = registries_->accountUserCount(account);
  if (account_users > 1) {
    log_->info("REG",
               "tag %s: account '%s' is shared by %d users; label refresh "
               "skipped",
               uid.c_str(), account.c_str(), account_users);
    return;
  }

  // stop if the account already maps to another user
  const int existing = registries_->userIndexForAccount(account);
  if (existing > 0 && existing != user) {
    log_->warn("REG",
               "tag %s: account '%s' maps to user %02d, not cartridge user "
               "%02d; label refresh skipped",
               uid.c_str(), account.c_str(), existing, user);
    return;
  }

  // ask playback for the player name
  String player_name;
  bool online = false;
  const bool resolved = playback_->userPlayer(
      account, caller_label, player_name, online);

  
  
  String caller = firstWord(caller_label);
  String mapped;
  if (existing > 0) {
    mapped = firstWord(String(registries_->userAt(existing - 1).label));
  }
  String friendly = resolved ? trimCopy(player_name) : String();
  String tail = accountTail(account);

  // pick a label from the strongest source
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

  // refresh only placeholder labels on an existing user
  if (existing > 0) {
    String existing_label = trimCopy(String(registries_->userAt(existing - 1).label));
    if (existing_label.length() > 0) {
      const String norm_existing =
          Registries::normalizeDeviceName(existing_label);
      const String norm_caller = Registries::normalizeDeviceName(caller);
      const String norm_tail = Registries::normalizeDeviceName(tail);
      const String norm_friendly = Registries::normalizeDeviceName(friendly);
      const bool placeholder =
          norm_existing == norm_caller || norm_existing == norm_tail ||
          (norm_friendly.length() > 0 && norm_existing == norm_friendly);
      // keep a real label
      if (!placeholder) {
        log_->info("REG",
                   "tag %s: user %02d keeps real label '%s'; '%s' from %s "
                   "was not applied",
                   uid.c_str(), existing, existing_label.c_str(), label.c_str(),
                   source);
        return;
      }
    }
    // refresh the existing user
    bool changed = false;
    if (!registries_->refreshUserLabel(existing, label, changed)) {
      log_->warn("REG", "tag %s: cannot refresh user %02d", uid.c_str(),
                 existing);
      return;
    }
    ++refreshed_;
    notifications_->emit("reg.user_registered_refreshed", existing,
                         label.c_str());
    log_->info("REG", "tag %s: user %02d refreshed from %s to '%s'%s",
               uid.c_str(), existing, source, label.c_str(),
               changed ? "" : " (unchanged)");
    return;
  }

  // append a new user when the account is free
  if (account_users == 0) {
    int free_slot = 0;
    String message;
    if (registries_->appendUser(account, label, free_slot, message)) {
      ++appended_;
      log_->info("REG", "tag %s: user %02d appended for '%s'", uid.c_str(),
                 free_slot, account.c_str());
    } else {
      log_->info("REG", "tag %s: append failed: %s", uid.c_str(),
                 message.c_str());
    }
  }
}

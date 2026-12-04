#pragma once

#include <Arduino.h>

class LogService;
class NotificationService;
class PlaybackController;
class Registries;
class SelectionStore;

// Plan feature 35: registration from a person-initiated tag read.
//
// A person-initiated read is one that happens after the reader's first
// successful publication. Tags already resting on the antenna at boot are
// pre-existing state and never register.
//
// The caller is the selected user record. Its account is the stable player
// reference; the Spotify device list resolves it to a friendly player name.
// Label precedence is: the caller's name first word, the label already mapped
// to that account, the player's friendly name, then the account tail.
class RegistrationService {
 public:
  void begin(LogService& log, NotificationService& notifications,
             Registries& registries, SelectionStore& selections,
             PlaybackController& playback);

  // cartridge_user is resolved from the cartridge playlist's user:<name|number>
  // command before this call. It is the authoritative identity for a user tag.
  void onPersonTagRead(const String& uid, int cartridge_user, int slot);

  uint32_t attempts() const { return attempts_; }
  uint32_t refreshed() const { return refreshed_; }
  uint32_t appended() const { return appended_; }
  uint32_t notRegistered() const { return not_registered_; }

 private:
  static String firstWord(const String& value);
  static String accountTail(const String& account);

  LogService* log_ = nullptr;
  NotificationService* notifications_ = nullptr;
  Registries* registries_ = nullptr;
  SelectionStore* selections_ = nullptr;
  PlaybackController* playback_ = nullptr;

  uint32_t attempts_ = 0;
  uint32_t refreshed_ = 0;
  uint32_t appended_ = 0;
  uint32_t not_registered_ = 0;
};

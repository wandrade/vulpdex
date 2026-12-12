#pragma once

#include <Arduino.h>

class LogService;
class NotificationService;
class PlaybackController;
class Registries;











// person tag registration
class RegistrationService {
 public:
  void begin(LogService& log, NotificationService& notifications,
             Registries& registries, PlaybackController& playback);



  void onPersonTagRead(const String& uid, int cartridge_user, int slot);

  // registration counters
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
  PlaybackController* playback_ = nullptr;

  uint32_t attempts_ = 0;
  uint32_t refreshed_ = 0;
  uint32_t appended_ = 0;
  uint32_t not_registered_ = 0;
};

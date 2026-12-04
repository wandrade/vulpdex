#pragma once

#include <Arduino.h>

class LogService;

// Identity from plan 1.4. The MAC suffix is computed at runtime; the
// JUKESLOT_SUFFIX build flag overrides it in the unlikely event of a collision.
class Identity {
 public:
  void begin(LogService& log);

  const char* suffixUpper() const { return suffixUpper_; }
  const char* suffixLower() const { return suffixLower_; }
  const char* deviceName() const { return name_; }
  const char* hostname() const { return hostname_; }
  const char* apSsid() const { return apSsid_; }
  const char* mqttClientId() const { return name_; }

  // Full station MAC in the usual AA:BB:CC:DD:EE:FF form.
  const char* macString() const { return mac_; }

 private:
  char mac_[18] = "00:00:00:00:00:00";
  char suffixUpper_[7] = "000000";
  char suffixLower_[7] = "000000";
  char name_[24] = "jukeslot-000000";
  char hostname_[24] = "jukeslot-000000";
  char apSsid_[24] = "jukeslot-000000";
};

#pragma once

#include <Arduino.h>

class LogService;



// derives names from the mac
class Identity {
 public:
  void begin(LogService& log);

  // identity strings
  const char* suffixUpper() const { return suffixUpper_; }
  const char* suffixLower() const { return suffixLower_; }
  const char* deviceName() const { return name_; }
  const char* hostname() const { return hostname_; }
  const char* apSsid() const { return apSsid_; }
  const char* mqttClientId() const { return name_; }

  
  const char* macString() const { return mac_; }

 private:
  // identity buffers
  char mac_[18] = "00:00:00:00:00:00";
  char suffixUpper_[7] = "000000";
  char suffixLower_[7] = "000000";
  char name_[24] = "jukify-000000";
  char hostname_[24] = "jukify-000000";
  char apSsid_[24] = "jukify-000000";
};

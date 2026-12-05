#pragma once

#include <Arduino.h>

class LogService;



class Identity {
 public:
  void begin(LogService& log);

  const char* suffixUpper() const { return suffixUpper_; }
  const char* suffixLower() const { return suffixLower_; }
  const char* deviceName() const { return name_; }
  const char* hostname() const { return hostname_; }
  const char* apSsid() const { return apSsid_; }
  const char* mqttClientId() const { return name_; }

  
  const char* macString() const { return mac_; }

 private:
  char mac_[18] = "00:00:00:00:00:00";
  char suffixUpper_[7] = "000000";
  char suffixLower_[7] = "000000";
  char name_[24] = "vulpdex-000000";
  char hostname_[24] = "vulpdex-000000";
  char apSsid_[24] = "vulpdex-000000";
};

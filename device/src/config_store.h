#pragma once

#include <Arduino.h>
#include <Preferences.h>

class LogService;





struct NetworkConfig {
  char ssid[33] = "";
  char password[64] = "";
  bool static_ip = false;
  char ip[16] = "";
  char mask[16] = "";
  char gw[16] = "";
  char dns1[16] = "";
  char dns2[16] = "";
};



struct MqttConfig {
  bool enabled = false;
  char host[64] = "";
  uint16_t port = 1883;
  char user[64] = "";
  char password[64] = "";
  char client_id[64] = "";  
  bool discovery = false;   
};



struct DeviceConfig {
  uint16_t schema = 1;
  char user[3] = "";
  char device[3] = "";
  uint8_t play_mode = 0;        
  uint8_t led_brightness = 100; 
  float stored_volume = 0.5f;   
  bool shuffle = false;
  uint8_t repeat = 0;           
  bool web_pin_enabled = false; 
};

class ConfigStore {
 public:
  static const uint16_t kSchemaVersion = 1;

  explicit ConfigStore(LogService& log) : log_(log) {}

  bool begin();
  
  
  DeviceConfig config() const;
  uint32_t bootCount() const { return boot_count_; }
  bool defaultsWritten() const { return defaults_written_; }

  bool setUser(const char* value);
  bool setDevice(const char* value);
  bool setPlayMode(uint8_t value);
  bool setLedBrightness(uint8_t value);
  bool setStoredVolume(float value);
  bool setShuffle(bool value);
  bool setRepeat(uint8_t value);
  bool setWebPinEnabled(bool value);
  bool webPinEnabled() const;

  
  
  
  
  bool pinIsDefault() const;
  bool verifyPin(const String& candidate) const;
  bool setPin(const String& value);

  
  bool setProbe(const char* value);
  String probe();

  
  const NetworkConfig& network() const { return network_; }
  bool saveNetwork(const NetworkConfig& cfg);
  
  bool clearNetwork();
  
  
  
  
  
  bool factoryResetAll();
  static const char* const* factoryResetNamespaces(size_t& count);

  
  const MqttConfig& mqtt() const { return mqtt_; }
  bool saveMqtt(const MqttConfig& cfg);

  
  
  uint32_t revision() const { return revision_; }

  void logSummary() const;

 private:
  bool loadExisting();
  bool writeDefaults();
  
  
  
  bool migrateLegacyNamespace();
  bool loadNetwork();
  bool loadMqtt();

  LogService& log_;
  Preferences prefs_;
  DeviceConfig config_;
  NetworkConfig network_;
  MqttConfig mqtt_;
  char pin_[7] = "000000";
  uint32_t boot_count_ = 0;
  uint32_t revision_ = 0;
  bool defaults_written_ = false;
  bool ready_ = false;
};

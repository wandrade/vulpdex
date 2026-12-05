#pragma once

#include <Arduino.h>
#include <Preferences.h>

class LogService;





// station and static addressing settings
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



// mqtt bridge settings
struct MqttConfig {
  bool enabled = false;
  char host[64] = "";
  uint16_t port = 1883;
  char user[64] = "";
  char password[64] = "";
  char client_id[64] = "";  
  bool discovery = false;   
};



// persisted device settings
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

// nvs backed settings store
class ConfigStore {
 public:
  static const uint16_t kSchemaVersion = 1;

  explicit ConfigStore(LogService& log) : log_(log) {}

  // open nvs, create defaults and count the boot
  bool begin();
  
  
  // current values and load status
  DeviceConfig config() const;
  uint32_t bootCount() const { return boot_count_; }
  bool defaultsWritten() const { return defaults_written_; }

  // setters that persist and bump the revision
  bool setUser(const char* value);
  bool setDevice(const char* value);
  bool setPlayMode(uint8_t value);
  bool setLedBrightness(uint8_t value);
  bool setStoredVolume(float value);
  bool setShuffle(bool value);
  bool setRepeat(uint8_t value);
  bool setWebPinEnabled(bool value);
  bool webPinEnabled() const;

  // ram-only updates for ramps; persist the final value on release
  void setLedBrightnessLive(uint8_t value);
  void setStoredVolumeLive(float value);

  
  
  
  
  // web pin handling
  bool pinIsDefault() const;
  bool verifyPin(const String& candidate) const;
  bool setPin(const String& value);

  
  // free form probe value
  bool setProbe(const char* value);
  // fault test: write an unsupported schema so the next boot exercises the
  // defaults+backup path
  bool debugSetSchema(uint16_t schema);
  String probe();

  
  // network settings (copies so the web task never aliases a live buffer)
  NetworkConfig network() const;
  bool saveNetwork(const NetworkConfig& cfg);
  
  bool clearNetwork();
  
  
  
  
  
  // clear every namespace and reset in-memory settings
  bool factoryResetAll();
  static const char* const* factoryResetNamespaces(size_t& count);

  
  // mqtt settings (copies so the web task never aliases a live buffer)
  MqttConfig mqtt() const;
  bool saveMqtt(const MqttConfig& cfg);

  
  
  // bumped on every successful change
  uint32_t revision() const { return revision_; }

  // log the loaded settings
  void logSummary() const;

 private:
  // load and default helpers
  void loadExisting();
  bool writeDefaults();
  
  
  
  // copy settings from the old namespace
  bool migrateLegacyNamespace();
  // load the network and mqtt settings
  bool loadNetwork();
  bool loadMqtt();

  // stored settings and nvs handle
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

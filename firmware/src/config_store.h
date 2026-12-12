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
  char password[128] = "";
  char client_id[64] = "";
  bool discovery = false;   
};



// led strip limits and palette defaults
namespace LedConfig {
constexpr uint8_t kMinCount = 1;
constexpr uint8_t kMaxCount = 64;
constexpr uint8_t kDefaultCount = 26;
constexpr uint8_t kAnimationCount = 3;
// two main colours per animation, in animation order
constexpr uint32_t kDefaultPalette[kAnimationCount][2] = {
    {0xFF0000u, 0xE16D0Eu},  // idle: red and ember orange
    {0x8000FFu, 0x2C14E1u},  // normal: violet and deep blue
    {0xFF00AEu, 0x00FF04u},  // random: magenta and green
};
}  // namespace LedConfig

// persisted device settings
struct DeviceConfig {
  uint16_t schema = 1;
  char user[3] = "";
  char device[3] = "";
  uint8_t play_mode = 0;
  uint8_t led_brightness = 20;
  // idle fire brightness as a percentage of led_brightness
  uint8_t led_idle_brightness = 12;
  // stored as whole percent: 1% steps are enough for the volume ramp
  uint8_t stored_volume = 50;
  float storedVolumeLevel() const {
    return static_cast<float>(stored_volume) / 100.0f;
  }
  bool shuffle = false;
  uint8_t repeat = 0;
  bool web_pin_enabled = false;
  uint8_t led_count = LedConfig::kDefaultCount;
  bool led_progress_bar = true;
  // draw the cartridge line on the status screen
  bool show_cartridge_line = true;
  uint32_t led_palette[LedConfig::kAnimationCount][2] = {
      {0xFF0000u, 0xE16D0Eu},
      {0x8000FFu, 0x2C14E1u},
      {0xFF00AEu, 0x00FF04u},
  };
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
  bool setLedIdleBrightness(uint8_t value);
  bool setLedCount(uint8_t value);
  bool setLedProgressBar(bool value);
  bool setShowCartridgeLine(bool value);
  bool setLedPalette(
      const uint32_t palette[LedConfig::kAnimationCount][2]);
  bool setStoredVolume(float value);
  bool setShuffle(bool value);
  bool setRepeat(uint8_t value);
  bool setWebPinEnabled(bool value);
  bool webPinEnabled() const;

  // ram-only updates for ramps; persist the final value on release
  void setLedBrightnessLive(uint8_t value);
  void setStoredVolumeLive(float value);
  // ram-only repeat adoption from the player state (no nvs write)
  void setRepeatLive(uint8_t value);

  
  
  
  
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

  void logSummary() const;

 private:
  void loadExisting();
  bool writeDefaults();
  
  
  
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

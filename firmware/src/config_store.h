#pragma once

#include <Arduino.h>
#include <Preferences.h>

class LogService;





// network addressing settings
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
  char password[128] = "";
  char client_id[64] = "";
  bool discovery = false;   
};



// led strip limits
namespace LedConfig {
constexpr uint8_t kMinCount = 1;
constexpr uint8_t kMaxCount = 64;
constexpr uint8_t kDefaultCount = 26;
constexpr uint8_t kAnimationCount = 3;
// colours per animation
constexpr uint32_t kDefaultPalette[kAnimationCount][2] = {
    {0xFF0000u, 0xE16D0Eu},  // idle
    {0x8000FFu, 0x2C14E1u},  // normal
    {0xFF00AEu, 0x00FF04u},  // random
};
}  // namespace LedConfig

// persisted settings
struct DeviceConfig {
  uint16_t schema = 1;
  char user[3] = "";
  char device[3] = "";
  uint8_t play_mode = 0;
  uint8_t led_brightness = 20;
  // idle brightness percent
  uint8_t led_idle_brightness = 12;
  // volume percent
  uint8_t stored_volume = 50;
  float storedVolumeLevel() const {
    return static_cast<float>(stored_volume) / 100.0f;
  }
  bool shuffle = false;
  uint8_t repeat = 0;
  bool web_pin_enabled = false;
  uint8_t led_count = LedConfig::kDefaultCount;
  bool led_progress_bar = true;
  // draws the cartridge line
  bool show_cartridge_line = true;
  uint32_t led_palette[LedConfig::kAnimationCount][2] = {
      {0xFF0000u, 0xE16D0Eu},
      {0x8000FFu, 0x2C14E1u},
      {0xFF00AEu, 0x00FF04u},
  };
};

// nvs settings store
class ConfigStore {
 public:
  static const uint16_t kSchemaVersion = 1;

  explicit ConfigStore(LogService& log) : log_(log) {}

  // opens nvs and counts the boot
  bool begin();
  
  
  DeviceConfig config() const;
  uint32_t bootCount() const { return boot_count_; }
  bool defaultsWritten() const { return defaults_written_; }

  // setters that persist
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

  // live ramp updates
  void setLedBrightnessLive(uint8_t value);
  void setStoredVolumeLive(float value);
  // adopts repeat from player
  void setRepeatLive(uint8_t value);

  
  
  
  
  bool pinIsDefault() const;
  bool verifyPin(const String& candidate) const;
  bool setPin(const String& value);

  
  // probe value
  bool setProbe(const char* value);
  // writes a test schema
  bool debugSetSchema(uint16_t schema);
  String probe();

  
  // network settings copy
  NetworkConfig network() const;
  bool saveNetwork(const NetworkConfig& cfg);
  
  bool clearNetwork();
  
  
  
  
  
  // clears all namespaces
  bool factoryResetAll();
  static const char* const* factoryResetNamespaces(size_t& count);

  
  // mqtt settings copy
  MqttConfig mqtt() const;
  bool saveMqtt(const MqttConfig& cfg);

  
  
  // config revision
  uint32_t revision() const { return revision_; }

  void logSummary() const;

 private:
  void loadExisting();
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

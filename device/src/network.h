#pragma once

#include <Arduino.h>
#include <WiFi.h>

#include <vector>

#include "config_store.h"
#include "identity.h"

class LogService;




class NetworkService {
 public:
  enum class Source : uint8_t {
    None = 0,
    Stored = 1,
    Compiled = 2,
  };

  NetworkService(LogService& log, const Identity& identity, ConfigStore& config)
      : log_(log), identity_(identity), config_(config) {}

  
  void begin(const char* compiled_ssid, const char* compiled_password,
             const char* ap_password);
  void loop();

  bool connected() const { return WiFi.status() == WL_CONNECTED; }
  
  
  
  bool everConnected() const { return ever_connected_; }
  bool timeSynced() const { return time_synced_; }
  bool portalOpen() const { return portal_open_; }
  
  bool provisioning() const { return portal_open_ && !connected(); }
  
  uint32_t apGraceRemainingMs() const;
  int stationStatus() const;
  String apSsid() const { return String(identity_.apSsid()); }
  Source source() const { return source_; }
  const char* credentialSource() const;
  String ip() const;
  String apIp() const;
  
  int wifiMode() const { return static_cast<int>(WiFi.getMode()); }
  String apIpRaw() const { return WiFi.softAPIP().toString(); }
  int rssi() const;
  const char* ssid() const { return active_ssid_; }
  time_t now() const { return time(nullptr); }
  uint32_t ntpSyncedAtMs() const { return ntp_synced_at_ms_; }
  uint32_t uptimeMs() const { return millis(); }

  
  
  
  void applyStoredConfig();

  
  
  void openPortal(bool manual);
  void closePortal();

  
  
  void factoryReset();

  
  
  
  
  void setForcedDownFor(uint32_t hold_ms);
  void setForcedDown(bool down);
  bool forcedDown() const { return forced_down_; }
  
  
  struct ScanEntry {
    String ssid;
    int32_t rssi = 0;
    int32_t channel = 0;
    String security;
    bool secure = true;
  };
  bool scanNetworks(std::vector<ScanEntry>& out, String& error);
  uint32_t forcedDownRemainingMs() const;

 private:
  void chooseInitialSource();
  void connectWith(Source source);
  void applyAddressing();
  void handleConnected();
  void handleDisconnected();
  void maybeStartNtp();
  void startNtp();
  static bool sameIdentity(const char* a_ssid, const char* a_pass,
                           const char* b_ssid, const char* b_pass);

  LogService& log_;
  const Identity& identity_;
  ConfigStore& config_;

  char compiled_ssid_[33] = "";
  char compiled_password_[64] = "";
  char ap_password_[64] = "";
  char active_ssid_[33] = "";
  char active_password_[64] = "";

  Source source_ = Source::None;
  bool portal_open_ = false;
  bool portal_manual_ = false;
  uint32_t ap_grace_until_ms_ = 0;
  bool was_connected_ = false;
  bool ever_connected_ = false;
  bool ntp_started_ = false;
  bool time_synced_ = false;
  bool time_logged_ = false;

  uint32_t boot_ms_ = 0;
  uint32_t source_started_ms_ = 0;
  uint32_t last_reconnect_ms_ = 0;
  uint32_t station_down_since_ms_ = 0;
  uint32_t last_ap_off_ms_ = 0;
  uint32_t join_ms_ = 0;
  uint32_t connected_ms_ = 0;
  uint32_t ntp_synced_at_ms_ = 0;
  bool forced_down_ = false;
  uint32_t forced_down_until_ms_ = 0;
};

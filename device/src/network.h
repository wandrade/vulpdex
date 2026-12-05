#pragma once

#include <Arduino.h>
#include <WiFi.h>

#include <vector>

#include "config_store.h"
#include "identity.h"

class LogService;

// The ESP32 lwIP resolver is not reentrant. Every task that resolves a host
// name (the MQTT worker, the Spotify worker and the debug endpoint) must hold
// this lock for the duration of the lookup.
void dnsLockBegin();
void dnsLock();
void dnsUnlock();

class DnsGuard {
 public:
  DnsGuard() {
    dnsLock();
    locked_ = true;
  }
  ~DnsGuard() {
    if (locked_) {
      dnsUnlock();
    }
  }

  DnsGuard(const DnsGuard&) = delete;
  DnsGuard& operator=(const DnsGuard&) = delete;

 private:
  bool locked_ = false;
};




// wifi station join, setup ap and time sync
class NetworkService {
 public:
  // where the active credentials came from
  enum class Source : uint8_t {
    None = 0,
    Stored = 1,
    Compiled = 2,
  };

  NetworkService(LogService& log, const Identity& identity, ConfigStore& config)
      : log_(log), identity_(identity), config_(config) {}

  
  // start wifi with compiled credentials and ap password
  void begin(const char* compiled_ssid, const char* compiled_password,
             const char* ap_password);
  // poll link state, reconnect and run the ap grace
  void loop();

  // current link and provisioning state
  bool connected() const { return WiFi.status() == WL_CONNECTED; }
  
  
  
  bool everConnected() const { return ever_connected_; }
  bool timeSynced() const { return time_synced_; }
  bool portalOpen() const { return portal_open_; }
  
  bool provisioning() const { return portal_open_ && !connected(); }
  
  // time left before the setup ap closes
  uint32_t apGraceRemainingMs() const;
  // raw wifi status code
  int stationStatus() const;
  String apSsid() const { return String(identity_.apSsid()); }
  // name of the active credential source
  const char* credentialSource() const;
  // current station and setup ap addresses
  String ip() const;
  String apIp() const;
  
  int wifiMode() const { return static_cast<int>(WiFi.getMode()); }
  String apIpRaw() const { return WiFi.softAPIP().toString(); }
  // signal strength while connected
  int rssi() const;
  const char* ssid() const { return active_ssid_; }
  time_t now() const { return time(nullptr); }
  uint32_t uptimeMs() const { return millis(); }

  
  
  
  // reconnect using saved network settings
  void applyStoredConfig();

  
  
  // control the setup ap
  void openPortal(bool manual);
  void closePortal();

  
  
  // rejoin with compiled credentials after a reset
  void factoryReset();

  
  
  
  
  // test hook to force the station link down
  void setForcedDownFor(uint32_t hold_ms);
  void setForcedDown(bool down);
  bool forcedDown() const { return forced_down_; }
  
  
  // one scanned network
  struct ScanEntry {
    String ssid;
    int32_t rssi = 0;
    int32_t channel = 0;
    String security;
    bool secure = true;
  };
  // scan and dedupe visible networks
  bool scanNetworks(std::vector<ScanEntry>& out, String& error);

 private:
  // connection setup helpers
  void chooseInitialSource();
  void connectWith(Source source);
  void applyAddressing();
  // link state handlers
  void handleConnected();
  void handleDisconnected();
  // true when the setup AP may close after the grace handoff
  bool portalMayClose() const;
  // ntp startup and logging
  void maybeStartNtp();
  void startNtp();
  // credential pair comparison
  static bool sameIdentity(const char* a_ssid, const char* a_pass,
                           const char* b_ssid, const char* b_pass);

  // injected services and credentials
  LogService& log_;
  const Identity& identity_;
  ConfigStore& config_;

  char compiled_ssid_[33] = "";
  char compiled_password_[64] = "";
  char ap_password_[64] = "";
  char active_ssid_[33] = "";
  char active_password_[64] = "";

  // connection state
  Source source_ = Source::None;
  bool portal_open_ = false;
  bool portal_manual_ = false;
  uint32_t ap_grace_until_ms_ = 0;
  bool was_connected_ = false;
  bool ever_connected_ = false;
  bool ntp_started_ = false;
  bool time_synced_ = false;
  bool time_logged_ = false;

  // timing marks for reconnect and grace
  uint32_t boot_ms_ = 0;
  uint32_t source_started_ms_ = 0;
  uint32_t last_reconnect_ms_ = 0;
  uint32_t station_down_since_ms_ = 0;
  uint32_t last_ap_off_ms_ = 0;
  uint32_t last_portal_attempt_ms_ = 0;
  // a provisioning AP opened because the stored network dropped must stay up
  // until the stored (not the compiled fallback) credentials join
  bool portal_waiting_for_stored_ = false;
  uint32_t join_ms_ = 0;
  uint32_t connected_ms_ = 0;
  uint32_t ntp_synced_at_ms_ = 0;
  bool forced_down_ = false;
  uint32_t forced_down_until_ms_ = 0;
};

#pragma once

#include <Arduino.h>
#include <WiFi.h>

#include <vector>

#include "config_store.h"
#include "identity.h"

class LogService;

// Phase 1 network: station join with reconnect backoff, stored-vs-compiled
// credential fallback, static addressing, provisioning portal (SoftAP),
// NTP and a network-only factory reset.
class NetworkService {
 public:
  enum class Source : uint8_t {
    None = 0,
    Stored = 1,
    Compiled = 2,
  };

  NetworkService(LogService& log, const Identity& identity, ConfigStore& config)
      : log_(log), identity_(identity), config_(config) {}

  // compiled_* come from secrets.h; ap_password is the portal (SoftAP) secret.
  void begin(const char* compiled_ssid, const char* compiled_password,
             const char* ap_password);
  void loop();

  bool connected() const { return WiFi.status() == WL_CONNECTED; }
  // True after the first successful station join of this boot. The display
  // uses it to distinguish the boot "Connecting..." screen from a later
  // link-down after WiFi has worked once.
  bool everConnected() const { return ever_connected_; }
  bool timeSynced() const { return time_synced_; }
  bool portalOpen() const { return portal_open_; }
  // Station down while the setup AP is serving the provisioning page.
  bool provisioning() const { return portal_open_ && !connected(); }
  // Grace remaining while an automatic setup AP stays open after a join.
  uint32_t apGraceRemainingMs() const;
  int stationStatus() const;
  String apSsid() const { return String(identity_.apSsid()); }
  Source source() const { return source_; }
  const char* credentialSource() const;
  String ip() const;
  String apIp() const;
  // Raw radio state, independent of the portal bookkeeping, for diagnostics.
  int wifiMode() const { return static_cast<int>(WiFi.getMode()); }
  String apIpRaw() const { return WiFi.softAPIP().toString(); }
  int rssi() const;
  const char* ssid() const { return active_ssid_; }
  time_t now() const { return time(nullptr); }
  uint32_t ntpSyncedAtMs() const { return ntp_synced_at_ms_; }
  uint32_t uptimeMs() const { return millis(); }

  // Re-read the stored configuration and reconnect. Called after a successful
  // PUT /api/network. Closes the portal because the user just supplied
  // credentials through it.
  void applyStoredConfig();

  // Portal control. A manual portal may stay open while the station is joined
  // (provisioning/debug); an automatic one closes on the next successful join.
  void openPortal(bool manual);
  void closePortal();

  // Network-only reset: clear the "net" namespace and rejoin with the compiled
  // credentials. Other NVS namespaces are untouched.
  void factoryReset();

  // Marked Phase 9 test hook: drop and hold the station link down for a fixed
  // time so the MQTT broker's last will can be observed, then restore it
  // automatically. The device cannot receive an HTTP restore while its own
  // link is down, so the hold time is always bounded.
  void setForcedDownFor(uint32_t hold_ms);
  void setForcedDown(bool down);
  bool forcedDown() const { return forced_down_; }
  // AP+STA scan. Runs in the calling task (the web task), never in the reader
  // task. Results are deduplicated by SSID, strongest first.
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

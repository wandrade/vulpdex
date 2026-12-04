#include "network.h"

#include <algorithm>
#include <string.h>
#include <time.h>

#include "log.h"

namespace {

constexpr uint32_t kPortalDelayMs = 5000;      // plan: portal after 5 s
constexpr uint32_t kReconnectBackoffMs = 10000;  // Phase 0 cadence, kept
constexpr uint32_t kFallbackAfterMs = 20000;   // two failed 10 s cycles
constexpr uint32_t kUnixEpochFloor = 1700000000UL;  // 2023-11-14

void copyStr(char* dst, size_t cap, const char* src) {
  if (cap == 0) {
    return;
  }
  snprintf(dst, cap, "%s", src ? src : "");
}

bool parseIp(const char* text, IPAddress& out) {
  if (text == nullptr || text[0] == '\0') {
    return false;
  }
  return out.fromString(text);
}

}  // namespace

const char* NetworkService::credentialSource() const {
  switch (source_) {
    case Source::Stored:
      return "stored";
    case Source::Compiled:
      return "compiled";
    case Source::None:
    default:
      return "none";
  }
}

String NetworkService::ip() const {
  return WiFi.localIP().toString();
}

String NetworkService::apIp() const {
  return portal_open_ ? WiFi.softAPIP().toString() : String("");
}

int NetworkService::rssi() const {
  return connected() ? WiFi.RSSI() : 0;
}

bool NetworkService::sameIdentity(const char* a_ssid, const char* a_pass,
                                  const char* b_ssid, const char* b_pass) {
  return strcmp(a_ssid ? a_ssid : "", b_ssid ? b_ssid : "") == 0 &&
         strcmp(a_pass ? a_pass : "", b_pass ? b_pass : "") == 0;
}

void NetworkService::begin(const char* compiled_ssid,
                           const char* compiled_password,
                           const char* ap_password) {
  copyStr(compiled_ssid_, sizeof(compiled_ssid_), compiled_ssid);
  copyStr(compiled_password_, sizeof(compiled_password_), compiled_password);
  copyStr(ap_password_, sizeof(ap_password_), ap_password);

  boot_ms_ = millis();
  station_down_since_ms_ = boot_ms_;
  last_reconnect_ms_ = millis();
  was_connected_ = false;
  ever_connected_ = false;

  WiFi.persistent(false);
  WiFi.setSleep(false);
  WiFi.setHostname(identity_.hostname());
  WiFi.setAutoReconnect(true);

  chooseInitialSource();
  connectWith(source_);

  log_.info("NET", "network service up, compiled SSID '%s'", compiled_ssid_);
}

void NetworkService::chooseInitialSource() {
  const NetworkConfig& nc = config_.network();
  if (nc.ssid[0] != '\0') {
    source_ = Source::Stored;
  } else if (compiled_ssid_[0] != '\0') {
    source_ = Source::Compiled;
  } else {
    source_ = Source::None;
  }
}

void NetworkService::connectWith(Source source) {
  source_ = source;

  const NetworkConfig& nc = config_.network();
  if (source == Source::Stored) {
    copyStr(active_ssid_, sizeof(active_ssid_), nc.ssid);
    copyStr(active_password_, sizeof(active_password_), nc.password);
  } else if (source == Source::Compiled) {
    copyStr(active_ssid_, sizeof(active_ssid_), compiled_ssid_);
    copyStr(active_password_, sizeof(active_password_), compiled_password_);
  } else {
    active_ssid_[0] = '\0';
    active_password_[0] = '\0';
  }

  source_started_ms_ = millis();
  last_reconnect_ms_ = millis();

  // AP+STA only while the portal is up, so a station join never silently
  // disables the provisioning AP and the AP is not left running at idle.
  log_.info("NET", "connect: setting mode %s",
            portal_open_ ? "AP_STA" : "STA");
  WiFi.mode(portal_open_ ? WIFI_AP_STA : WIFI_STA);
  log_.info("NET", "connect: mode now %d, applying addressing",
            static_cast<int>(WiFi.getMode()));
  WiFi.setSleep(false);
  WiFi.setHostname(identity_.hostname());

  applyAddressing();

  if (active_ssid_[0] == '\0') {
    log_.warn("NET", "no station credentials available (source=none)");
    return;
  }

  log_.info("NET", "joining SSID '%s' as %s (credentials: %s)",
            active_ssid_, identity_.hostname(), credentialSource());
  WiFi.begin(active_ssid_, active_password_[0] != '\0' ? active_password_ : nullptr);
  log_.info("NET", "WiFi.begin returned (status %d)",
            static_cast<int>(WiFi.status()));
}

uint32_t NetworkService::apGraceRemainingMs() const {
  if (!portal_open_ || ap_grace_until_ms_ == 0) {
    return 0;
  }
  const uint32_t now = millis();
  if (static_cast<int32_t>(ap_grace_until_ms_ - now) <= 0) {
    return 0;
  }
  return ap_grace_until_ms_ - now;
}

int NetworkService::stationStatus() const {
  return static_cast<int>(WiFi.status());
}

bool NetworkService::scanNetworks(std::vector<ScanEntry>& out, String& error) {
  out.clear();
  error = "";
  // The web task calls this. It is synchronous for the caller but the reader
  // task (priority 3) still preempts it, and the PN532 is on SPI, not WiFi.
  const int count = WiFi.scanNetworks(false, true);
  if (count < 0) {
    error = "scan failed";
    log_.warn("NET", "WiFi scan failed (%d)", count);
    return false;
  }
  struct Row {
    String ssid;
    int32_t rssi = 0;
    int32_t channel = 0;
    wifi_auth_mode_t auth = WIFI_AUTH_OPEN;
  };
  std::vector<Row> rows;
  rows.reserve(static_cast<size_t>(count));
  for (int i = 0; i < count; ++i) {
    String ssid = WiFi.SSID(i);
    if (ssid.length() == 0) {
      continue;
    }
    Row row;
    row.ssid = ssid;
    row.rssi = WiFi.RSSI(i);
    row.channel = WiFi.channel(i);
    row.auth = WiFi.encryptionType(i);
    bool merged = false;
    for (Row& existing : rows) {
      if (existing.ssid == row.ssid) {
        if (row.rssi > existing.rssi) {
          existing = row;
        }
        merged = true;
        break;
      }
    }
    if (!merged) {
      rows.push_back(row);
    }
  }
  WiFi.scanDelete();
  std::sort(rows.begin(), rows.end(),
            [](const Row& a, const Row& b) { return a.rssi > b.rssi; });
  const size_t limit = rows.size() < 24 ? rows.size() : 24;
  for (size_t i = 0; i < limit; ++i) {
    ScanEntry entry;
    entry.ssid = rows[i].ssid;
    entry.rssi = rows[i].rssi;
    entry.channel = rows[i].channel;
    entry.secure = rows[i].auth != WIFI_AUTH_OPEN;
    switch (rows[i].auth) {
      case WIFI_AUTH_OPEN:
        entry.security = "open";
        break;
      case WIFI_AUTH_WEP:
        entry.security = "WEP";
        break;
      case WIFI_AUTH_WPA_PSK:
        entry.security = "WPA";
        break;
      case WIFI_AUTH_WPA2_PSK:
        entry.security = "WPA2";
        break;
      case WIFI_AUTH_WPA_WPA2_PSK:
        entry.security = "WPA/WPA2";
        break;
      case WIFI_AUTH_WPA2_ENTERPRISE:
        entry.security = "WPA2 Enterprise";
        break;
      case WIFI_AUTH_WPA3_PSK:
        entry.security = "WPA3";
        break;
      case WIFI_AUTH_WPA2_WPA3_PSK:
        entry.security = "WPA2/WPA3";
        break;
      default:
        entry.security = "secured";
        break;
    }
    out.push_back(entry);
  }
  log_.info("NET", "scan found %d networks (%u usable)",
             count, static_cast<unsigned>(out.size()));
  return true;
}

void NetworkService::applyAddressing() {
  const NetworkConfig& nc = config_.network();

  if (nc.static_ip) {
    IPAddress ip;
    IPAddress mask;
    IPAddress gw;
    if (!parseIp(nc.ip, ip) || !parseIp(nc.mask, mask) || !parseIp(nc.gw, gw)) {
      log_.warn("NET", "stored static addressing is invalid, using DHCP");
      WiFi.config(INADDR_NONE, INADDR_NONE, INADDR_NONE);
      return;
    }

    IPAddress dns1;
    IPAddress dns2;
    if (!parseIp(nc.dns1, dns1)) {
      dns1 = gw;
    }
    if (!parseIp(nc.dns2, dns2)) {
      dns2 = dns1;
    }

    WiFi.config(ip, gw, mask, dns1, dns2);
    log_.info("NET", "static addressing ip=%s mask=%s gw=%s dns=%s",
              nc.ip, nc.mask, nc.gw, nc.dns1[0] != '\0' ? nc.dns1 : nc.gw);
    return;
  }

  WiFi.config(INADDR_NONE, INADDR_NONE, INADDR_NONE);
  log_.info("NET", "DHCP addressing");
}

void NetworkService::applyStoredConfig() {
  // Keep the provisioning AP up until the new credentials actually join.
  // Closing it before the join is attempted strands a phone on a dead AP when
  // the password is wrong. handleConnected() closes the automatic portal on a
  // successful join; a failed join leaves this page reachable at 192.168.4.1.
  log_.info("NET",
            "apply stored config: keeping portal %s until the join succeeds",
            portal_open_ ? "open" : "closed");
  log_.info("NET", "apply stored config: choosing source");
  chooseInitialSource();
  log_.info("NET", "apply stored config: connecting (source=%s)",
            credentialSource());
  connectWith(source_);
  station_down_since_ms_ = millis();
  log_.info("NET", "apply stored config: done");
}

void NetworkService::factoryReset() {
  // ConfigStore::clearNetwork() has already cleared the "net" namespace via
  // the same call the physical Random hold uses. Rejoin with whatever is left:
  // the compiled credentials from secrets.h.
  const bool was_open = portal_open_;
  log_.warn("NET", "factory reset: rejoining with compiled credentials");
  chooseInitialSource();
  connectWith(source_);
  station_down_since_ms_ = millis();
  if (was_open) {
    portal_manual_ = true;  // keep an explicitly opened portal reachable
  }
}

void NetworkService::setForcedDownFor(uint32_t hold_ms) {
  if (hold_ms == 0) {
    hold_ms = 45000;  // enough for a 15 s MQTT keepalive to expire the will
  }
  forced_down_ = true;
  forced_down_until_ms_ = millis() + hold_ms;
  log_.warn("NET", "station link forced down for %lu ms (test hook)",
            static_cast<unsigned long>(hold_ms));
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  was_connected_ = false;
}

void NetworkService::setForcedDown(bool down) {
  if (down) {
    setForcedDownFor(0);
    return;
  }
  if (!forced_down_) {
    return;
  }
  forced_down_ = false;
  forced_down_until_ms_ = 0;
  log_.info("NET", "station link restored after forced down (test hook)");
  chooseInitialSource();
  connectWith(source_);
  station_down_since_ms_ = millis();
}

uint32_t NetworkService::forcedDownRemainingMs() const {
  if (!forced_down_ || forced_down_until_ms_ == 0) {
    return 0;
  }
  const int32_t remaining =
      static_cast<int32_t>(forced_down_until_ms_ - millis());
  return remaining > 0 ? static_cast<uint32_t>(remaining) : 0;
}

void NetworkService::openPortal(bool manual) {
  if (manual) {
    portal_manual_ = true;
  }
  if (portal_open_) {
    return;
  }

  WiFi.mode(WIFI_AP_STA);
  bool ok = WiFi.softAP(identity_.apSsid(),
                        ap_password_[0] != '\0' ? ap_password_ : nullptr);
  portal_open_ = true;
  if (ok) {
    log_.info("NET", "portal open SSID '%s' ip=%s (AP+STA, %s)",
              identity_.apSsid(), WiFi.softAPIP().toString().c_str(),
              portal_manual_ ? "manual" : "auto");
  } else {
    log_.error("NET", "portal SoftAP failed to start");
  }
}

void NetworkService::closePortal() {
  if (!portal_open_) {
    return;
  }
  // Some core revisions leave the AP interface beaconing after a mode-only
  // change while the station is associated. Do both: stop the AP interface and
  // force station-only mode, then report the real radio state.
  log_.info("NET", "portal close step 1: softAPdisconnect (mode=%d)",
            static_cast<int>(WiFi.getMode()));
  WiFi.softAPdisconnect(true);
  log_.info("NET", "portal close step 2: enableAP(false) (mode=%d)",
            static_cast<int>(WiFi.getMode()));
  WiFi.enableAP(false);
  log_.info("NET", "portal close step 3: mode STA");
  WiFi.mode(WIFI_STA);
  portal_open_ = false;
  portal_manual_ = false;
  ap_grace_until_ms_ = 0;
  log_.info("NET", "portal closed, wifi mode=%d ap_ip=%s",
            static_cast<int>(WiFi.getMode()),
            WiFi.softAPIP().toString().c_str());
}

void NetworkService::startNtp() {
  configTime(0, 0, "pool.ntp.org", "time.cloudflare.com", "time.google.com");
  ntp_started_ = true;
  log_.info("NTP", "SNTP started (pool.ntp.org)");
}

void NetworkService::maybeStartNtp() {
  if (!ntp_started_) {
    startNtp();
  }
  if (time_logged_) {
    return;
  }

  time_t now = time(nullptr);
  if (now <= static_cast<time_t>(kUnixEpochFloor)) {
    return;
  }

  struct tm tmv;
  gmtime_r(&now, &tmv);
  char stamp[32];
  strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%SZ", &tmv);

  time_synced_ = true;
  time_logged_ = true;
  ntp_synced_at_ms_ = millis();
  uint32_t since_join =
      connected_ms_ != 0 ? ntp_synced_at_ms_ - connected_ms_ : 0;
  log_.info("NTP", "time synced %s at uptime %lu ms (%lu ms after join)",
            stamp, static_cast<unsigned long>(ntp_synced_at_ms_),
            static_cast<unsigned long>(since_join));
}

void NetworkService::handleConnected() {
  const bool transition = !was_connected_;

  if (transition) {
    if (portal_open_ && !portal_manual_) {
      // Keep the setup AP reachable long enough for the phone page to learn
      // the new station address. The loop closes it after the grace.
      ap_grace_until_ms_ = millis() + 90000;
      log_.info("NET",
                "join succeeded; keeping setup AP open for a 90 s handoff "
                "grace");
    }

    connected_ms_ = millis();
    join_ms_ = connected_ms_;

    if (!ever_connected_) {
      log_.info("NET",
                "connected to '%s' ip=%s rssi=%d source=%s (%lu ms after boot)",
                active_ssid_, WiFi.localIP().toString().c_str(), WiFi.RSSI(),
                credentialSource(),
                static_cast<unsigned long>(connected_ms_ - boot_ms_));
      ever_connected_ = true;
    } else {
      log_.info("NET", "connected to '%s' ip=%s rssi=%d source=%s",
                active_ssid_, WiFi.localIP().toString().c_str(), WiFi.RSSI(),
                credentialSource());
    }
    log_.info("NET", "dns servers %s %s", WiFi.dnsIP(0).toString().c_str(),
              WiFi.dnsIP(1).toString().c_str());
  }

  maybeStartNtp();
}

void NetworkService::handleDisconnected() {
  if (was_connected_) {
    station_down_since_ms_ = millis();
    log_.warn("NET", "station disconnected (status %d)",
              static_cast<int>(WiFi.status()));
  }

  if (!portal_open_ &&
      millis() - station_down_since_ms_ >= kPortalDelayMs) {
    openPortal(false);
  }

  if (millis() - last_reconnect_ms_ >= kReconnectBackoffMs) {
    last_reconnect_ms_ = millis();
    log_.warn("NET", "WiFi status %d, reconnecting (source=%s)",
              static_cast<int>(WiFi.status()), credentialSource());
    WiFi.reconnect();
  }

  // A stored credential that cannot join must not strand the box: after two
  // failed join cycles, try the compiled credentials from secrets.h.
  const NetworkConfig& nc = config_.network();
  if (source_ == Source::Stored && compiled_ssid_[0] != '\0' &&
      millis() - source_started_ms_ >= kFallbackAfterMs &&
      !sameIdentity(active_ssid_, active_password_, compiled_ssid_,
                    compiled_password_)) {
    log_.warn("NET", "stored credentials failed, falling back to compiled");
    connectWith(Source::Compiled);
  }
}

void NetworkService::loop() {
  // Phase 9 test hook: hold the station link down, then restore it in place.
  // The hold is bounded because HTTP is unreachable while the link is off.
  if (forced_down_) {
    if (forced_down_until_ms_ != 0 &&
        static_cast<int32_t>(millis() - forced_down_until_ms_) >= 0) {
      setForcedDown(false);
    } else {
      return;
    }
  }

  // Enforce "AP up only while the portal is open" against the real radio
  // state, not only our bookkeeping. Some core revisions need the AP
  // interface disabled after a mode change while the station is associated.
  if (!portal_open_ && (WiFi.getMode() & WIFI_MODE_AP) != 0 &&
      millis() - last_ap_off_ms_ >= 2000) {
    last_ap_off_ms_ = millis();
    WiFi.enableAP(false);
    log_.warn("NET", "AP lingered after portal close, disabled (mode=%d)",
              static_cast<int>(WiFi.getMode()));
  }

  const bool connected_now = connected();

  if (connected_now) {
    handleConnected();
  } else {
    handleDisconnected();
  }
  if (connected_now && portal_open_ && !portal_manual_ &&
      ap_grace_until_ms_ != 0 &&
      static_cast<int32_t>(millis() - ap_grace_until_ms_) >= 0) {
    log_.info("NET", "setup AP handoff grace expired; closing portal");
    closePortal();
  }
  was_connected_ = connected_now;
}

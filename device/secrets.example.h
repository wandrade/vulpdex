#pragma once
// Copy this file to secrets.h and fill in the real values.
// secrets.h is gitignored and must never be committed.
//
// WIFI_SSID / WIFI_PASSWORD seed the station join on first boot.
// OTA_PASSWORD is the ArduinoOTA password (also used by the `ota` upload env).
// AP_PASSWORD is reserved for the Phase 1 captive portal.

#define WIFI_SSID "your-ssid"
#define WIFI_PASSWORD "your-password"
#define OTA_PASSWORD "change-me"
#define AP_PASSWORD "change-me"

#pragma once

#include <Arduino.h>
#include <Preferences.h>

#include <vector>

#include "json_util.h"
#include "selections.h"

class LogService;
class NotificationService;

// Device source provider. Phase 2 ships the test provider below; Phase 7 will
// supply a Spotify-backed implementation through the same interface. The
// interface returns the union of source_list names across available players.
class DeviceSourceProvider {
 public:
  virtual ~DeviceSourceProvider() {}
  virtual bool available() const = 0;
  virtual void sources(std::vector<String>& out) const = 0;
};

// Clearly marked test hook: the debug endpoint fills this list so the refresh
// and prune logic can be exercised without Spotify.
class TestDeviceSourceProvider : public DeviceSourceProvider {
 public:
  bool available() const override { return available_; }
  void sources(std::vector<String>& out) const override { out = sources_; }
  void set(bool available, const std::vector<String>& sources) {
    available_ = available;
    sources_ = sources;
  }
  void clear() {
    available_ = false;
    sources_.clear();
  }

 private:
  bool available_ = false;
  std::vector<String> sources_;
};

struct UserRecord {
  char account[65] = "";
  char label[65] = "";
  bool used() const { return account[0] != '\0' || label[0] != '\0'; }
};

struct DeviceRecord {
  char source[129] = "";
  // Display-only alias. Empty means the effective name is the source. Spotify
  // matching, refresh, prune and device:<name> storage stay keyed by source.
  char alias[129] = "";
  uint32_t last_seen_day = 0;  // 0 means seen in the latest refresh (online)
  bool used() const { return source[0] != '\0'; }
  const char* displayName() const { return alias[0] != '\0' ? alias : source; }
};

struct RegistryFieldResult {
  int index = 0;  // 1-based
  String field;
  String value;
  String reason;
};

// Plan features 25-35. Users and devices live in their own NVS namespaces
// ("users", "devices") and the selection lives in "sel" (see SelectionStore).
class Registries {
 public:
  static constexpr int kUserCount = 12;
  static constexpr int kDeviceCount = 24;
  static constexpr uint32_t kRetentionDays = 14;
  static constexpr uint32_t kRefreshMs = 30000;

  void begin(LogService& log, NotificationService& notifications,
             SelectionStore& selections);
  void loop();
  void setProvider(DeviceSourceProvider* provider) { provider_ = provider; }
  DeviceSourceProvider* provider() { return provider_; }

  bool anyPlayerAvailable() const;

  // Users.
  bool putUsers(const JsonValue* usersObject,
                std::vector<RegistryFieldResult>& applied,
                std::vector<RegistryFieldResult>& rejected, String& error);
  bool removeUser(int user, bool& ok, String& message);
  // Append a user to the lowest free number without rewriting any other entry.
  // This is the Phase 8 registration path's storage primitive; Phase 2 exposes
  // it through a marked debug hook so the sticky-append rule can be tested.
  bool appendUser(const String& account, const String& label, int& slot,
                  String& message);
  // Phase 8 registration: find the first entry whose account matches, and
  // refresh its label in place without touching the account or the selection.
  int userIndexForAccount(const String& account) const;  // 1-based, 0 none
  // Exact Spotify user id lookup and normalized label lookup. The OAuth
  // callback uses both so a re-login updates a user in place.
  int userIndexForSpotifyAccount(const String& id) const;
  int userIndexForLabel(const String& label) const;
  // OAuth callback: replace the account (Spotify user id) and label in place.
  bool setSpotifyUserIdentity(int user, const String& account,
                              const String& label, String& error);
  // Per-user refresh tokens live in the separate NVS namespace "utok" keyed
  // by user slot. They are never included in the users table or export.
  bool setUserRefreshToken(int user, const String& token);
  String userRefreshToken(int user);
  void clearUserRefreshToken(int user);
  // Number of used entries with the same normalized account. Registration
  // refuses to derive a label from a shared account (count > 1).
  int accountUserCount(const String& account) const;
  bool refreshUserLabel(int user, const String& label, bool& changed);
  bool userUsed(int user) const;
  int userCount() const;
  // 0-based read access for the export document.
  UserRecord userAt(int index) const;
  String usersTableJson() const;
  String usersSummaryJson() const;
  // Import path: replace the whole table. The caller validates the document
  // first, so a rejected document never reaches this method.
  bool replaceUsers(const std::vector<UserRecord>& records);
  // Self-heal to the lowest populated user when the selection is empty or
  // points at an empty entry. Clears when no user is registered.
  void healUserSelection(const char* reason);

  // Devices.
  bool putDevices(const JsonValue* devicesObject,
                  std::vector<RegistryFieldResult>& applied,
                  std::vector<RegistryFieldResult>& rejected, String& error);
  bool removeDevice(int device, bool& ok, String& message);
  bool deviceUsed(int device) const;
  int deviceCount() const;
  // 0-based read access for the export document.
  DeviceRecord deviceAt(int index) const;
  String devicesTableJson() const;
  String devicesSummaryJson() const;
  // Monotonic change counter bumped by every persisted user or device write.
  // The MQTT bridge uses it as the table change hook (no REST polling).
  uint32_t revision() const { return revision_; }
  // Import path: replace the whole table. The caller validates the document
  // first, so a rejected document never reaches this method.
  bool replaceDevices(const std::vector<DeviceRecord>& records);

  // Refresh the registry from the provider union and retain offline entries.
  bool refreshDevices(bool force, int& added, std::vector<String>& unmapped,
                      String& status);
  // Prune entries absent for 14 days. Suspended when no player is available
  // or the clock is not synced. Returns false when suspended.
  bool pruneDevices(bool force, int& pruned, String& status);

  // Test hooks.
  bool ageDevice(int device, uint32_t days, String& message);
  void setLastSeen(int device, uint32_t day);
  // Phase 10: force the daily-prune branch to run on the next loop pass so the
  // once-per-day retry guard can be verified at any wall-clock hour.
  void setForcePruneHour(bool enabled) { force_prune_hour_ = enabled; }
  uint32_t pruneAttempts() const { return prune_attempts_; }

  static String normalizeDeviceName(const String& input);
  static uint32_t todayUtcDay();
  static bool timeValid();

 private:
  void loadUsers();
  void loadDevices();
  void persistUser(int index);
  void persistDevice(int index);
  void saveUser(int index);
  void saveDevice(int index);
  void scheduleUserHeal() {}
  bool buildUnion(std::vector<String>& raw, std::vector<String>& norms) const;
  int lowestFreeUser() const;
  int lowestFreeDevice() const;
  bool normalizedRegistered(const String& norm) const;

  LogService* log_ = nullptr;
  NotificationService* notifications_ = nullptr;
  SelectionStore* selections_ = nullptr;
  DeviceSourceProvider* provider_ = nullptr;

  Preferences user_prefs_;
  Preferences device_prefs_;
  Preferences token_prefs_;
  bool user_nvs_ = false;
  bool device_nvs_ = false;
  bool token_nvs_ = false;

  UserRecord users_[kUserCount];
  DeviceRecord devices_[kDeviceCount];

  uint32_t last_refresh_ms_ = 0;
  bool refresh_attempted_ = false;
  uint32_t last_prune_day_ = 0;
  // Phase 10: wall-clock day of the last daily-prune *attempt*, set before the
  // attempt so a suspended prune (no player, clock) cannot retry every loop
  // pass and flood the log ring. One attempt per day plus the boot attempt.
  uint32_t last_prune_attempt_day_ = 0;
  uint32_t prune_attempts_ = 0;
  bool force_prune_hour_ = false;
  bool boot_prune_done_ = false;
  uint32_t revision_ = 0;
};

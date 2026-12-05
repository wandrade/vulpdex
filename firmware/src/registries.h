#pragma once

#include <Arduino.h>
#include <Preferences.h>

#include <vector>

#include "json_util.h"
#include "selections.h"

class LogService;
class NotificationService;




// supplies the player's device list to the registry
class DeviceSourceProvider {
 public:
  virtual ~DeviceSourceProvider() {}
  virtual bool available() const = 0;
  virtual void sources(std::vector<String>& out) const = 0;
};



// test double with a settable device list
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

// one user slot with spotify account and display label
struct UserRecord {
  char account[65] = "";
  char label[65] = "";
  bool used() const { return account[0] != '\0' || label[0] != '\0'; }
};

// one device slot with source, alias and last seen day
struct DeviceRecord {
  char source[129] = "";
  
  
  char alias[129] = "";
  uint32_t last_seen_day = 0;  
  bool used() const { return source[0] != '\0'; }
  const char* displayName() const { return alias[0] != '\0' ? alias : source; }
};

// outcome of one applied or rejected registry field
struct RegistryFieldResult {
  int index = 0;  
  String field;
  String value;
  String reason;
};



// owns the user and device slots, nvs storage and refresh policy
class Registries {
 public:
  static constexpr int kUserCount = 12;
  static constexpr int kDeviceCount = 24;
  static constexpr uint32_t kRetentionDays = 14;
  static constexpr uint32_t kRefreshMs = 30000;

  // wire up services and load both tables from nvs
  void begin(LogService& log, NotificationService& notifications,
             SelectionStore& selections);
  // run scheduled refresh and prune work
  void loop();
  void setProvider(DeviceSourceProvider* provider) { provider_ = provider; }
  DeviceSourceProvider* provider() { return provider_; }

  // report whether a player source is reachable
  bool anyPlayerAvailable() const;

  
  // apply a partial user table from json
  bool putUsers(const JsonValue* usersObject,
                std::vector<RegistryFieldResult>& applied,
                std::vector<RegistryFieldResult>& rejected, String& error);
  // clear one user slot
  bool removeUser(int user, bool& ok, String& message);
  
  
  
  // fill the lowest free user slot
  bool appendUser(const String& account, const String& label, int& slot,
                  String& message);
  
  
  // find a user slot by normalized account
  int userIndexForAccount(const String& account) const;  
  
  
  // find a user slot by exact spotify account
  int userIndexForSpotifyAccount(const String& id) const;
  // find a user slot by normalized label
  int userIndexForLabel(const String& label) const;
  
  // overwrite a user slot with spotify identity
  bool setSpotifyUserIdentity(int user, const String& account,
                              const String& label, String& error);
  
  
  // store, read and clear per-user spotify tokens
  bool setUserRefreshToken(int user, const String& token);
  String userRefreshToken(int user);
  void clearUserRefreshToken(int user);
  
  
  // count slots sharing a normalized account
  int accountUserCount(const String& account) const;
  // update a label when spotify reports a new one
  bool refreshUserLabel(int user, const String& label, bool& changed);
  // report whether a user slot is filled
  bool userUsed(int user) const;
  // count filled user slots
  int userCount() const;
  
  // expose user slots as records or json
  UserRecord userAt(int index) const;
  String usersTableJson() const;
  String usersSummaryJson() const;
  
  
  // overwrite the whole user table from an import
  bool replaceUsers(const std::vector<UserRecord>& records);
  
  
  // point the selection at a valid user slot
  void healUserSelection(const char* reason);
  // point the selection at a valid device slot or clear it
  void healDeviceSelection(const char* reason);

  
  // apply a partial device table from json
  bool putDevices(const JsonValue* devicesObject,
                  std::vector<RegistryFieldResult>& applied,
                  std::vector<RegistryFieldResult>& rejected, String& error);
  // clear one device slot
  bool removeDevice(int device, bool& ok, String& message);
  // report whether a device slot is filled
  bool deviceUsed(int device) const;
  // count filled device slots
  int deviceCount() const;
  
  // expose device slots as records or json
  DeviceRecord deviceAt(int index) const;
  String devicesTableJson() const;
  String devicesSummaryJson() const;
  
  
  // counter for table changes
  uint32_t revision() const { return revision_; }
  
  
  // overwrite the whole device table from an import
  bool replaceDevices(const std::vector<DeviceRecord>& records);

  
  // merge the player's device list into the table
  bool refreshDevices(bool force, int& added, std::vector<String>& unmapped,
                      String& status);
  
  
  // drop devices unseen past the retention window
  bool pruneDevices(bool force, int& pruned, String& status);

  
  // backdate a device for retention testing
  bool ageDevice(int device, uint32_t days, String& message);

  // fault test: commit a user/device journal for slots 1-2
  bool debugInjectTornJournal(bool users, bool complete);
  void debugClearJournal(bool users);
  // fault test: replace one user/device blob with invalid bytes
  bool debugCorruptRecord(bool users, int index);
  
  
  // prune trigger flag and attempt counter
  void setForcePruneHour(bool enabled) { force_prune_hour_ = enabled; }
  uint32_t pruneAttempts() const { return prune_attempts_; }

  // shared helpers for names and utc days
  static String normalizeDeviceName(const String& input);
  static uint32_t todayUtcDay();
  static bool timeValid();

 private:
  // load slots from nvs
  void loadUsers();
  void loadDevices();
  // write one slot to nvs
  bool saveUser(int index);
  bool saveDevice(int index);
  // atomic journal for multi-slot writes
  bool persistUsers(const int* indices, int count);
  bool persistDevices(const int* indices, int count);
  bool recoverUserJournal();
  bool recoverDeviceJournal();
  bool writeUserPrimary(int index);
  bool writeDevicePrimary(int index);
  void clearUserJournal();
  void clearDeviceJournal();
  void wipeUserTokens();
  // collect unique normalized source names
  bool buildUnion(std::vector<String>& raw, std::vector<String>& norms) const;
  // find the first empty slot
  int lowestFreeUser() const;
  int lowestFreeDevice() const;
  // report whether a normalized source has a slot
  bool normalizedRegistered(const String& norm) const;

  LogService* log_ = nullptr;
  NotificationService* notifications_ = nullptr;
  SelectionStore* selections_ = nullptr;
  DeviceSourceProvider* provider_ = nullptr;

  // nvs namespaces and handles
  Preferences user_prefs_;
  Preferences device_prefs_;
  Preferences token_prefs_;
  bool user_nvs_ = false;
  bool device_nvs_ = false;
  bool token_nvs_ = false;

  // fixed slot tables
  UserRecord users_[kUserCount];
  DeviceRecord devices_[kDeviceCount];

  // refresh and prune bookkeeping
  uint32_t last_refresh_ms_ = 0;
  bool refresh_attempted_ = false;
  uint32_t last_prune_day_ = 0;
  
  
  
  uint32_t last_prune_attempt_day_ = 0;
  uint32_t prune_retry_at_ms_ = 0;
  uint32_t prune_attempts_ = 0;
  bool force_prune_hour_ = false;
  bool boot_prune_done_ = false;
  uint32_t revision_ = 0;
};

#pragma once

#include <Arduino.h>
#include <Preferences.h>

#include <vector>

#include "json_util.h"
#include "selections.h"

class LogService;
class NotificationService;

class DeviceSourceProvider {
 public:
  virtual ~DeviceSourceProvider() {}
  virtual bool available() const = 0;
  virtual void sources(std::vector<String>& out) const = 0;
};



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
  // account string
  char account[19] = "";
  char label[24] = "";
  bool used() const { return account[0] != '\0' || label[0] != '\0'; }
};

struct DeviceRecord {
  // device source name
  char source[64] = "";
  char alias[24] = "";
  uint16_t last_seen_day = 0;
  bool used() const { return source[0] != '\0'; }
  const char* displayName() const { return alias[0] != '\0' ? alias : source; }
};

struct RegistryFieldResult {
  int index = 0;  
  String field;
  String value;
  String reason;
};



// user and device registry
class Registries {
 public:
  static constexpr int kUserCount = 5;
  static constexpr int kDeviceCount = 16;
  static constexpr uint32_t kRetentionDays = 14;
  static constexpr uint32_t kRefreshMs = 30000;

  // loads both tables
  void begin(LogService& log, NotificationService& notifications,
             SelectionStore& selections);
  void loop();
  void setProvider(DeviceSourceProvider* provider) { provider_ = provider; }
  DeviceSourceProvider* provider() { return provider_; }

  bool anyPlayerAvailable() const;

  bool putUsers(const JsonValue* usersObject,
                std::vector<RegistryFieldResult>& applied,
                std::vector<RegistryFieldResult>& rejected, String& error);
  bool removeUser(int user, bool& ok, String& message);

  bool appendUser(const String& account, const String& label, int& slot,
                  String& message);

  // finds user by account
  int userIndexForAccount(const String& account) const;  

  // finds user by exact account
  int userIndexForSpotifyAccount(const String& id) const;
  // finds user by label
  int userIndexForLabel(const String& label) const;

  bool setSpotifyUserIdentity(int user, const String& account,
                              const String& label, String& error);

  bool setUserRefreshToken(int user, const String& token);
  String userRefreshToken(int user);
  void clearUserRefreshToken(int user);

  // counts users per account
  int accountUserCount(const String& account) const;
  bool refreshUserLabel(int user, const String& label, bool& changed);
  bool userUsed(int user) const;
  int userCount() const;

  UserRecord userAt(int index) const;
  String usersTableJson() const;
  String usersSummaryJson() const;

  bool replaceUsers(const std::vector<UserRecord>& records);

  void healUserSelection(const char* reason);
  void healDeviceSelection(const char* reason);

  bool putDevices(const JsonValue* devicesObject,
                  std::vector<RegistryFieldResult>& applied,
                  std::vector<RegistryFieldResult>& rejected, String& error);
  bool removeDevice(int device, bool& ok, String& message);
  bool deviceUsed(int device) const;
  int deviceCount() const;

  DeviceRecord deviceAt(int index) const;
  String devicesTableJson() const;
  String devicesSummaryJson() const;

  uint32_t revision() const { return revision_; }

  bool replaceDevices(const std::vector<DeviceRecord>& records);

  bool refreshDevices(bool force, int& added, std::vector<String>& unmapped,
                      String& status);

  bool pruneDevices(bool force, int& pruned, String& status);

  // ages a device
  bool ageDevice(int device, uint32_t days, String& message);

  // injects a test journal
  bool debugInjectTornJournal(bool users, bool complete);
  void debugClearJournal(bool users);
  // corrupts a test record
  bool debugCorruptRecord(bool users, int index);

  void setForcePruneHour(bool enabled) { force_prune_hour_ = enabled; }
  uint32_t pruneAttempts() const { return prune_attempts_; }

  static String normalizeDeviceName(const String& input);
  static uint32_t todayUtcDay();
  static bool timeValid();

 private:
  void loadUsers();
  void loadDevices();
  bool saveUser(int index);
  bool saveDevice(int index);
  // commits records atomically
  bool persistUsers(const int* indices, int count);
  bool persistDevices(const int* indices, int count);
  bool recoverUserJournal();
  bool recoverDeviceJournal();
  bool writeUserPrimary(int index);
  bool writeDevicePrimary(int index);
  void clearUserJournal();
  void clearDeviceJournal();
  void wipeUserTokens();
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
  
  
  
  uint32_t last_prune_attempt_day_ = 0;
  uint32_t prune_retry_at_ms_ = 0;
  uint32_t prune_attempts_ = 0;
  bool force_prune_hour_ = false;
  bool boot_prune_done_ = false;
  uint32_t revision_ = 0;
};

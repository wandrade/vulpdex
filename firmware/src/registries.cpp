#include "registries.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include <algorithm>
#include <utility>

#include "counter_store.h"
#include "log.h"
#include "nvs_guard.h"
#include "state_lock.h"
#include "notification.h"

namespace {

// earliest sane timestamp for the clock
constexpr uint32_t kUnixEpochFloor = 1700000000UL;







// blob magic values and registry versions
constexpr uint32_t kUserBlobMagic = 0x4A535552UL;   
constexpr uint32_t kDeviceBlobMagic = 0x4A534456UL;  
constexpr uint8_t kRegistryBlobVersion = 1;          
constexpr uint8_t kDeviceBlobVersion = 2;            

// packed nvs record for one user slot
struct __attribute__((packed)) UserBlob {
  uint32_t magic;
  uint8_t version;
  char account[65];
  char label[65];
};



// legacy device record without an alias
struct __attribute__((packed)) DeviceBlobV1 {
  uint32_t magic;
  uint8_t version;
  char source[129];
  uint32_t last_seen_day;
};

// current device record with alias
struct __attribute__((packed)) DeviceBlob {
  uint32_t magic;
  uint8_t version;
  char source[129];
  char alias[129];
  uint32_t last_seen_day;
};

// build the nvs key for a user slot
void userBlobKey(int index, char* out, size_t cap) {
  snprintf(out, cap, "u%02d", index + 1);
}

// build the nvs key for a device slot
void deviceBlobKey(int index, char* out, size_t cap) {
  snprintf(out, cap, "e%02d", index + 1);
}

// journal magic, version and keys for atomic multi-slot writes
constexpr uint32_t kUserJournalMagic = 0x4A554A31UL;
constexpr uint32_t kDeviceJournalMagic = 0x4A444A31UL;
constexpr uint8_t kRegistryJournalVersion = 1;

// journal commit record lists the slots staged before the commit
struct __attribute__((packed)) UserJournal {
  uint32_t magic;
  uint8_t version;
  uint8_t count;
  uint8_t indices[Registries::kUserCount];
};

struct __attribute__((packed)) DeviceJournal {
  uint32_t magic;
  uint8_t version;
  uint8_t count;
  uint8_t indices[Registries::kDeviceCount];
};

// staged copies use j/k keys, the commit record uses jm/km
void userJournalKey(int index, char* out, size_t cap) {
  snprintf(out, cap, "j%02d", index + 1);
}

void deviceJournalKey(int index, char* out, size_t cap) {
  snprintf(out, cap, "k%02d", index + 1);
}

constexpr const char* kUserJournalKey = "jm";
constexpr const char* kDeviceJournalKey = "km";

// token binding key records which account a utok entry belongs to
void tokenKey(int user, char* out, size_t cap) {
  snprintf(out, cap, "t%02d", user);
}

void tokenAccountKey(int user, char* out, size_t cap) {
  snprintf(out, cap, "b%02d", user);
}

// trim whitespace from a copy
String trimCopy(const String& input) {
  String value = input;
  value.trim();
  return value;
}

// copy a string into a fixed buffer
void copyTo(char* dst, size_t cap, const String& value) {
  if (cap == 0) {
    return;
  }
  strncpy(dst, value.c_str(), cap - 1);
  dst[cap - 1] = '\0';
}

// fit a provider name into the stored 128 byte field on a utf-8 boundary
String fitDeviceName(const String& input) {
  if (input.length() <= 128) {
    return input;
  }
  size_t limit = 128;
  // never split a multi-byte sequence
  while (limit > 0 &&
         (static_cast<unsigned char>(input[limit]) & 0xC0) == 0x80) {
    --limit;
  }
  return input.substring(0, limit);
}

// treat placeholder names as empty
bool isBlank(const String& value) {
  return value.length() == 0 || value == "unknown" || value == "unavailable" ||
         value == "none";
}

// parse a two digit slot key within range
bool parseIntKey(const String& key, int max, int& out) {
  String trimmed = trimCopy(key);
  if (trimmed.length() == 0 || trimmed.length() > 2) {
    return false;
  }
  for (size_t i = 0; i < trimmed.length(); ++i) {
    if (trimmed[i] < '0' || trimmed[i] > '9') {
      return false;
    }
  }
  int value = trimmed.toInt();
  if (value < 1 || value > max) {
    return false;
  }
  out = value;
  return true;
}

// write a json escaped string
void appendEscaped(String& out, const char* text) {
  if (text == nullptr) {
    return;
  }
  for (const char* p = text; *p != '\0'; ++p) {
    unsigned char c = static_cast<unsigned char>(*p);
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (c < 0x20) {
          char esc[7];
          snprintf(esc, sizeof(esc), "\\u%04x", c);
          out += esc;
        } else {
          out += static_cast<char>(c);
        }
        break;
    }
  }
}

// format a slot number with two digits
String twoDigit(int number) {
  char value[4];
  snprintf(value, sizeof(value), "%02d", number);
  return String(value);
}

}  

// fold unicode quotes and whitespace into plain ascii
String Registries::normalizeDeviceName(const String& input) {
  String out;
  out.reserve(input.length());
  bool pending_space = false;

  // rewrite the name character by character
  for (size_t i = 0; i < input.length();) {
    unsigned char c = static_cast<unsigned char>(input[i]);
    
    if (c == 0xE2 && i + 2 < input.length() &&
        static_cast<unsigned char>(input[i + 1]) == 0x80 &&
        (static_cast<unsigned char>(input[i + 2]) == 0x99 ||
         static_cast<unsigned char>(input[i + 2]) == 0x98 ||
         static_cast<unsigned char>(input[i + 2]) == 0x9B)) {
      if (pending_space && out.length() > 0) {
        out += ' ';
      }
      pending_space = false;
      out += '\'';
      i += 3;
      continue;
    }
    if (c == 0xCA && i + 1 < input.length() &&
        static_cast<unsigned char>(input[i + 1]) == 0xBC) {
      if (pending_space && out.length() > 0) {
        out += ' ';
      }
      pending_space = false;
      out += '\'';
      i += 2;
      continue;
    }
    if (c == 0xC2 && i + 1 < input.length() &&
        static_cast<unsigned char>(input[i + 1]) == 0xB4) {
      if (pending_space && out.length() > 0) {
        out += ' ';
      }
      pending_space = false;
      out += '\'';
      i += 2;
      continue;
    }
    if (c == '`') {
      if (pending_space && out.length() > 0) {
        out += ' ';
      }
      pending_space = false;
      out += '\'';
      ++i;
      continue;
    }
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
      pending_space = out.length() > 0;
      ++i;
      continue;
    }
    if (pending_space) {
      out += ' ';
      pending_space = false;
    }
    
    
    // lowercase ascii letters
    if (c >= 'A' && c <= 'Z') {
      out += static_cast<char>(c - 'A' + 'a');
    } else {
      out += static_cast<char>(c);
    }
    ++i;
  }
  return out;
}

// check that the clock is past the epoch floor
bool Registries::timeValid() {
  return time(nullptr) > static_cast<time_t>(kUnixEpochFloor);
}

// return the current utc day number
uint32_t Registries::todayUtcDay() {
  if (!timeValid()) {
    return 0;
  }
  return static_cast<uint32_t>(time(nullptr) / 86400);
}

// return a slot record under lock
UserRecord Registries::userAt(int index) const {
  StateGuard guard(__FILE__, __LINE__);
  if (index < 0 || index >= kUserCount) {
    return UserRecord();
  }
  return users_[index];
}

// return a slot record under lock
DeviceRecord Registries::deviceAt(int index) const {
  StateGuard guard(__FILE__, __LINE__);
  if (index < 0 || index >= kDeviceCount) {
    return DeviceRecord();
  }
  return devices_[index];
}

// report whether the player source is up
bool Registries::anyPlayerAvailable() const {
  StateGuard guard(__FILE__, __LINE__);
  return provider_ != nullptr && provider_->available();
}

// store service pointers and start with empty tables
void Registries::begin(LogService& log, NotificationService& notifications,
                       SelectionStore& selections) {
  log_ = &log;
  notifications_ = &notifications;
  selections_ = &selections;
  // clear both slot tables
  for (int i = 0; i < kUserCount; ++i) {
    users_[i] = UserRecord();
  }
  for (int i = 0; i < kDeviceCount; ++i) {
    devices_[i] = DeviceRecord();
  }
  loadUsers();
  loadDevices();
  // open the token namespace
  token_nvs_ = token_prefs_.begin("utok", false);
  if (!token_nvs_) {
    NvsGuard::logOpenFailure(*log_, "utok", false);
    log_->warn("REG", "per-user Spotify tokens are RAM only");
  }
  
  
  // repair the selected user and device slots
  healUserSelection("boot");
  healDeviceSelection("boot");
  // report readiness
  log_->info("REG", "registries ready, users=%d devices=%d", userCount(),
             deviceCount());
}

// open the user namespace
void Registries::loadUsers() {
  user_nvs_ = user_prefs_.begin("users", false);
  if (!user_nvs_) {
    NvsGuard::logOpenFailure(*log_, "users", false);
    log_->warn("REG", "users table is RAM only");
    return;
  }
  // finish any multi-slot write interrupted by a power cut
  recoverUserJournal();
  // read each user slot
  for (int i = 0; i < kUserCount; ++i) {
    char key[4];
    userBlobKey(i, key, sizeof(key));
    UserBlob blob;
    size_t len = user_prefs_.getBytes(key, &blob, sizeof(blob));
    // load a current record
    if (len == sizeof(blob) && blob.magic == kUserBlobMagic &&
        blob.version == kRegistryBlobVersion) {
      copyTo(users_[i].account, sizeof(users_[i].account), String(blob.account));
      copyTo(users_[i].label, sizeof(users_[i].label), String(blob.label));
      continue;
    }
    // fall back to legacy account and label keys
    if (len > 0) {
      NvsGuard::logCorruptRecord(*log_, "users", key,
                                 reinterpret_cast<const uint8_t*>(&blob), len);
      log_->warn("REG", "user %02d record is not a valid blob (%u bytes); "
                        "falling back to legacy keys",
                 i + 1, static_cast<unsigned>(len));
    }
    char account_key[4];
    char label_key[4];
    snprintf(account_key, sizeof(account_key), "a%02d", i + 1);
    snprintf(label_key, sizeof(label_key), "l%02d", i + 1);
    copyTo(users_[i].account, sizeof(users_[i].account),
           user_prefs_.getString(account_key, ""));
    copyTo(users_[i].label, sizeof(users_[i].label),
           user_prefs_.getString(label_key, ""));

    // rewrite legacy keys as one atomic record
    if (users_[i].used()) {
      UserBlob migrated;
      memset(&migrated, 0, sizeof(migrated));
      migrated.magic = kUserBlobMagic;
      migrated.version = kRegistryBlobVersion;
      snprintf(migrated.account, sizeof(migrated.account), "%s",
               users_[i].account);
      snprintf(migrated.label, sizeof(migrated.label), "%s", users_[i].label);
      if (user_prefs_.putBytes(key, &migrated, sizeof(migrated)) ==
          sizeof(migrated)) {
        user_prefs_.remove(account_key);
        user_prefs_.remove(label_key);
        log_->info("REG", "user %02d migrated to atomic record", i + 1);
      } else {
        log_->error("REG", "user %02d migration write failed", i + 1);
      }
    } else if (len > 0) {
      user_prefs_.remove(key);
    }
  }
}

// open the device namespace
void Registries::loadDevices() {
  device_nvs_ = device_prefs_.begin("devices", false);
  if (!device_nvs_) {
    NvsGuard::logOpenFailure(*log_, "devices", false);
    log_->warn("REG", "devices table is RAM only");
    return;
  }
  // finish any multi-slot write interrupted by a power cut
  recoverDeviceJournal();
  // read each device slot
  for (int i = 0; i < kDeviceCount; ++i) {
    char key[4];
    deviceBlobKey(i, key, sizeof(key));
    DeviceBlob blob;
    size_t len = device_prefs_.getBytes(key, &blob, sizeof(blob));
    // load a current record
    if (len == sizeof(blob) && blob.magic == kDeviceBlobMagic &&
        blob.version == kDeviceBlobVersion) {
      copyTo(devices_[i].source, sizeof(devices_[i].source),
             String(blob.source));
      copyTo(devices_[i].alias, sizeof(devices_[i].alias), String(blob.alias));
      devices_[i].last_seen_day = blob.last_seen_day;
      continue;
    }

    // migrate a legacy record to the alias-aware form
    DeviceBlobV1 old;
    const size_t old_len =
        device_prefs_.getBytes(key, &old, sizeof(old));
    if (old_len == sizeof(old) && old.magic == kDeviceBlobMagic &&
        old.version == 1) {
      copyTo(devices_[i].source, sizeof(devices_[i].source),
             String(old.source));
      devices_[i].alias[0] = '\0';
      devices_[i].last_seen_day = old.last_seen_day;
      DeviceBlob migrated;
      memset(&migrated, 0, sizeof(migrated));
      migrated.magic = kDeviceBlobMagic;
      migrated.version = kDeviceBlobVersion;
      snprintf(migrated.source, sizeof(migrated.source), "%s",
               devices_[i].source);
      migrated.last_seen_day = devices_[i].last_seen_day;
      if (device_prefs_.putBytes(key, &migrated, sizeof(migrated)) ==
          sizeof(migrated)) {
        log_->info("REG", "device %02d migrated to alias-aware record", i + 1);
      } else {
        log_->error("REG", "device %02d alias-aware migration failed", i + 1);
      }
      continue;
    }

    // fall back to legacy source and day keys
    if (len > 0 || old_len > 0) {
      NvsGuard::logCorruptRecord(*log_, "devices", key,
                                 reinterpret_cast<const uint8_t*>(&blob), len);
      log_->warn("REG", "device %02d record is not a valid blob (%u bytes); "
                        "falling back to legacy keys",
                 i + 1, static_cast<unsigned>(len));
    }
    char source_key[4];
    char day_key[4];
    snprintf(source_key, sizeof(source_key), "s%02d", i + 1);
    snprintf(day_key, sizeof(day_key), "d%02d", i + 1);
    copyTo(devices_[i].source, sizeof(devices_[i].source),
           device_prefs_.getString(source_key, ""));
    devices_[i].alias[0] = '\0';
    devices_[i].last_seen_day = device_prefs_.getUInt(day_key, 0);

    // rewrite legacy keys as one atomic record
    if (devices_[i].used()) {
      DeviceBlob migrated;
      memset(&migrated, 0, sizeof(migrated));
      migrated.magic = kDeviceBlobMagic;
      migrated.version = kDeviceBlobVersion;
      snprintf(migrated.source, sizeof(migrated.source), "%s",
               devices_[i].source);
      migrated.last_seen_day = devices_[i].last_seen_day;
      if (device_prefs_.putBytes(key, &migrated, sizeof(migrated)) ==
          sizeof(migrated)) {
        device_prefs_.remove(source_key);
        device_prefs_.remove(day_key);
        log_->info("REG", "device %02d migrated to atomic record", i + 1);
      } else {
        log_->error("REG", "device %02d migration write failed", i + 1);
      }
    } else if (len > 0) {
      device_prefs_.remove(key);
    }
  }
}

// write one packed user record to its primary key
bool Registries::writeUserPrimary(int index) {
  if (!user_nvs_) {
    return false;
  }
  char key[4];
  userBlobKey(index, key, sizeof(key));
  // drop the record when the slot is empty
  if (!users_[index].used()) {
    user_prefs_.remove(key);
    return true;
  }
  if (!NvsGuard::allowWrite(*log_, "users", key)) {
    return false;
  }
  UserBlob blob;
  memset(&blob, 0, sizeof(blob));
  blob.magic = kUserBlobMagic;
  blob.version = kRegistryBlobVersion;
  snprintf(blob.account, sizeof(blob.account), "%s", users_[index].account);
  snprintf(blob.label, sizeof(blob.label), "%s", users_[index].label);
  const size_t written = user_prefs_.putBytes(key, &blob, sizeof(blob));
  if (written != sizeof(blob)) {
    NvsGuard::logWriteFailure(*log_, "users", key, sizeof(blob), written);
    return false;
  }
  return true;
}

// write one packed user record
bool Registries::saveUser(int index) {
  StateGuard guard(__FILE__, __LINE__);
  ++revision_;
  if (!user_nvs_) {
    return false;
  }
  if (!writeUserPrimary(index)) {
    log_->error("REG", "failed writing atomic record for user %02d", index + 1);
    return false;
  }
  return true;
}

// write one packed device record to its primary key
bool Registries::writeDevicePrimary(int index) {
  if (!device_nvs_) {
    return false;
  }
  char key[4];
  deviceBlobKey(index, key, sizeof(key));
  // drop the record when the slot is empty
  if (!devices_[index].used()) {
    device_prefs_.remove(key);
    return true;
  }
  DeviceBlob blob;
  memset(&blob, 0, sizeof(blob));
  blob.magic = kDeviceBlobMagic;
  blob.version = kDeviceBlobVersion;
  snprintf(blob.source, sizeof(blob.source), "%s", devices_[index].source);
  snprintf(blob.alias, sizeof(blob.alias), "%s", devices_[index].alias);
  blob.last_seen_day = devices_[index].last_seen_day;
  return device_prefs_.putBytes(key, &blob, sizeof(blob)) == sizeof(blob);
}

// write one packed device record
bool Registries::saveDevice(int index) {
  ++revision_;
  if (!device_nvs_) {
    return false;
  }
  if (!writeDevicePrimary(index)) {
    log_->error("REG", "failed writing atomic record for device %02d",
                index + 1);
    return false;
  }
  return true;
}

// drop the user journal and any staged copies
void Registries::clearUserJournal() {
  if (!user_nvs_) {
    return;
  }
  user_prefs_.remove(kUserJournalKey);
  for (int i = 0; i < kUserCount; ++i) {
    char key[4];
    userJournalKey(i, key, sizeof(key));
    user_prefs_.remove(key);
  }
}

// drop the device journal and any staged copies
void Registries::clearDeviceJournal() {
  if (!device_nvs_) {
    return;
  }
  device_prefs_.remove(kDeviceJournalKey);
  for (int i = 0; i < kDeviceCount; ++i) {
    char key[4];
    deviceJournalKey(i, key, sizeof(key));
    device_prefs_.remove(key);
  }
}

// finish a user journal committed before a power cut
bool Registries::recoverUserJournal() {
  if (!user_nvs_) {
    return false;
  }
  UserJournal journal;
  size_t len = user_prefs_.getBytes(kUserJournalKey, &journal, sizeof(journal));
  const bool valid =
      len == sizeof(journal) && journal.magic == kUserJournalMagic &&
      journal.version == kRegistryJournalVersion &&
      journal.count <= kUserCount;
  if (!valid) {
    if (len > 0) {
      NvsGuard::logCorruptRecord(*log_, "users", kUserJournalKey,
                                 reinterpret_cast<const uint8_t*>(&journal),
                                 len);
      user_prefs_.remove(kUserJournalKey);
    }
    // staged copies without a commit are harmless
    for (int i = 0; i < kUserCount; ++i) {
      char key[4];
      userJournalKey(i, key, sizeof(key));
      user_prefs_.remove(key);
    }
    return true;
  }
  bool ok = true;
  for (int i = 0; i < journal.count; ++i) {
    const int index = journal.indices[i];
    if (index >= kUserCount) {
      continue;
    }
    char key[4];
    userJournalKey(index, key, sizeof(key));
    UserBlob blob;
    const size_t blob_len = user_prefs_.getBytes(key, &blob, sizeof(blob));
    if (blob_len != sizeof(blob) || blob.magic != kUserBlobMagic ||
        blob.version != kRegistryBlobVersion) {
      ok = false;
      continue;
    }
    char primary[4];
    userBlobKey(index, primary, sizeof(primary));
    if (user_prefs_.putBytes(primary, &blob, sizeof(blob)) != sizeof(blob)) {
      ok = false;
    }
  }
  if (ok) {
    clearUserJournal();
    log_->info("REG", "user journal recovered after a power cut");
  } else {
    log_->error("REG", "user journal recovery incomplete; retrying at boot");
  }
  return ok;
}

// finish a device journal committed before a power cut
bool Registries::recoverDeviceJournal() {
  if (!device_nvs_) {
    return false;
  }
  DeviceJournal journal;
  size_t len =
      device_prefs_.getBytes(kDeviceJournalKey, &journal, sizeof(journal));
  const bool valid =
      len == sizeof(journal) && journal.magic == kDeviceJournalMagic &&
      journal.version == kRegistryJournalVersion &&
      journal.count <= kDeviceCount;
  if (!valid) {
    if (len > 0) {
      NvsGuard::logCorruptRecord(*log_, "devices", kDeviceJournalKey,
                                 reinterpret_cast<const uint8_t*>(&journal),
                                 len);
      device_prefs_.remove(kDeviceJournalKey);
    }
    for (int i = 0; i < kDeviceCount; ++i) {
      char key[4];
      deviceJournalKey(i, key, sizeof(key));
      device_prefs_.remove(key);
    }
    return true;
  }
  bool ok = true;
  for (int i = 0; i < journal.count; ++i) {
    const int index = journal.indices[i];
    if (index >= kDeviceCount) {
      continue;
    }
    char key[4];
    deviceJournalKey(index, key, sizeof(key));
    DeviceBlob blob;
    const size_t blob_len = device_prefs_.getBytes(key, &blob, sizeof(blob));
    if (blob_len != sizeof(blob) || blob.magic != kDeviceBlobMagic ||
        blob.version != kDeviceBlobVersion) {
      ok = false;
      continue;
    }
    char primary[4];
    deviceBlobKey(index, primary, sizeof(primary));
    if (device_prefs_.putBytes(primary, &blob, sizeof(blob)) != sizeof(blob)) {
      ok = false;
    }
  }
  if (ok) {
    clearDeviceJournal();
    log_->info("REG", "device journal recovered after a power cut");
  } else {
    log_->error("REG", "device journal recovery incomplete; retrying at boot");
  }
  return ok;
}

// fault test: write a user or device journal commit directly
bool Registries::debugInjectTornJournal(bool users, bool complete) {
  if (users) {
    if (!user_nvs_) {
      return false;
    }
    const int indices[2] = {0, 1};
    if (complete) {
      for (int i = 0; i < 2; ++i) {
        char key[4];
        userJournalKey(indices[i], key, sizeof(key));
        UserBlob blob;
        memset(&blob, 0, sizeof(blob));
        blob.magic = kUserBlobMagic;
        blob.version = kRegistryBlobVersion;
        snprintf(blob.account, sizeof(blob.account), "%s",
                 users_[indices[i]].account);
        snprintf(blob.label, sizeof(blob.label), "%s",
                 users_[indices[i]].label);
        if (user_prefs_.putBytes(key, &blob, sizeof(blob)) != sizeof(blob)) {
          return false;
        }
      }
    } else {
      for (int i = 0; i < 2; ++i) {
        char key[4];
        userJournalKey(indices[i], key, sizeof(key));
        user_prefs_.remove(key);
      }
    }
    UserJournal journal;
    memset(&journal, 0, sizeof(journal));
    journal.magic = kUserJournalMagic;
    journal.version = kRegistryJournalVersion;
    journal.count = 2;
    journal.indices[0] = 0;
    journal.indices[1] = 1;
    const size_t written =
        user_prefs_.putBytes(kUserJournalKey, &journal, sizeof(journal));
    log_->warn("REG", "fault test: %s user journal injected (%u bytes)",
               complete ? "complete" : "torn",
               static_cast<unsigned>(written));
    return written == sizeof(journal);
  }

  if (!device_nvs_) {
    return false;
  }
  const int indices[2] = {0, 1};
  if (complete) {
    for (int i = 0; i < 2; ++i) {
      char key[4];
      deviceJournalKey(indices[i], key, sizeof(key));
      DeviceBlob blob;
      memset(&blob, 0, sizeof(blob));
      blob.magic = kDeviceBlobMagic;
      blob.version = kDeviceBlobVersion;
      snprintf(blob.source, sizeof(blob.source), "%s",
               devices_[indices[i]].source);
      snprintf(blob.alias, sizeof(blob.alias), "%s",
               devices_[indices[i]].alias);
      blob.last_seen_day = devices_[indices[i]].last_seen_day;
      if (device_prefs_.putBytes(key, &blob, sizeof(blob)) != sizeof(blob)) {
        return false;
      }
    }
  } else {
    for (int i = 0; i < 2; ++i) {
      char key[4];
      deviceJournalKey(indices[i], key, sizeof(key));
      device_prefs_.remove(key);
    }
  }
  DeviceJournal journal;
  memset(&journal, 0, sizeof(journal));
  journal.magic = kDeviceJournalMagic;
  journal.version = kRegistryJournalVersion;
  journal.count = 2;
  journal.indices[0] = 0;
  journal.indices[1] = 1;
  const size_t written =
      device_prefs_.putBytes(kDeviceJournalKey, &journal, sizeof(journal));
  log_->warn("REG", "fault test: %s device journal injected (%u bytes)",
             complete ? "complete" : "torn",
             static_cast<unsigned>(written));
  return written == sizeof(journal);
}

void Registries::debugClearJournal(bool users) {
  if (users) {
    clearUserJournal();
  } else {
    clearDeviceJournal();
  }
}

bool Registries::debugCorruptRecord(bool users, int index) {
  const uint8_t junk[8] = {0xDE, 0xAD, 0xBE, 0xEF, 0x00, 0x11, 0x22, 0x33};
  char key[4];
  if (users) {
    if (!user_nvs_ || index < 0 || index >= kUserCount) {
      return false;
    }
    userBlobKey(index, key, sizeof(key));
    const size_t written = user_prefs_.putBytes(key, junk, sizeof(junk));
    log_->warn("REG", "fault test: corrupt user record in slot %02d (%u bytes)",
               index + 1, static_cast<unsigned>(written));
    return written == sizeof(junk);
  }
  if (!device_nvs_ || index < 0 || index >= kDeviceCount) {
    return false;
  }
  deviceBlobKey(index, key, sizeof(key));
  const size_t written = device_prefs_.putBytes(key, junk, sizeof(junk));
  log_->warn("REG", "fault test: corrupt device record in slot %02d (%u bytes)",
             index + 1, static_cast<unsigned>(written));
  return written == sizeof(junk);
}

// stage, commit and apply a set of user slots atomically
bool Registries::persistUsers(const int* indices, int count) {
  StateGuard guard(__FILE__, __LINE__);
  ++revision_;
  if (!user_nvs_) {
    return false;
  }
  if (count <= 0) {
    return true;
  }
  if (!recoverUserJournal()) {
    return false;
  }
  // stage every new record before the commit record
  for (int i = 0; i < count; ++i) {
    const int index = indices[i];
    if (index < 0 || index >= kUserCount) {
      continue;
    }
    UserBlob blob;
    memset(&blob, 0, sizeof(blob));
    blob.magic = kUserBlobMagic;
    blob.version = kRegistryBlobVersion;
    snprintf(blob.account, sizeof(blob.account), "%s", users_[index].account);
    snprintf(blob.label, sizeof(blob.label), "%s", users_[index].label);
    char key[4];
    userJournalKey(index, key, sizeof(key));
    if (!NvsGuard::allowWrite(*log_, "users", key)) {
      clearUserJournal();
      return false;
    }
    const size_t staged = user_prefs_.putBytes(key, &blob, sizeof(blob));
    if (staged != sizeof(blob)) {
      NvsGuard::logWriteFailure(*log_, "users", key, sizeof(blob), staged);
      log_->error("REG", "user journal stage failed for slot %02d", index + 1);
      clearUserJournal();
      return false;
    }
  }
  // the commit record is the single write that makes the batch real
  UserJournal journal;
  memset(&journal, 0, sizeof(journal));
  journal.magic = kUserJournalMagic;
  journal.version = kRegistryJournalVersion;
  journal.count = static_cast<uint8_t>(count);
  for (int i = 0; i < count; ++i) {
    journal.indices[i] = static_cast<uint8_t>(indices[i]);
  }
  if (!NvsGuard::allowWrite(*log_, "users", kUserJournalKey)) {
    clearUserJournal();
    return false;
  }
  const size_t committed =
      user_prefs_.putBytes(kUserJournalKey, &journal, sizeof(journal));
  if (committed != sizeof(journal)) {
    NvsGuard::logWriteFailure(*log_, "users", kUserJournalKey,
                              sizeof(journal), committed);
    log_->error("REG", "user journal commit failed");
    clearUserJournal();
    return false;
  }
  // apply the staged records; boot recovery repeats this if interrupted
  bool ok = true;
  for (int i = 0; i < count; ++i) {
    if (!writeUserPrimary(indices[i])) {
      ok = false;
    }
  }
  if (ok) {
    clearUserJournal();
  } else {
    log_->error("REG", "user journal left pending for boot recovery");
  }
  return ok;
}

// stage, commit and apply a set of device slots atomically
bool Registries::persistDevices(const int* indices, int count) {
  StateGuard guard(__FILE__, __LINE__);
  ++revision_;
  if (!device_nvs_) {
    return false;
  }
  if (count <= 0) {
    return true;
  }
  if (!recoverDeviceJournal()) {
    return false;
  }
  // stage every new record before the commit record
  for (int i = 0; i < count; ++i) {
    const int index = indices[i];
    if (index < 0 || index >= kDeviceCount) {
      continue;
    }
    DeviceBlob blob;
    memset(&blob, 0, sizeof(blob));
    blob.magic = kDeviceBlobMagic;
    blob.version = kDeviceBlobVersion;
    snprintf(blob.source, sizeof(blob.source), "%s", devices_[index].source);
    snprintf(blob.alias, sizeof(blob.alias), "%s", devices_[index].alias);
    blob.last_seen_day = devices_[index].last_seen_day;
    char key[4];
    deviceJournalKey(index, key, sizeof(key));
    if (!NvsGuard::allowWrite(*log_, "devices", key)) {
      clearDeviceJournal();
      return false;
    }
    const size_t staged = device_prefs_.putBytes(key, &blob, sizeof(blob));
    if (staged != sizeof(blob)) {
      NvsGuard::logWriteFailure(*log_, "devices", key, sizeof(blob), staged);
      log_->error("REG", "device journal stage failed for slot %02d",
                  index + 1);
      clearDeviceJournal();
      return false;
    }
  }
  // the commit record is the single write that makes the batch real
  DeviceJournal journal;
  memset(&journal, 0, sizeof(journal));
  journal.magic = kDeviceJournalMagic;
  journal.version = kRegistryJournalVersion;
  journal.count = static_cast<uint8_t>(count);
  for (int i = 0; i < count; ++i) {
    journal.indices[i] = static_cast<uint8_t>(indices[i]);
  }
  if (!NvsGuard::allowWrite(*log_, "devices", kDeviceJournalKey)) {
    clearDeviceJournal();
    return false;
  }
  const size_t committed =
      device_prefs_.putBytes(kDeviceJournalKey, &journal, sizeof(journal));
  if (committed != sizeof(journal)) {
    NvsGuard::logWriteFailure(*log_, "devices", kDeviceJournalKey,
                              sizeof(journal), committed);
    log_->error("REG", "device journal commit failed");
    clearDeviceJournal();
    return false;
  }
  // apply the staged records; boot recovery repeats this if interrupted
  bool ok = true;
  for (int i = 0; i < count; ++i) {
    if (!writeDevicePrimary(indices[i])) {
      ok = false;
    }
  }
  if (ok) {
    clearDeviceJournal();
  } else {
    log_->error("REG", "device journal left pending for boot recovery");
  }
  return ok;
}

// rewrite every user slot from the import
bool Registries::replaceUsers(const std::vector<UserRecord>& records) {
  StateGuard guard(__FILE__, __LINE__);
  if (records.size() != static_cast<size_t>(kUserCount)) {
    return false;
  }
  for (int i = 0; i < kUserCount; ++i) {
    users_[i] = records[i];
  }
  // the whole table is one journaled generation
  int indices[kUserCount];
  for (int i = 0; i < kUserCount; ++i) {
    indices[i] = i;
  }
  wipeUserTokens();
  const bool ok = persistUsers(indices, kUserCount);
  log_->info("REG", "replaced user table from import, %d entries now",
             userCount());
  return ok;
}

// rewrite every device slot from the import
bool Registries::replaceDevices(const std::vector<DeviceRecord>& records) {
  StateGuard guard(__FILE__, __LINE__);
  if (records.size() != static_cast<size_t>(kDeviceCount)) {
    return false;
  }
  for (int i = 0; i < kDeviceCount; ++i) {
    devices_[i] = records[i];
  }
  int indices[kDeviceCount];
  for (int i = 0; i < kDeviceCount; ++i) {
    indices[i] = i;
  }
  const bool ok = persistDevices(indices, kDeviceCount);
  healDeviceSelection("import");
  log_->info("REG", "replaced device table from import, %d entries now",
             deviceCount());
  return ok;
}

// validate the slot number and check it is filled
bool Registries::userUsed(int user) const {
  StateGuard guard(__FILE__, __LINE__);
  return user >= 1 && user <= kUserCount && users_[user - 1].used();
}

// validate the slot number and check it is filled
bool Registries::deviceUsed(int device) const {
  StateGuard guard(__FILE__, __LINE__);
  return device >= 1 && device <= kDeviceCount && devices_[device - 1].used();
}

// count filled user slots
int Registries::userCount() const {
  StateGuard guard(__FILE__, __LINE__);
  int count = 0;
  for (int i = 0; i < kUserCount; ++i) {
    if (users_[i].used()) {
      ++count;
    }
  }
  return count;
}

// count filled device slots
int Registries::deviceCount() const {
  StateGuard guard(__FILE__, __LINE__);
  int count = 0;
  for (int i = 0; i < kDeviceCount; ++i) {
    if (devices_[i].used()) {
      ++count;
    }
  }
  return count;
}

// return the first empty user slot or -1
int Registries::lowestFreeUser() const {
  for (int i = 0; i < kUserCount; ++i) {
    if (!users_[i].used()) {
      return i + 1;
    }
  }
  return -1;
}

// return the first empty device slot or -1
int Registries::lowestFreeDevice() const {
  for (int i = 0; i < kDeviceCount; ++i) {
    if (!devices_[i].used()) {
      return i + 1;
    }
  }
  return -1;
}

// keep the current selection when its slot is filled
void Registries::healUserSelection(const char* reason) {
  StateGuard guard(__FILE__, __LINE__);
  int selected = 0;
  bool needs = false;
  bool has_selection =
      SelectionStore::parseNumber(selections_->user(), kUserCount, selected, needs);
  if (has_selection) {
    // a valid selection is never rewritten by self-heal; only a short form is
    // canonicalised
    if (needs) {
      char writer[64];
      snprintf(writer, sizeof(writer), "self-heal(%s)", reason);
      selections_->setUser(twoDigit(selected), nullptr, writer);
    }
    return;
  }
  // otherwise fall back to the lowest filled slot
  int lowest = -1;
  for (int i = 0; i < kUserCount; ++i) {
    if (users_[i].used()) {
      lowest = i + 1;
      break;
    }
  }
  if (lowest > 0) {
    String value = twoDigit(lowest);
    if (selections_->user() != value) {
      char writer[64];
      snprintf(writer, sizeof(writer), "self-heal(%s)", reason);
      selections_->setUser(value, nullptr, writer);
      log_->info("REG", "self-heal (%s): selected user -> %s", reason,
                 value.c_str());
    }
    return;
  }
  // clear the selection when no users remain
  if (selections_->user().length() > 0) {
    char writer[64];
    snprintf(writer, sizeof(writer), "self-heal(%s)", reason);
    selections_->clearUser(writer);
    log_->info("REG", "self-heal (%s): no users, selection cleared", reason);
  }
}

// keep the current device selection when its slot is filled
void Registries::healDeviceSelection(const char* reason) {
  StateGuard guard(__FILE__, __LINE__);
  int selected = 0;
  bool needs = false;
  bool has_selection = SelectionStore::parseNumber(selections_->device(),
                                                   kDeviceCount, selected,
                                                   needs);
  if (has_selection) {
    // A valid selection is authoritative even when its slot is temporarily
    // empty (for example a failed NVS read). Never silently move it to another
    // device; only canonicalise a one digit value.
    if (needs) {
      char writer[64];
      snprintf(writer, sizeof(writer), "self-heal(%s)", reason);
      selections_->setDevice(twoDigit(selected), nullptr, writer);
    }
    return;
  }
  // otherwise fall back to the lowest filled slot
  int lowest = -1;
  for (int i = 0; i < kDeviceCount; ++i) {
    if (devices_[i].used()) {
      lowest = i + 1;
      break;
    }
  }
  if (lowest > 0) {
    String value = twoDigit(lowest);
    if (selections_->device() != value) {
      char writer[64];
      snprintf(writer, sizeof(writer), "self-heal(%s)", reason);
      selections_->setDevice(value, nullptr, writer);
      log_->info("REG", "self-heal (%s): selected device -> %s", reason,
                 value.c_str());
    }
    return;
  }
  // clear the selection when no devices remain
  if (selections_->device().length() > 0) {
    char writer[64];
    snprintf(writer, sizeof(writer), "self-heal(%s)", reason);
    selections_->clearDevice(writer);
    log_->info("REG", "self-heal (%s): no devices, selection cleared", reason);
  }
}

// apply a partial user table from json
bool Registries::putUsers(const JsonValue* usersObject,
                          std::vector<RegistryFieldResult>& applied,
                          std::vector<RegistryFieldResult>& rejected,
                          String& error) {
  StateGuard guard(__FILE__, __LINE__);
  // reset the result lists
  applied.clear();
  rejected.clear();
  error = "";
  if (usersObject == nullptr || !usersObject->isObject()) {
    error = "users must be an object";
    return false;
  }

  struct Change {
    int index = 0;  
    String account;
    String label;
    bool clear = false;
  };
  std::vector<Change> changes;

  // validate each requested user entry
  for (const auto& member : usersObject->members) {
    int index = 0;
    if (!parseIntKey(member.first, kUserCount, index)) {
      error = String("invalid user key '") + member.first + "'";
      return false;
    }
    const JsonValue* entry = member.second;
    if (entry == nullptr || !entry->isObject()) {
      error = String("user '") + member.first + "' must be an object";
      return false;
    }
    // start from the slot's current values
    Change change;
    change.index = index;
    change.account = users_[index - 1].account;
    change.label = users_[index - 1].label;
    bool has_account = false;
    bool has_label = false;
    const JsonValue* account = entry->get("account");
    const JsonValue* label = entry->get("label");
    if (account != nullptr) {
      if (!account->isString()) {
        error = String("user '") + member.first + "' account must be a string";
        return false;
      }
      change.account = trimCopy(account->text);
      has_account = true;
    }
    if (label != nullptr) {
      if (!label->isString()) {
        error = String("user '") + member.first + "' label must be a string";
        return false;
      }
      change.label = trimCopy(label->text);
      has_label = true;
    }
    change.clear = change.account.length() == 0 && change.label.length() == 0;

    // reject values that break the slot rules
    RegistryFieldResult result;
    result.index = index;
    result.field = has_account ? "account" : "label";
    result.value = has_account ? change.account : change.label;
    if (change.account.length() > 64) {
      result.reason = "account longer than 64 characters";
      rejected.push_back(result);
      continue;
    }
    if (change.label.length() > 64) {
      result.reason = "label longer than 64 characters";
      rejected.push_back(result);
      continue;
    }
    if (change.account.length() == 0 && change.label.length() > 0) {
      result.reason = "account required when a label is set";
      rejected.push_back(result);
      continue;
    }
    changes.push_back(change);
  }

  // stop before writing when anything was rejected
  if (!rejected.empty()) {
    applied.clear();
    return true;
  }

  // apply each accepted change, then store the batch atomically
  int touched[kUserCount];
  int touched_count = 0;
  for (const Change& change : changes) {
    int index = change.index - 1;
    const String old_account = users_[index].account;
    // clear the slot when both fields are empty
    if (change.clear) {
      users_[index] = UserRecord();
      RegistryFieldResult result;
      result.index = change.index;
      result.field = "entry";
      result.value = "";
      applied.push_back(result);
    } else {
      // store the new account and label
      copyTo(users_[index].account, sizeof(users_[index].account),
             change.account);
      copyTo(users_[index].label, sizeof(users_[index].label), change.label);
      RegistryFieldResult account_result;
      account_result.index = change.index;
      account_result.field = "account";
      account_result.value = change.account;
      applied.push_back(account_result);
      RegistryFieldResult label_result;
      label_result.index = change.index;
      label_result.field = "label";
      label_result.value = change.label;
      applied.push_back(label_result);
    }
    // a cleared or re-keyed slot must not keep the old account's token
    if (change.clear || change.account != old_account) {
      clearUserRefreshToken(change.index);
    }
    touched[touched_count++] = index;
  }

  if (!persistUsers(touched, touched_count)) {
    error = "failed to persist the user table";
    return false;
  }
  // repair selection after the writes
  healUserSelection("put users");
  log_->info("REG", "users written, %d entries now", userCount());
  return true;
}

// reject an out of range or empty slot
bool Registries::removeUser(int user, bool& ok, String& message) {
  StateGuard guard(__FILE__, __LINE__);
  ok = false;
  if (user < 1 || user > kUserCount) {
    message = "invalid user";
    notifications_->emit("user.invalid", user);
    return false;
  }
  if (!users_[user - 1].used()) {
    message = "user already empty";
    notifications_->emit("user.already_empty", user);
    return false;
  }
  // clear the slot, its token and repair selection
  const UserRecord previous = users_[user - 1];
  users_[user - 1] = UserRecord();
  clearUserRefreshToken(user);
  if (!saveUser(user - 1)) {
    // keep ram and nvs consistent when the write fails
    users_[user - 1] = previous;
    message = "user storage write failed";
    return false;
  }
  healUserSelection("remove user");
  ok = true;
  message = "user removed";
  notifications_->emit("user.removed", user);
  log_->info("REG", "removed user %02d, %d remain", user, userCount());
  return true;
}

// trim and validate the new account
bool Registries::appendUser(const String& account, const String& label, int& slot,
                            String& message) {
  StateGuard guard(__FILE__, __LINE__);
  slot = 0;
  String trimmed_account = trimCopy(account);
  String trimmed_label = trimCopy(label);
  if (trimmed_account.length() == 0) {
    message = "account required";
    return false;
  }
  if (trimmed_account.length() > 64 || trimmed_label.length() > 64) {
    message = "user field longer than 64 characters";
    return false;
  }
  // require a free slot
  int free = lowestFreeUser();
  if (free < 0) {
    message = "user list full";
    notifications_->emit("reg.user_list_full",
                         trimmed_label.length() > 0 ? trimmed_label.c_str()
                                                    : trimmed_account.c_str());
    return false;
  }
  // store the new account and label
  int index = free - 1;
  copyTo(users_[index].account, sizeof(users_[index].account), trimmed_account);
  copyTo(users_[index].label, sizeof(users_[index].label), trimmed_label);
  // a reused slot must not inherit an old account's token
  clearUserRefreshToken(free);
  if (!saveUser(index)) {
    users_[index] = UserRecord();
    message = "user storage write failed";
    return false;
  }
  slot = free;
  message = "user appended";
  healUserSelection("append user");
  notifications_->emit("reg.user_registered_new", free,
                       trimmed_label.length() > 0 ? trimmed_label.c_str()
                                                  : trimmed_account.c_str());
  log_->info("REG", "appended user %02d '%s'", free, trimmed_account.c_str());
  return true;
}

// match the exact account
int Registries::userIndexForSpotifyAccount(const String& id) const {
  StateGuard guard(__FILE__, __LINE__);
  String target = id;
  target.trim();
  if (target.length() == 0) {
    return 0;
  }
  // scan filled slots for the account
  for (int i = 0; i < kUserCount; ++i) {
    if (!users_[i].used()) {
      continue;
    }
    if (String(users_[i].account) == target) {
      return i + 1;
    }
  }
  return 0;
}

// match normalized labels
int Registries::userIndexForLabel(const String& label) const {
  StateGuard guard(__FILE__, __LINE__);
  String target = normalizeDeviceName(label);
  if (target.length() == 0) {
    return 0;
  }
  for (int i = 0; i < kUserCount; ++i) {
    if (!users_[i].used() || users_[i].label[0] == '\0') {
      continue;
    }
    if (normalizeDeviceName(String(users_[i].label)) == target) {
      return i + 1;
    }
  }
  return 0;
}

// overwrite a user slot with spotify identity
bool Registries::setSpotifyUserIdentity(int user, const String& account,
                                        const String& label, String& error) {
  StateGuard guard(__FILE__, __LINE__);
  error = "";
  // validate the slot and fields
  if (user < 1 || user > kUserCount) {
    error = "user number out of range";
    return false;
  }
  String next_account = trimCopy(account);
  String next_label = trimCopy(label);
  if (next_account.length() == 0) {
    error = "Spotify user id is empty";
    return false;
  }
  if (next_account.length() > 64 || next_label.length() > 64) {
    error = "Spotify user field longer than 64 characters";
    return false;
  }
  // keep a curated label when the provider sends none
  if (next_label.length() == 0 &&
      users_[user - 1].label[0] != '\0') {
    next_label = users_[user - 1].label;
  }
  // store the identity; any old token belongs to the previous account
  copyTo(users_[user - 1].account, sizeof(users_[user - 1].account),
         next_account);
  copyTo(users_[user - 1].label, sizeof(users_[user - 1].label), next_label);
  clearUserRefreshToken(user);
  if (!saveUser(user - 1)) {
    error = "user storage write failed";
    return false;
  }
  return true;
}

// store or remove a trimmed token, bound to the slot's current account
bool Registries::setUserRefreshToken(int user, const String& token) {
  StateGuard guard(__FILE__, __LINE__);
  if (!token_nvs_ || user < 1 || user > kUserCount) {
    return false;
  }
  char key[4];
  char account_key[4];
  tokenKey(user, key, sizeof(key));
  tokenAccountKey(user, account_key, sizeof(account_key));
  String value = token;
  value.trim();
  // drop the token and its binding when empty
  if (value.length() == 0) {
    token_prefs_.remove(key);
    token_prefs_.remove(account_key);
    return true;
  }
  // record which account the token was issued for
  const String account = String(users_[user - 1].account);
  if (token_prefs_.putString(key, value) != value.length()) {
    return false;
  }
  if (token_prefs_.putString(account_key, account) != account.length()) {
    token_prefs_.remove(key);
    token_prefs_.remove(account_key);
    return false;
  }
  return true;
}

// read the stored token, rejecting one that does not match the slot
String Registries::userRefreshToken(int user) {
  StateGuard guard(__FILE__, __LINE__);
  if (!token_nvs_ || user < 1 || user > kUserCount) {
    return String();
  }
  char key[4];
  char account_key[4];
  tokenKey(user, key, sizeof(key));
  tokenAccountKey(user, account_key, sizeof(account_key));
  const String token = token_prefs_.getString(key, "");
  if (token.length() == 0) {
    return String();
  }
  const String stored_account = token_prefs_.getString(account_key, "");
  const String slot_account = String(users_[user - 1].account);
  if (stored_account.length() == 0 || stored_account != slot_account) {
    // a reused or re-keyed slot must never play as the previous account
    token_prefs_.remove(key);
    token_prefs_.remove(account_key);
    log_->warn("REG", "dropped spotify token for user %02d: account mismatch",
               user);
    return String();
  }
  return token;
}

// clear the token and its account binding
void Registries::clearUserRefreshToken(int user) {
  setUserRefreshToken(user, "");
}

// clear every per-user token after a whole-table import
void Registries::wipeUserTokens() {
  for (int user = 1; user <= kUserCount; ++user) {
    clearUserRefreshToken(user);
  }
}

// match normalized accounts
int Registries::userIndexForAccount(const String& account) const {
  StateGuard guard(__FILE__, __LINE__);
  String target = normalizeDeviceName(account);
  if (target.length() == 0) {
    return 0;
  }
  for (int i = 0; i < kUserCount; ++i) {
    if (!users_[i].used()) {
      continue;
    }
    if (normalizeDeviceName(String(users_[i].account)) == target) {
      return i + 1;
    }
  }
  return 0;
}

// count slots with the same account
int Registries::accountUserCount(const String& account) const {
  StateGuard guard(__FILE__, __LINE__);
  String target = normalizeDeviceName(account);
  if (target.length() == 0) {
    return 0;
  }
  int count = 0;
  for (int i = 0; i < kUserCount; ++i) {
    if (!users_[i].used()) {
      continue;
    }
    if (normalizeDeviceName(String(users_[i].account)) == target) {
      ++count;
    }
  }
  return count;
}

// skip invalid or unchanged labels
bool Registries::refreshUserLabel(int user, const String& label,
                                  bool& changed) {
  StateGuard guard(__FILE__, __LINE__);
  changed = false;
  if (user < 1 || user > kUserCount || !users_[user - 1].used()) {
    return false;
  }
  String trimmed = trimCopy(label);
  if (trimmed.length() > 64) {
    return false;
  }
  if (trimmed == users_[user - 1].label) {
    return true;
  }
  // store a changed label
  copyTo(users_[user - 1].label, sizeof(users_[user - 1].label), trimmed);
  saveUser(user - 1);
  changed = true;
  log_->info("REG", "refreshed user %02d label to '%s'", user, trimmed.c_str());
  return true;
}

// apply a partial device table from json
bool Registries::putDevices(const JsonValue* devicesObject,
                            std::vector<RegistryFieldResult>& applied,
                            std::vector<RegistryFieldResult>& rejected,
                            String& error) {
  StateGuard guard(__FILE__, __LINE__);
  // reset the result lists
  applied.clear();
  rejected.clear();
  error = "";
  if (devicesObject == nullptr || !devicesObject->isObject()) {
    error = "devices must be an object";
    return false;
  }

  struct Change {
    int index = 0;
    bool has_source = false;
    bool has_alias = false;
    String source;
    String alias;
    bool clear = false;
  };
  std::vector<Change> changes;

  // validate each requested device entry
  for (const auto& member : devicesObject->members) {
    int index = 0;
    if (!parseIntKey(member.first, kDeviceCount, index)) {
      error = String("invalid device key '") + member.first + "'";
      return false;
    }
    const JsonValue* entry = member.second;
    if (entry == nullptr || !entry->isObject()) {
      error = String("device '") + member.first + "' must be an object";
      return false;
    }
    Change change;
    change.index = index;
    // accept source and alias when present
    const JsonValue* source = entry->get("source");
    const JsonValue* alias = entry->get("alias");
    if (source != nullptr) {
      if (!source->isString()) {
        error = String("device '") + member.first + "' source must be a string";
        return false;
      }
      change.has_source = true;
      change.source = trimCopy(source->text);
      if (change.source.length() > 128) {
        RegistryFieldResult result;
        result.index = index;
        result.field = "source";
        result.value = change.source;
        result.reason = "source longer than 128 characters";
        rejected.push_back(result);
        continue;
      }
      change.clear = change.source.length() == 0;
    }
    if (alias != nullptr) {
      if (!alias->isString()) {
        error = String("device '") + member.first + "' alias must be a string";
        return false;
      }
      change.has_alias = true;
      change.alias = trimCopy(alias->text);
      if (change.alias.length() > 128) {
        RegistryFieldResult result;
        result.index = index;
        result.field = "alias";
        result.value = change.alias;
        result.reason = "alias longer than 128 characters";
        rejected.push_back(result);
        continue;
      }
    }
    // require at least one field
    if (!change.has_source && !change.has_alias) {
      error = String("device '") + member.first +
              "' needs a source or alias field";
      return false;
    }
    // require an existing source before an alias
    if (!change.has_source && !devices_[index - 1].used()) {
      RegistryFieldResult result;
      result.index = index;
      result.field = "alias";
      result.value = change.alias;
      result.reason = "source required before an alias";
      rejected.push_back(result);
      continue;
    }
    changes.push_back(change);
  }

  // stop before writing when anything was rejected
  if (!rejected.empty()) {
    applied.clear();
    return true;
  }

  // resolve the current online sources
  std::vector<String> raw;
  std::vector<String> norms;
  bool have_union = buildUnion(raw, norms);

  // apply each accepted change, then store the batch atomically
  int touched[kDeviceCount];
  int touched_count = 0;
  for (const Change& change : changes) {
    int index = change.index - 1;
    // clear the slot and any selection
    if (change.clear) {
      bool was_selected = selections_->device() == twoDigit(change.index);
      devices_[index] = DeviceRecord();
      if (was_selected) {
        selections_->clearDevice("device-table clear");
        notifications_->emit("registry.device_selection_cleared");
      }
      RegistryFieldResult result;
      result.index = change.index;
      result.field = "source";
      result.value = "";
      applied.push_back(result);
      touched[touched_count++] = index;
      continue;
    }

    // stamp last seen from the online union
    if (change.has_source) {
      bool same = devices_[index].used() &&
                  String(devices_[index].source) == change.source;
      copyTo(devices_[index].source, sizeof(devices_[index].source),
             change.source);
      if (!same) {
        String norm = normalizeDeviceName(change.source);
        bool online =
            have_union &&
            std::find(norms.begin(), norms.end(), norm) != norms.end();
        if (online) {
          devices_[index].last_seen_day = 0;
        } else {
          uint32_t today = todayUtcDay();
          devices_[index].last_seen_day = today > 0 ? today : 0;
        }
      }
    }
    // write the alias
    if (change.has_alias) {
      copyTo(devices_[index].alias, sizeof(devices_[index].alias),
             change.alias);
    }
    touched[touched_count++] = index;

    // report the applied fields
    if (change.has_source) {
      RegistryFieldResult result;
      result.index = change.index;
      result.field = "source";
      result.value = change.source;
      applied.push_back(result);
    }
    if (change.has_alias) {
      RegistryFieldResult result;
      result.index = change.index;
      result.field = "alias";
      result.value = change.alias;
      applied.push_back(result);
    }
  }

  if (!persistDevices(touched, touched_count)) {
    error = "failed to persist the device table";
    return false;
  }
  healDeviceSelection("put devices");
  log_->info("REG", "devices written, %d entries now", deviceCount());
  return true;
}

// reject an out of range or empty slot
bool Registries::removeDevice(int device, bool& ok, String& message) {
  StateGuard guard(__FILE__, __LINE__);
  ok = false;
  if (device < 1 || device > kDeviceCount) {
    message = "invalid device";
    notifications_->emit("device.invalid", device);
    return false;
  }
  if (!devices_[device - 1].used()) {
    message = "device already empty";
    notifications_->emit("device.already_empty", device);
    return false;
  }
  // clear the slot and any selection
  String name = devices_[device - 1].source;
  bool selected = selections_->device() == twoDigit(device);
  const DeviceRecord previous = devices_[device - 1];
  devices_[device - 1] = DeviceRecord();
  if (!saveDevice(device - 1)) {
    devices_[device - 1] = previous;
    message = "device storage write failed";
    return false;
  }
  if (selected) {
    selections_->clearDevice("remove device");
    notifications_->emit("registry.device_selection_cleared");
  }
  healDeviceSelection("remove device");
  ok = true;
  message = "device removed";
  notifications_->emit("device.removed", device, name.c_str());
  log_->info("REG", "removed device %02d, %d remain", device, deviceCount());
  return true;
}

// pull the current source list
bool Registries::buildUnion(std::vector<String>& raw,
                            std::vector<String>& norms) const {
  raw.clear();
  norms.clear();
  if (provider_ == nullptr || !provider_->available()) {
    return false;
  }
  std::vector<String> sources;
  provider_->sources(sources);
  std::vector<std::pair<String, String>> unique;
  // drop blank and duplicate names
  for (const String& source : sources) {
    String trimmed = trimCopy(source);
    if (isBlank(trimmed)) {
      continue;
    }
    String norm = normalizeDeviceName(trimmed);
    if (norm.length() == 0) {
      continue;
    }
    bool seen = false;
    for (const auto& entry : unique) {
      if (entry.second == norm) {
        seen = true;
        break;
      }
    }
    if (!seen) {
      unique.emplace_back(trimmed, norm);
    }
  }
  // sort the survivors
  std::sort(unique.begin(), unique.end(),
            [](const std::pair<String, String>& a,
               const std::pair<String, String>& b) {
              return a.first < b.first;
            });
  for (const auto& entry : unique) {
    raw.push_back(entry.first);
    norms.push_back(entry.second);
  }
  return true;
}

// look for an existing normalized source
bool Registries::normalizedRegistered(const String& norm) const {
  for (int i = 0; i < kDeviceCount; ++i) {
    if (devices_[i].used() && normalizeDeviceName(devices_[i].source) == norm) {
      return true;
    }
  }
  return false;
}

// reset the attempt state and results
bool Registries::refreshDevices(bool force, int& added,
                                std::vector<String>& unmapped, String& status) {
  StateGuard guard(__FILE__, __LINE__);
  added = 0;
  unmapped.clear();
  status = "";
  last_refresh_ms_ = millis();
  refresh_attempted_ = true;

  // suspend without a player
  if (provider_ == nullptr || !provider_->available()) {
    status = "suspended: no player available";
    log_->debug("REG", "device refresh skipped: no player available");
    return false;
  }

  // gather the current sources
  std::vector<String> raw;
  std::vector<String> norms;
  buildUnion(raw, norms);
  // compare online state against the form nvs will actually hold
  for (size_t i = 0; i < raw.size(); ++i) {
    norms[i] = normalizeDeviceName(fitDeviceName(raw[i]));
  }

  // collect sources that have no slot, keyed by the normalized stored form
  std::vector<String> new_names;
  std::vector<String> new_norms;
  for (size_t i = 0; i < raw.size(); ++i) {
    String stored = fitDeviceName(raw[i]);
    if (stored.length() < raw[i].length()) {
      log_->warn("REG", "device name truncated to 128 bytes: '%s'",
                 raw[i].c_str());
    }
    // dedupe and register on what nvs will actually hold
    const String norm = norms[i];
    if (norm.length() == 0) {
      continue;
    }
    if (normalizedRegistered(norm)) {
      continue;
    }
    if (std::find(new_norms.begin(), new_norms.end(), norm) != new_norms.end()) {
      continue;
    }
    new_names.push_back(stored);
    new_norms.push_back(norm);
  }

  // fill empty slots or report unmapped names
  for (const String& name : new_names) {
    int free = lowestFreeDevice();
    if (free < 0) {
      unmapped.push_back(name);
      continue;
    }
    copyTo(devices_[free - 1].source, sizeof(devices_[free - 1].source), name);
    devices_[free - 1].last_seen_day = 0;
    saveDevice(free - 1);
    ++added;
    log_->info("REG", "device %02d registered as '%s'", free, name.c_str());
  }

  // update last seen for every slot
  uint32_t today = todayUtcDay();
  for (int i = 0; i < kDeviceCount; ++i) {
    if (!devices_[i].used()) {
      continue;
    }
    String norm = normalizeDeviceName(devices_[i].source);
    bool online = std::find(norms.begin(), norms.end(), norm) != norms.end();
    if (online) {
      if (devices_[i].last_seen_day != 0) {
        devices_[i].last_seen_day = 0;
        saveDevice(i);
      }
    } else if (devices_[i].last_seen_day == 0 && today > 0) {
      devices_[i].last_seen_day = today;
      saveDevice(i);
    }
  }

  // report names that did not fit
  if (!unmapped.empty()) {
    String list;
    for (const String& name : unmapped) {
      if (list.length() > 0) {
        list += ", ";
      }
      list += name;
    }
    notifications_->emit("registry.device_full", list.c_str());
  }

  // a new device may be the only selectable target
  if (added > 0) {
    healDeviceSelection("refresh");
  }
  // record the successful refresh
  status = "refreshed";
  Counters.inc("refreshes");
  log_->info("REG", "device refresh: %d added, %d unmapped, %d registered",
             added, static_cast<int>(unmapped.size()), deviceCount());
  return true;
}

// suspend without a player or clock
bool Registries::pruneDevices(bool force, int& pruned, String& status) {
  StateGuard guard(__FILE__, __LINE__);
  pruned = 0;
  status = "";
  if (provider_ == nullptr || !provider_->available()) {
    status = "suspended: no player available";
    log_->info("REG", "device prune suspended: no player available");
    return false;
  }
  if (!timeValid()) {
    status = "suspended: time not synced";
    log_->info("REG", "device prune suspended: clock not synced");
    return false;
  }

  // gather the current sources
  std::vector<String> raw;
  std::vector<String> norms;
  buildUnion(raw, norms);
  // compare online state against the form nvs will actually hold
  for (size_t i = 0; i < raw.size(); ++i) {
    norms[i] = normalizeDeviceName(fitDeviceName(raw[i]));
  }
  uint32_t today = todayUtcDay();

  // keep online slots fresh and expire stale ones
  for (int i = 0; i < kDeviceCount; ++i) {
    if (!devices_[i].used()) {
      continue;
    }
    String norm = normalizeDeviceName(devices_[i].source);
    bool online = std::find(norms.begin(), norms.end(), norm) != norms.end();
    if (online) {
      if (devices_[i].last_seen_day != 0) {
        devices_[i].last_seen_day = 0;
        saveDevice(i);
      }
      continue;
    }
    if (devices_[i].last_seen_day == 0) {
      devices_[i].last_seen_day = today;
      saveDevice(i);
      continue;
    }
    // drop slots past the retention window
    if (today >= devices_[i].last_seen_day &&
        today - devices_[i].last_seen_day >= kRetentionDays) {
      String name = devices_[i].source;
      devices_[i] = DeviceRecord();
      saveDevice(i);
      ++pruned;
      notifications_->emit("registry.device_pruned", i + 1, name.c_str(),
                           static_cast<unsigned long>(kRetentionDays));
      if (selections_->device() == twoDigit(i + 1)) {
        selections_->clearDevice("prune");
        notifications_->emit("registry.device_selection_cleared");
      }
    }
  }

  // a prune can empty the selected device
  healDeviceSelection("prune");
  // record the prune run
  last_prune_day_ = today;
  status = "pruned";
  Counters.inc("prunes");
  log_->info("REG", "device prune: %d removed, %d registered", pruned,
             deviceCount());
  return true;
}

// run the scheduled refresh and prune work
void Registries::loop() {
  StateGuard guard(__FILE__, __LINE__);
  uint32_t now = millis();

  
  
  // run one prune after boot once the clock is valid
  if (!boot_prune_done_ && timeValid()) {
    boot_prune_done_ = true;
    int pruned = 0;
    String status;
    pruneDevices(false, pruned, status);
  }

  // refresh on schedule when a player is available
  bool available = anyPlayerAvailable();
  if (!refresh_attempted_ || now - last_refresh_ms_ >= kRefreshMs) {
    if (available && timeValid()) {
      int added = 0;
      std::vector<String> unmapped;
      String status;
      refreshDevices(false, added, unmapped, status);
    } else {
      last_refresh_ms_ = now;
      refresh_attempted_ = true;
      if (!available) {
        log_->debug("REG", "device refresh skipped: no player available");
      }
    }
  }

  
  
  
  
  // run the daily prune at the set hour
  if (timeValid()) {
    time_t now_t = time(nullptr);
    struct tm tmv;
    gmtime_r(&now_t, &tmv);
    uint32_t today = todayUtcDay();
    const bool at_prune_hour = force_prune_hour_ || tmv.tm_hour == 3;
    if (at_prune_hour && last_prune_attempt_day_ != today &&
        static_cast<int32_t>(now - prune_retry_at_ms_) >= 0) {
      // a suspended prune must not consume the day; retry every minute
      ++prune_attempts_;
      int pruned = 0;
      String status;
      if (pruneDevices(false, pruned, status)) {
        last_prune_attempt_day_ = today;
      } else {
        prune_retry_at_ms_ = now + 60000;
      }
    }
  }
}

// reject invalid or empty slots
bool Registries::ageDevice(int device, uint32_t days, String& message) {
  StateGuard guard(__FILE__, __LINE__);
  if (device < 1 || device > kDeviceCount) {
    message = "invalid device";
    return false;
  }
  if (!devices_[device - 1].used()) {
    message = "device already empty";
    return false;
  }
  // backdate the slot
  uint32_t today = todayUtcDay();
  if (today == 0) {
    message = "clock not synced";
    return false;
  }
  devices_[device - 1].last_seen_day = today > days ? today - days : 1;
  saveDevice(device - 1);
  message = "aged";
  log_->info("REG", "device %02d aged to last-seen day %lu (%lu days)",
             device, static_cast<unsigned long>(devices_[device - 1].last_seen_day),
             static_cast<unsigned long>(days));
  return true;
}

// build the full user table json
String Registries::usersTableJson() const {
  StateGuard guard(__FILE__, __LINE__);
  String out;
  out.reserve(kUserCount * 160 + 24);
  out += "{\"users\":{";
  for (int i = 0; i < kUserCount; ++i) {
    if (i != 0) {
      out += ',';
    }
    out += "\"";
    out += twoDigit(i + 1);
    out += "\":{\"account\":\"";
    appendEscaped(out, users_[i].account);
    out += "\",\"label\":\"";
    appendEscaped(out, users_[i].label);
    out += "\"}";
  }
  out += "}}";
  return out;
}

// build the filled user summary json
String Registries::usersSummaryJson() const {
  StateGuard guard(__FILE__, __LINE__);
  String out;
  out.reserve(64 + userCount() * 120);
  out += "{\"count\":";
  out += String(userCount());
  out += ",\"entries\":[";
  bool first = true;
  for (int i = 0; i < kUserCount; ++i) {
    if (!users_[i].used()) {
      continue;
    }
    if (!first) {
      out += ',';
    }
    first = false;
    out += "{\"slot\":\"";
    out += twoDigit(i + 1);
    out += "\",\"account\":\"";
    appendEscaped(out, users_[i].account);
    out += "\",\"label\":\"";
    appendEscaped(out, users_[i].label);
    out += "\"}";
  }
  out += "]}";
  return out;
}

// build the full device table json
String Registries::devicesTableJson() const {
  StateGuard guard(__FILE__, __LINE__);
  String out;
  out.reserve(kDeviceCount * 200 + 24);
  out += "{\"devices\":{";
  for (int i = 0; i < kDeviceCount; ++i) {
    if (i != 0) {
      out += ',';
    }
    out += "\"";
    out += twoDigit(i + 1);
    out += "\":{\"source\":\"";
    appendEscaped(out, devices_[i].source);
    out += "\",\"alias\":\"";
    appendEscaped(out, devices_[i].alias);
    out += "\",\"name\":\"";
    appendEscaped(out, devices_[i].displayName());
    out += "\",\"last_seen_day\":";
    out += static_cast<unsigned long>(devices_[i].last_seen_day);
    out += ",\"online\":";
    out += (devices_[i].used() && devices_[i].last_seen_day == 0) ? "true"
                                                                  : "false";
    out += "}";
  }
  out += "}}";
  return out;
}

// count online devices and build the summary json
String Registries::devicesSummaryJson() const {
  StateGuard guard(__FILE__, __LINE__);
  int online = 0;
  for (int i = 0; i < kDeviceCount; ++i) {
    if (devices_[i].used() && devices_[i].last_seen_day == 0) {
      ++online;
    }
  }
  String out;
  out.reserve(128 + deviceCount() * 180);
  out += "{\"count\":";
  out += String(deviceCount());
  out += ",\"online\":";
  out += String(online);
  out += ",\"offline\":";
  out += String(deviceCount() - online);
  out += ",\"entries\":[";
  // list the filled slots
  bool first = true;
  for (int i = 0; i < kDeviceCount; ++i) {
    if (!devices_[i].used()) {
      continue;
    }
    if (!first) {
      out += ',';
    }
    first = false;
    out += "{\"slot\":\"";
    out += twoDigit(i + 1);
    out += "\",\"source\":\"";
    appendEscaped(out, devices_[i].source);
    out += "\",\"alias\":\"";
    appendEscaped(out, devices_[i].alias);
    out += "\",\"name\":\"";
    appendEscaped(out, devices_[i].displayName());
    out += "\",\"last_seen_day\":";
    out += static_cast<unsigned long>(devices_[i].last_seen_day);
    out += ",\"online\":";
    out += devices_[i].last_seen_day == 0 ? "true" : "false";
    out += "}";
  }
  out += "]}";
  return out;
}

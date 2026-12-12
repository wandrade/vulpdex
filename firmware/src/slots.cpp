#include "slots.h"

#include <stdio.h>
#include <string.h>

#include <algorithm>

#include "counter_store.h"
#include "log.h"
#include "nvs_guard.h"
#include "state_lock.h"
#include "notification.h"

namespace {




constexpr uint32_t kSlotBlobMagic = 0x4A534C54UL;
constexpr uint8_t kSlotBlobVersion = 2;
constexpr uint8_t kSlotBlobVersionLegacy = 1;

// uid size constants
constexpr int kUidMaxBytes = 10;
constexpr uint8_t kUidInvalidLen = 0xFF;

// checks the blob layout
static_assert(sizeof(SlotBlobV1) == 391, "legacy slot blob layout changed");
static_assert(sizeof(SlotBlobV2) == 136, "slot blob layout changed");

void slotBlobKey(int index, char* out, size_t cap) {
  snprintf(out, cap, "b%02d", index + 1);
}

constexpr uint32_t kSlotJournalMagic = 0x4A534A31UL;
constexpr uint8_t kSlotJournalVersion = 1;

// journal commit record
struct __attribute__((packed)) SlotJournal {
  uint32_t magic;
  uint8_t version;
  uint8_t count;
  uint8_t indices[SlotStore::kCount];
};

// journal key layout
void slotJournalKey(int index, char* out, size_t cap) {
  snprintf(out, cap, "j%02d", index + 1);
}

constexpr const char* kSlotJournalKey = "jm";

// copies a bounded c string
void copyCString(char* dst, size_t cap, const char* src, size_t src_cap) {
  if (cap == 0) {
    return;
  }
  size_t n = 0;
  while (n + 1 < cap && n < src_cap && src[n] != '\0') {
    dst[n] = src[n];
    ++n;
  }
  dst[n] = '\0';
}

int hexValue(char c) {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return c - 'a' + 10;
  }
  if (c >= 'A' && c <= 'F') {
    return c - 'A' + 10;
  }
  return -1;
}

// parses a uid string
void parseUidText(const char* text, UidIndex& out) {
  out.len = 0;
  memset(out.bytes, 0, sizeof(out.bytes));
  if (text == nullptr || text[0] == '\0') {
    return;
  }
  uint8_t bytes[kUidMaxBytes];
  int count = 0;
  int high = -1;
  for (const char* p = text; *p != '\0'; ++p) {
    const char c = *p;
    if (c == ':' || c == '-' || c == '.' || c == ' ' || c == '\t') {
      continue;
    }
    const int value = hexValue(c);
    if (value < 0) {
      out.len = kUidInvalidLen;
      return;
    }
    if (high < 0) {
      high = value;
      continue;
    }
    if (count >= kUidMaxBytes) {
      out.len = kUidInvalidLen;
      return;
    }
    bytes[count++] = static_cast<uint8_t>((high << 4) | value);
    high = -1;
  }
  if (high >= 0 || count == 0) {
    out.len = kUidInvalidLen;
    return;
  }
  memcpy(out.bytes, bytes, static_cast<size_t>(count));
  out.len = static_cast<uint8_t>(count);
}

bool uidIndexEquals(const UidIndex& a, const UidIndex& b) {
  if (a.len == 0 || a.len > kUidMaxBytes || a.len != b.len) {
    return false;
  }
  return memcmp(a.bytes, b.bytes, a.len) == 0;
}

void formatUidText(const UidIndex& uid, char* out, size_t cap) {
  if (cap == 0) {
    return;
  }
  if (uid.len == 0 || uid.len > kUidMaxBytes) {
    out[0] = '\0';
    return;
  }
  size_t pos = 0;
  for (uint8_t i = 0; i < uid.len; ++i) {
    const int wrote = snprintf(out + pos, cap - pos, i == 0 ? "%02X" : ":%02X",
                               uid.bytes[i]);
    if (wrote < 0) {
      out[0] = '\0';
      return;
    }
    pos += static_cast<size_t>(wrote);
    if (pos >= cap) {
      out[cap - 1] = '\0';
      return;
    }
  }
}

void uidFromBlob(const SlotBlobV2& blob, UidIndex& uid) {
  uid.len = blob.uid_len;
  memset(uid.bytes, 0, sizeof(uid.bytes));
  if (uid.len <= kUidMaxBytes) {
    memcpy(uid.bytes, blob.uid, uid.len);
  }
}

void recordFromBlob(const SlotBlobV2& blob, SlotRecord& record) {
  record = SlotRecord();
  UidIndex uid;
  uidFromBlob(blob, uid);
  formatUidText(uid, record.rfid, sizeof(record.rfid));
  copyCString(record.name, sizeof(record.name), blob.name, sizeof(blob.name));
  copyCString(record.playlist, sizeof(record.playlist), blob.playlist,
              sizeof(blob.playlist));
}

// builds the on-flash record
void fillSlotBlob(const SlotRecord& record, SlotBlobV2& blob,
                  const UidIndex* uid_fallback) {
  memset(&blob, 0, sizeof(blob));
  blob.magic = kSlotBlobMagic;
  blob.version = kSlotBlobVersion;
  UidIndex uid;
  parseUidText(record.rfid, uid);
  if (record.rfid[0] == '\0' && uid_fallback != nullptr &&
      uid_fallback->len == kUidInvalidLen) {
    uid = *uid_fallback;
  }
  if (uid.len == kUidInvalidLen) {
    blob.uid_len = kUidInvalidLen;
  } else if (uid.len <= kUidMaxBytes) {
    blob.uid_len = uid.len;
    memcpy(blob.uid, uid.bytes, uid.len);
  } else {
    blob.uid_len = kUidInvalidLen;
  }
  copyCString(blob.name, sizeof(blob.name), record.name, sizeof(record.name));
  copyCString(blob.playlist, sizeof(blob.playlist), record.playlist,
              sizeof(record.playlist));
}

bool blobEmpty(const SlotBlobV2& blob) {
  return blob.uid_len == 0 && blob.name[0] == '\0' && blob.playlist[0] == '\0';
}

// converts a legacy blob
void convertLegacyBlob(const SlotBlobV1& legacy, SlotBlobV2& blob,
                       UidIndex& uid, bool& uid_failed) {
  memset(&blob, 0, sizeof(blob));
  blob.magic = kSlotBlobMagic;
  blob.version = kSlotBlobVersion;
  parseUidText(legacy.rfid, uid);
  uid_failed = uid.len == kUidInvalidLen;
  if (uid.len == kUidInvalidLen) {
    blob.uid_len = kUidInvalidLen;
  } else if (uid.len <= kUidMaxBytes) {
    blob.uid_len = uid.len;
    memcpy(blob.uid, uid.bytes, uid.len);
  } else {
    blob.uid_len = kUidInvalidLen;
  }
  copyCString(blob.name, sizeof(blob.name), legacy.name, sizeof(legacy.name));
  copyCString(blob.playlist, sizeof(blob.playlist), legacy.playlist,
              sizeof(legacy.playlist));
}

bool decodeBlob(const void* raw, size_t len, SlotBlobV2& blob, UidIndex& uid,
                bool& was_legacy, bool* uid_failed = nullptr) {
  was_legacy = false;
  if (uid_failed != nullptr) {
    *uid_failed = false;
  }
  if (raw == nullptr) {
    return false;
  }
  if (len == sizeof(SlotBlobV2)) {
    const SlotBlobV2* candidate = static_cast<const SlotBlobV2*>(raw);
    if (candidate->magic != kSlotBlobMagic ||
        candidate->version != kSlotBlobVersion) {
      return false;
    }
    if (candidate->uid_len > kUidMaxBytes &&
        candidate->uid_len != kUidInvalidLen) {
      return false;
    }
    memcpy(&blob, candidate, sizeof(blob));
    uidFromBlob(blob, uid);
    return true;
  }
  if (len == sizeof(SlotBlobV1)) {
    const SlotBlobV1* candidate = static_cast<const SlotBlobV1*>(raw);
    if (candidate->magic != kSlotBlobMagic ||
        candidate->version != kSlotBlobVersionLegacy) {
      return false;
    }
    bool failed = false;
    convertLegacyBlob(*candidate, blob, uid, failed);
    was_legacy = true;
    if (uid_failed != nullptr) {
      *uid_failed = failed;
    }
    return true;
  }
  return false;
}

bool slotRecordEmpty(const SlotRecord& record) {
  return record.rfid[0] == '\0' && record.name[0] == '\0' &&
         record.playlist[0] == '\0';
}

String trimCopy(const String& input) {
  String value = input;
  value.trim();
  return value;
}

void copyTo(char* dst, size_t cap, const String& value) {
  if (cap == 0) {
    return;
  }
  strncpy(dst, value.c_str(), cap - 1);
  dst[cap - 1] = '\0';
}

// parses a slot number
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

const char* fieldName(int field) {
  switch (field) {
    case SlotStore::kRfid:
      return "rfid";
    case SlotStore::kName:
      return "name";
    default:
      return "playlist";
  }
}

bool acceptedType(const String& type) {
  return type == "playlist" || type == "album" || type == "artist" ||
         type == "track" || type == "show" || type == "episode";
}

}

// legacy field key
String SlotStore::fieldKey(int index, int field) const {
  char key[4];
  snprintf(key, sizeof(key), "%c%02d",
           field == kRfid ? 'r' : (field == kName ? 'n' : 'p'), index + 1);
  return String(key);
}

// checks for command values
bool SlotStore::isCommandValue(const String& value) {
  return value == "random" || value == "resume" ||
         value.startsWith("user:") || value.startsWith("device:");
}

// normalizes a playlist reference
bool SlotStore::normalizePlaylist(const String& input, String& canonical,
                                  String& reason) {
  canonical = "";
  reason = "";
  String value = trimCopy(input);
  if (value.length() == 0) {
    return true;
  }
  if (isCommandValue(value)) {
    canonical = value;
    return true;
  }

  String type;
  String ident;
  const String https_prefix = "https://open.spotify.com/";
  const String http_prefix = "http://open.spotify.com/";

  if (value.startsWith(https_prefix) || value.startsWith(http_prefix)) {
    int cut = value.indexOf('?');
    int hash = value.indexOf('#');
    if (cut < 0 || (hash >= 0 && hash < cut)) {
      cut = hash;
    }
    if (cut >= 0) {
      value = value.substring(0, cut);
    }
    while (value.length() > 0 && value[value.length() - 1] == '/') {
      value.remove(value.length() - 1);
    }
    int scheme = value.indexOf("://");
    if (scheme < 0) {
      reason = "invalid Spotify link";
      return false;
    }
    int path_start = value.indexOf('/', scheme + 3);
    if (path_start < 0) {
      reason = "link has no Spotify path";
      return false;
    }
    String path = value.substring(path_start + 1);
    int slash = path.indexOf('/');
    if (slash < 0) {
      reason = "link has no Spotify type and id";
      return false;
    }
    type = path.substring(0, slash);
    ident = path.substring(slash + 1);

    int more = ident.indexOf('/');
    if (more >= 0) {
      type = ident.substring(0, more);
      ident = ident.substring(more + 1);
    }
  } else {
    String rest = value;
    if (rest.startsWith("spotify:")) {
      rest = rest.substring(8);
    }
    int colon = rest.indexOf(':');
    if (colon < 0) {
      type = "playlist";
      ident = rest;
    } else {
      type = rest.substring(0, colon);
      ident = rest.substring(colon + 1);
    }
  }

  int cut = ident.indexOf('?');
  int hash = ident.indexOf('#');
  if (cut < 0 || (hash >= 0 && hash < cut)) {
    cut = hash;
  }
  if (cut >= 0) {
    ident = ident.substring(0, cut);
  }
  if (ident.length() == 0) {
    reason = "Spotify id is empty";
    return false;
  }
  if (type.indexOf('/') >= 0 || ident.indexOf('/') >= 0) {
    reason = "unexpected '/' in Spotify reference";
    return false;
  }
  if (!acceptedType(type)) {
    reason = "unsupported Spotify type";
    return false;
  }
  canonical = type + ":" + ident;
  return true;
}

void SlotStore::begin(LogService& log, NotificationService& notifications) {
  log_ = &log;
  notifications_ = &notifications;
  memset(uid_index_, 0, sizeof(uid_index_));
  used_rfid_count_ = 0;
  cached_[0] = SlotRecord();
  cached_[1] = SlotRecord();
  cached_slot_[0] = -1;
  cached_slot_[1] = -1;
  cached_next_ = 0;
  legacy_fallback_ = false;
  // loads slots after boot
  load();
  canonicaliseAll();
  ready_ = true;


  runRepack();
  log_->info("SLOTS", "slot store ready, %d rfid slots used, boot re-pack done",
             usedRfidCount());
}

void SlotStore::load() {
  nvs_open_ = prefs_.begin("slots", false);
  if (!nvs_open_) {
    NvsGuard::logOpenFailure(*log_, "slots", false);
    log_->warn("SLOTS", "running without slot persistence");
    return;
  }
  // recovers the slot journal
  recoverJournal();
  // loads and migrates slots
  int unparsed = 0;
  for (int i = 0; i < kCount; ++i) {
    char key[4];
    slotBlobKey(i, key, sizeof(key));

    // buffer for either blob version
    SlotBlobV1 raw;
    const size_t raw_len = prefs_.getBytes(key, &raw, sizeof(raw));

    SlotBlobV2 blob;
    UidIndex uid;
    bool was_legacy = false;
    bool uid_failed = false;
    const bool valid =
        decodeBlob(&raw, raw_len, blob, uid, was_legacy, &uid_failed);

    if (valid) {
      if (was_legacy) {
        const size_t written = prefs_.putBytes(key, &blob, sizeof(blob));
        if (written == sizeof(blob)) {
          log_->info("SLOTS", "slot %02d migrated to binary uid record", i + 1);
        } else {
          NvsGuard::logWriteFailure(*log_, "slots", key, sizeof(blob), written);
          log_->error("SLOTS", "slot %02d binary migration write failed",
                      i + 1);
        }
      }
      setUidIndex(i, uid);
      if (uid_failed) {
        char uid_text[sizeof(raw.rfid)];
        copyCString(uid_text, sizeof(uid_text), raw.rfid, sizeof(raw.rfid));
        log_->warn("SLOTS",
                   "slot %02d uid '%s' is not hex; slot kept occupied without "
                   "a binary uid",
                   i + 1, uid_text);
        ++unparsed;
      }
      continue;
    }

    if (raw_len > 0) {
      NvsGuard::logCorruptRecord(*log_, "slots", key,
                                 reinterpret_cast<const uint8_t*>(&raw),
                                 raw_len);
      log_->warn("SLOTS",
                 "slot %02d record is not a valid v%u blob (%u bytes); "
                 "falling back to legacy keys",
                 i + 1, static_cast<unsigned>(kSlotBlobVersion),
                 static_cast<unsigned>(raw_len));
    }



    // reads legacy field keys
    String rfid = prefs_.getString(fieldKey(i, kRfid).c_str(), "");
    String name = prefs_.getString(fieldKey(i, kName).c_str(), "");
    String playlist = prefs_.getString(fieldKey(i, kPlaylist).c_str(), "");
    SlotRecord record;
    copyTo(record.rfid, sizeof(record.rfid), rfid);
    copyTo(record.name, sizeof(record.name), name);
    copyTo(record.playlist, sizeof(record.playlist), playlist);

    if (slotRecordEmpty(record)) {
      if (raw_len > 0) {
        prefs_.remove(key);
      }
      continue;
    }

    SlotBlobV2 migrated;
    fillSlotBlob(record, migrated, nullptr);
    UidIndex migrated_uid;
    uidFromBlob(migrated, migrated_uid);
    if (prefs_.putBytes(key, &migrated, sizeof(migrated)) ==
        sizeof(migrated)) {
      prefs_.remove(fieldKey(i, kRfid).c_str());
      prefs_.remove(fieldKey(i, kName).c_str());
      prefs_.remove(fieldKey(i, kPlaylist).c_str());
      log_->info("SLOTS", "slot %02d migrated to atomic record", i + 1);
    } else {
      log_->error("SLOTS", "slot %02d migration write failed", i + 1);
      // keeps the legacy keys
      legacy_fallback_ = true;
    }
    setUidIndex(i, migrated_uid);
    if (migrated_uid.len == kUidInvalidLen) {
      log_->warn("SLOTS",
                 "slot %02d uid '%s' is not hex; slot kept occupied without a "
                 "binary uid",
                 i + 1, record.rfid);
      ++unparsed;
    }
  }
  if (unparsed > 0) {
    log_->warn("SLOTS", "%d slot uid(s) could not be parsed to binary",
               unparsed);
  }
}

bool SlotStore::readSlotBlob(int index, SlotBlobV2& blob, UidIndex& uid) const {
  if (!nvs_open_ || index < 0 || index >= kCount) {
    return false;
  }
  char key[4];
  slotBlobKey(index, key, sizeof(key));
  SlotBlobV1 raw;
  const size_t raw_len = prefs_.getBytes(key, &raw, sizeof(raw));
  bool was_legacy = false;
  if (decodeBlob(&raw, raw_len, blob, uid, was_legacy, nullptr)) {
    return true;
  }

  // reads legacy field keys
  if (!legacy_fallback_) {
    return false;
  }
  String rfid = prefs_.getString(fieldKey(index, kRfid).c_str(), "");
  String name = prefs_.getString(fieldKey(index, kName).c_str(), "");
  String playlist = prefs_.getString(fieldKey(index, kPlaylist).c_str(), "");
  SlotRecord record;
  copyTo(record.rfid, sizeof(record.rfid), rfid);
  copyTo(record.name, sizeof(record.name), name);
  copyTo(record.playlist, sizeof(record.playlist), playlist);
  if (slotRecordEmpty(record)) {
    return false;
  }
  fillSlotBlob(record, blob, nullptr);
  uidFromBlob(blob, uid);
  return true;
}

bool SlotStore::readRecord(int index, SlotRecord& out) const {
  out = SlotRecord();
  SlotBlobV2 blob;
  UidIndex uid;
  if (!readSlotBlob(index, blob, uid)) {
    return false;
  }
  recordFromBlob(blob, out);
  return true;
}

bool SlotStore::readStagedBlob(int index, SlotBlobV2& blob,
                               UidIndex& uid) const {
  if (!nvs_open_ || index < 0 || index >= kCount) {
    return false;
  }
  char key[4];
  slotJournalKey(index, key, sizeof(key));
  SlotBlobV1 raw;
  const size_t raw_len = prefs_.getBytes(key, &raw, sizeof(raw));
  bool was_legacy = false;
  return decodeBlob(&raw, raw_len, blob, uid, was_legacy, nullptr);
}

// writes a blob and updates indexes
bool SlotStore::applyBlobToPrimary(int index, const SlotBlobV2& blob,
                                   const UidIndex& uid, bool guarded) {
  if (!nvs_open_) {
    return false;
  }
  char key[4];
  slotBlobKey(index, key, sizeof(key));
  if (blobEmpty(blob)) {
    prefs_.remove(key);
  } else {
    if (guarded && !NvsGuard::allowWrite(*log_, "slots", key)) {
      return false;
    }
    const size_t written = prefs_.putBytes(key, &blob, sizeof(blob));
    if (written != sizeof(blob)) {
      NvsGuard::logWriteFailure(*log_, "slots", key, sizeof(blob), written);
      return false;
    }
  }
  setUidIndex(index, uid);
  invalidateCache(index);
  return true;
}

bool SlotStore::persistPrimary(int index, const SlotRecord& record,
                               const UidIndex* uid_fallback) {
  if (!nvs_open_) {
    return false;
  }
  warnUidParse(index, record);
  SlotBlobV2 blob;
  fillSlotBlob(record, blob, uid_fallback);
  UidIndex uid;
  uidFromBlob(blob, uid);
  return applyBlobToPrimary(index, blob, uid, true);
}

bool SlotStore::persistField(int index, int field) {
  (void)field;
  ++revision_;
  if (!nvs_open_) {
    return false;
  }
  SlotRecord record;
  if (!readRecord(index, record)) {
    return false;
  }
  if (!persistPrimary(index, record, &uid_index_[index])) {
    log_->error("SLOTS", "failed writing atomic record for slot %02d",
                index + 1);
    return false;
  }
  return true;
}

bool SlotStore::persistSlot(int index) {
  return persistField(index, kRfid);
}

bool SlotStore::stageRecord(int index, const SlotRecord& record,
                            const UidIndex* uid_fallback) {
  if (!nvs_open_ || index < 0 || index >= kCount) {
    return false;
  }
  warnUidParse(index, record);
  SlotBlobV2 blob;
  fillSlotBlob(record, blob, uid_fallback);
  char key[4];
  slotJournalKey(index, key, sizeof(key));
  if (!NvsGuard::allowWrite(*log_, "slots", key)) {
    return false;
  }
  const size_t staged = prefs_.putBytes(key, &blob, sizeof(blob));
  if (staged != sizeof(blob)) {
    NvsGuard::logWriteFailure(*log_, "slots", key, sizeof(blob), staged);
    log_->error("SLOTS", "slot journal stage failed for slot %02d", index + 1);
    return false;
  }
  return true;
}

void SlotStore::clearJournal() {
  if (!nvs_open_) {
    return;
  }
  prefs_.remove(kSlotJournalKey);
  for (int i = 0; i < kCount; ++i) {
    char key[4];
    slotJournalKey(i, key, sizeof(key));
    prefs_.remove(key);
  }
}

// recovers the slot journal
bool SlotStore::recoverJournal() {
  if (!nvs_open_) {
    return false;
  }
  SlotJournal journal;
  size_t len = prefs_.getBytes(kSlotJournalKey, &journal, sizeof(journal));
  const bool valid = len == sizeof(journal) &&
                     journal.magic == kSlotJournalMagic &&
                     journal.version == kSlotJournalVersion &&
                     journal.count <= kCount;
  if (!valid) {
    if (len > 0) {
      NvsGuard::logCorruptRecord(*log_, "slots", kSlotJournalKey,
                                 reinterpret_cast<const uint8_t*>(&journal),
                                 len);
      prefs_.remove(kSlotJournalKey);
    }
    // clears staged copies
    for (int i = 0; i < kCount; ++i) {
      char key[4];
      slotJournalKey(i, key, sizeof(key));
      prefs_.remove(key);
    }
    return true;
  }
  bool ok = true;
  for (int i = 0; i < journal.count; ++i) {
    const int index = journal.indices[i];
    if (index >= kCount) {
      continue;
    }
    SlotBlobV2 blob;
    UidIndex uid;
    if (!readStagedBlob(index, blob, uid)) {
      ok = false;
      continue;
    }
    // applies without guards
    if (!applyBlobToPrimary(index, blob, uid, false)) {
      ok = false;
    }
  }
  if (ok) {
    clearJournal();
    log_->info("SLOTS", "slot journal recovered after a power cut");
  } else {
    log_->error("SLOTS", "slot journal recovery incomplete; retrying at boot");
  }
  return ok;
}

// injects a test journal
bool SlotStore::debugInjectTornJournal(bool complete) {
  if (!nvs_open_) {
    return false;
  }
  const int indices[2] = {0, 1};
  if (complete) {
    for (int i = 0; i < 2; ++i) {
      char key[4];
      slotJournalKey(indices[i], key, sizeof(key));
      SlotRecord record;
      readRecord(indices[i], record);
      SlotBlobV2 blob;
      fillSlotBlob(record, blob, &uid_index_[indices[i]]);
      if (prefs_.putBytes(key, &blob, sizeof(blob)) != sizeof(blob)) {
        return false;
      }
    }
  } else {
    // drops the staged copies
    for (int i = 0; i < 2; ++i) {
      char key[4];
      slotJournalKey(indices[i], key, sizeof(key));
      prefs_.remove(key);
    }
  }
  SlotJournal journal;
  memset(&journal, 0, sizeof(journal));
  journal.magic = kSlotJournalMagic;
  journal.version = kSlotJournalVersion;
  journal.count = 2;
  journal.indices[0] = 0;
  journal.indices[1] = 1;
  const size_t written =
      prefs_.putBytes(kSlotJournalKey, &journal, sizeof(journal));
  log_->warn("SLOTS", "fault test: %s journal injected (%u bytes)",
             complete ? "complete" : "torn",
             static_cast<unsigned>(written));
  return written == sizeof(journal);
}

void SlotStore::debugClearJournal() { clearJournal(); }

bool SlotStore::debugCorruptRecord(int index) {
  if (!nvs_open_ || index < 0 || index >= kCount) {
    return false;
  }
  char key[4];
  slotBlobKey(index, key, sizeof(key));
  const uint8_t junk[8] = {0xDE, 0xAD, 0xBE, 0xEF, 0x00, 0x11, 0x22, 0x33};
  const size_t written = prefs_.putBytes(key, junk, sizeof(junk));
  invalidateCache(index);
  log_->warn("SLOTS", "fault test: corrupt record injected in slot %02d (%u bytes)",
             index + 1, static_cast<unsigned>(written));
  return written == sizeof(junk);
}

// commits staged slots
bool SlotStore::persistRecords(const int* indices, int count) {
  StateGuard guard(__FILE__, __LINE__);
  ++revision_;
  if (!nvs_open_) {
    return false;
  }
  if (count <= 0) {
    return true;
  }
  int valid[kCount];
  int valid_count = 0;
  for (int i = 0; i < count; ++i) {
    const int index = indices[i];
    if (index < 0 || index >= kCount) {
      continue;
    }
    bool duplicate = false;
    for (int k = 0; k < valid_count; ++k) {
      if (valid[k] == index) {
        duplicate = true;
        break;
      }
    }
    if (!duplicate) {
      valid[valid_count++] = index;
    }
  }
  if (valid_count == 0) {
    return true;
  }
  // writes the commit record
  SlotJournal journal;
  memset(&journal, 0, sizeof(journal));
  journal.magic = kSlotJournalMagic;
  journal.version = kSlotJournalVersion;
  journal.count = static_cast<uint8_t>(valid_count);
  for (int i = 0; i < valid_count; ++i) {
    journal.indices[i] = static_cast<uint8_t>(valid[i]);
  }
  if (!NvsGuard::allowWrite(*log_, "slots", kSlotJournalKey)) {
    clearJournal();
    return false;
  }
  const size_t committed =
      prefs_.putBytes(kSlotJournalKey, &journal, sizeof(journal));
  if (committed != sizeof(journal)) {
    NvsGuard::logWriteFailure(*log_, "slots", kSlotJournalKey, sizeof(journal),
                              committed);
    log_->error("SLOTS", "slot journal commit failed");
    clearJournal();
    return false;
  }
  // applies staged records
  bool ok = true;
  for (int i = 0; i < valid_count; ++i) {
    SlotBlobV2 blob;
    UidIndex uid;
    if (!readStagedBlob(valid[i], blob, uid) ||
        !applyBlobToPrimary(valid[i], blob, uid, true)) {
      ok = false;
    }
  }
  if (ok) {
    clearJournal();
  } else {
    log_->error("SLOTS", "slot journal left pending for boot recovery");
  }
  return ok;
}

void SlotStore::setField(SlotRecord& record, int field,
                         const String& value) const {
  if (field == kRfid) {
    copyTo(record.rfid, sizeof(record.rfid), value);
  } else if (field == kName) {
    copyTo(record.name, sizeof(record.name), value);
  } else {
    copyTo(record.playlist, sizeof(record.playlist), value);
  }
}

void SlotStore::canonicaliseAll() {
  for (int i = 0; i < kCount; ++i) {
    SlotRecord record;
    if (!readRecord(i, record)) {
      continue;
    }
    String raw = record.playlist;
    if (raw.length() == 0) {
      continue;
    }
    String canonical;
    String reason;
    if (!normalizePlaylist(raw, canonical, reason)) {
      log_->warn("SLOTS", "slot %02d has a non-canonical playlist '%s' (%s); kept",
                 i + 1, raw.c_str(), reason.c_str());
      continue;
    }
    if (canonical != raw) {
      setField(record, kPlaylist, canonical);
      ++revision_;
      persistPrimary(i, record, &uid_index_[i]);
      log_->info("SLOTS", "slot %02d playlist rewritten '%s' -> '%s'", i + 1,
                 raw.c_str(), canonical.c_str());
    }
  }
}

// reads a slot
SlotRecord SlotStore::at(int index) const {
  StateGuard guard(__FILE__, __LINE__);
  SlotRecord record;
  if (index < 0 || index >= kCount) {
    return record;
  }
  if (cacheLookup(index, record)) {
    return record;
  }
  SlotBlobV2 blob;
  UidIndex uid;
  if (!readSlotBlob(index, blob, uid)) {
    return record;
  }
  recordFromBlob(blob, record);
  // caches the record
  for (int i = 0; i < 2; ++i) {
    if (cached_slot_[i] < 0) {
      cached_slot_[i] = index;
      cached_[i] = record;
      break;
    }
  }
  return record;
}

bool SlotStore::slotEmpty(int index) const {
  StateGuard guard(__FILE__, __LINE__);
  if (index < 0 || index >= kCount) {
    return true;
  }
  // uses the binary uid index
  if (uid_index_[index].len != 0) {
    return false;
  }
  SlotRecord record;
  if (!readRecord(index, record)) {
    return true;
  }
  return record.name[0] == '\0' && record.playlist[0] == '\0';
}

bool SlotStore::findByUid(const String& uid, int& index) const {
  StateGuard guard(__FILE__, __LINE__);
  index = -1;
  UidIndex probe;
  parseUidText(uid.c_str(), probe);
  if (probe.len == 0 || probe.len > kUidMaxBytes) {
    return false;
  }
  for (int i = 0; i < kCount; ++i) {
    if (!uidIndexEquals(uid_index_[i], probe)) {
      continue;
    }
    index = i;
    // promotes the cached record
    SlotBlobV2 blob;
    UidIndex stored;
    if (readSlotBlob(i, blob, stored)) {
      SlotRecord record;
      recordFromBlob(blob, record);
      cacheStore(i, record);
    }
    return true;
  }
  return false;
}

int SlotStore::freeRfidSlot() const {
  StateGuard guard(__FILE__, __LINE__);
  for (int i = 0; i < kCount; ++i) {
    if (uid_index_[i].len == 0) {
      return i;
    }
  }
  return -1;
}

int SlotStore::usedRfidCount() const {
  StateGuard guard(__FILE__, __LINE__);
  return used_rfid_count_;
}

// holds off repacks
void SlotStore::noteTagRead() {
  StateGuard guard(__FILE__, __LINE__);
  tag_read_until_ = millis() + kTagReadHoldMs;
}

void SlotStore::scheduleRepack() {
  StateGuard guard(__FILE__, __LINE__);
  if (!ready_ || internal_ || packing_) {
    return;
  }
  last_schedule_ms_ = millis();
  repack_due_ = last_schedule_ms_ + kRepackDebounceMs;
}

void SlotStore::warnOnce(int index, int field, const char* what) {
  uint32_t bit = 1u << index;
  uint32_t* mask = field == kRfid ? &warn_rfid_mask_
                   : field == kName ? &warn_name_mask_
                                    : &warn_playlist_mask_;
  if ((*mask & bit) != 0) {
    return;
  }
  *mask |= bit;
  log_->warn("SLOTS", "Dropped incoming write to slot %02d %s: %s", index + 1,
             fieldName(field), what);
}

void SlotStore::warnUidParse(int index, const SlotRecord& record) {
  if (record.rfid[0] == '\0') {
    return;
  }
  UidIndex uid;
  parseUidText(record.rfid, uid);
  if (uid.len == kUidInvalidLen) {
    log_->warn("SLOTS", "slot %02d uid '%s' is not hex; stored unparseable",
               index + 1, record.rfid);
  }
}

// reorders the slot table
void SlotStore::runRepack() {
  StateGuard guard(__FILE__, __LINE__);
  if (packing_) {
    return;
  }
  packing_ = true;

  int music[SlotStore::kCount], empty[SlotStore::kCount],
      users[SlotStore::kCount], devices[SlotStore::kCount],
      randoms[SlotStore::kCount], resumes[SlotStore::kCount];
  int mc = 0, ec = 0, uc = 0, dc = 0, rc = 0, resc = 0;




  for (int i = 0; i < kCount; ++i) {
    const SlotRecord record = at(i);
    String playlist = record.playlist;
    if (playlist == "random") {
      randoms[rc++] = i;
      continue;
    }
    if (playlist == "resume") {
      resumes[resc++] = i;
      continue;
    }
    if (playlist.startsWith("user:")) {
      users[uc++] = i;
      continue;
    }
    if (playlist.startsWith("device:")) {
      devices[dc++] = i;
      continue;
    }
    if (record.rfid[0] == '\0') {
      continue;
    }
    if (playlist.length() == 0) {
      empty[ec++] = i;
    } else {
      music[mc++] = i;
    }
  }

  int target[kCount];
  for (int i = 0; i < kCount; ++i) {
    target[i] = -1;
  }






  auto in_place_asc = [](const int* entries, int count, int start) {
    for (int k = 0; k < count; ++k) {
      if (entries[k] != start + k) {
        return false;
      }
    }
    return true;
  };
  auto in_place_block = [](const int* entries, int count, int high) {
    int low = high - count + 1;
    for (int k = 0; k < count; ++k) {
      if (entries[k] != low + k) {
        return false;
      }
    }
    return true;
  };
  auto assign_ascending = [&target](const int* entries, int count, int start) {
    for (int k = 0; k < count; ++k) {
      target[entries[k]] = start + k;
    }
  };
  auto assign_descending = [&target](const int* entries, int count, int high) {
    int p = high;
    for (int k = 0; k < count; ++k) {
      target[entries[k]] = p--;
    }
  };


  // places music and empty slots
  if (!in_place_asc(music, mc, 0)) {
    assign_ascending(music, mc, 0);
  }
  if (!in_place_asc(empty, ec, mc)) {
    assign_ascending(empty, ec, mc);
  }




  // packs command slots downward
  int high = kCount - 1;
  if (!in_place_block(resumes, resc, high)) {
    assign_descending(resumes, resc, high);
  }
  high -= resc;
  if (!in_place_block(randoms, rc, high)) {
    assign_descending(randoms, rc, high);
  }
  high -= rc;
  if (!in_place_block(devices, dc, high)) {
    assign_descending(devices, dc, high);
  }
  high -= dc;
  if (!in_place_block(users, uc, high)) {
    assign_descending(users, uc, high);
  }
  high -= uc;

  // preserves displaced slots
  int contents[kCount];
  for (int i = 0; i < kCount; ++i) {
    contents[i] = i;
  }
  for (int guard = 0; guard < 128; ++guard) {
    int p = -1;
    for (int i = 0; i < kCount; ++i) {
      if (target[i] >= 0 && target[i] != i) {
        p = i;
        break;
      }
    }
    if (p < 0) {
      break;
    }
    const int t = target[p];
    if (t < 0 || t >= kCount || t == p) {
      target[p] = -1;
      continue;
    }
    const int temp = contents[p];
    contents[p] = contents[t];
    contents[t] = temp;
    const int occupied_target = target[t];
    target[t] = t;
    target[p] = occupied_target;
  }

  int moved[kCount];
  int moved_count = 0;
  for (int i = 0; i < kCount; ++i) {
    if (contents[i] != i) {
      moved[moved_count++] = i;
    }
  }
  const bool any_changed = moved_count > 0;

  // persists moved slots
  if (moved_count > 0) {
    if (!recoverJournal()) {
      log_->error("SLOTS", "re-pack skipped: journal recovery failed");
    } else {
      bool staged = true;
      for (int k = 0; k < moved_count; ++k) {
        const int destination = moved[k];
        const int source = contents[destination];
        SlotRecord record;
        if (!readRecord(source, record)) {
          record = SlotRecord();
        }
        if (!stageRecord(destination, record, &uid_index_[source])) {
          staged = false;
          break;
        }
      }
      if (staged) {
        persistRecords(moved, moved_count);
      } else {
        clearJournal();
        log_->error("SLOTS", "re-pack staging failed; journal cleared");
      }
    }
  }
  packing_ = false;
  ++repack_count_;
  Counters.inc("repacks");
  if (any_changed) {
    log_->info("SLOTS", "re-pack pass %lu applied",
               static_cast<unsigned long>(repack_count_));
  } else {
    log_->debug("SLOTS", "re-pack pass %lu, no change",
                static_cast<unsigned long>(repack_count_));
  }
}

void SlotStore::loop() {
  StateGuard guard(__FILE__, __LINE__);
  uint32_t now = millis();
  repairPending();

  if (now - last_repack_check_ < kRepackCheckMs) {
    return;
  }
  last_repack_check_ = now;
  if (repack_due_ != 0 &&
      static_cast<int32_t>(now - repack_due_) >= 0 &&
      static_cast<int32_t>(now - tag_read_until_) >= 0 && !internal_ &&
      !packing_) {
    last_repack_delay_ms_ = now - last_schedule_ms_;
    repack_due_ = 0;
    runRepack();
  }
}

uint32_t SlotStore::tagReadHoldMs() const {
  StateGuard guard(__FILE__, __LINE__);
  uint32_t now = millis();
  if (static_cast<int32_t>(tag_read_until_ - now) <= 0) {
    return 0;
  }
  return tag_read_until_ - now;
}

uint32_t SlotStore::repackDueMs() const {
  StateGuard guard(__FILE__, __LINE__);
  if (repack_due_ == 0) {
    return 0;
  }
  uint32_t now = millis();
  if (static_cast<int32_t>(repack_due_ - now) <= 0) {
    return 0;
  }
  return repack_due_ - now;
}

bool SlotStore::putSlots(const JsonValue* slotsObject,
                         std::vector<SlotFieldResult>& applied,
                         std::vector<SlotFieldResult>& rejected,
                         String& error) {
  StateGuard guard(__FILE__, __LINE__);
  applied.clear();
  rejected.clear();
  error = "";
  if (slotsObject == nullptr || !slotsObject->isObject()) {
    error = "slots must be an object";
    return false;
  }

  struct Change {
    int slot = 0;
    int field = 0;
    String value;
    String canonical;
  };
  std::vector<Change> changes;

  for (const auto& member : slotsObject->members) {
    int slot = 0;
    if (!parseIntKey(member.first, kCount, slot)) {
      error = String("invalid slot key '") + member.first + "'";
      return false;
    }
    const JsonValue* fields = member.second;
    if (fields == nullptr || !fields->isObject()) {
      error = String("slot '") + member.first + "' must be an object";
      return false;
    }
    for (const auto& fieldMember : fields->members) {
      int field = -1;
      if (fieldMember.first == "rfid") {
        field = kRfid;
      } else if (fieldMember.first == "name") {
        field = kName;
      } else if (fieldMember.first == "playlist") {
        field = kPlaylist;
      } else {
        continue;
      }
      if (fieldMember.second == nullptr || !fieldMember.second->isString()) {
        error = String("slot '") + member.first + "' field '" +
                fieldMember.first + "' must be a string";
        return false;
      }
      Change change;
      change.slot = slot;
      change.field = field;
      change.value = fieldMember.second->text;
      changes.push_back(change);
    }
  }

  // validates every change
  bool boot_window = bootWindow();
  for (Change& change : changes) {
    SlotRecord record;
    readRecord(change.slot - 1, record);
    String value = trimCopy(change.value);
    change.canonical = value;

    SlotFieldResult result;
    result.slot = change.slot;
    result.field = change.field;
    result.value = value;

    size_t limit = change.field == kPlaylist ? 255 : 64;
    if (value.length() > static_cast<int>(limit)) {
      result.reason = String(fieldName(change.field)) + " longer than " +
                      String(static_cast<unsigned long>(limit)) + " characters";
      rejected.push_back(result);
      warnOnce(change.slot - 1, change.field, result.reason.c_str());
      continue;
    }

    if (boot_window) {
      result.reason = "boot write window";
      rejected.push_back(result);
      warnOnce(change.slot - 1, change.field, result.reason.c_str());
      continue;
    }

    // checks the stored uid
    if (change.field == kRfid) {
      const UidIndex& existing = uid_index_[change.slot - 1];
      UidIndex proposed;
      parseUidText(value.c_str(), proposed);
      if (value.length() == 0) {
        proposed.len = 0;
      }
      if (existing.len != 0) {
        if (value.length() == 0) {
          // treats empty clear as a no-op
          if (existing.len <= kUidMaxBytes) {
            result.reason = "RFID clear refused";
            rejected.push_back(result);
            warnOnce(change.slot - 1, change.field, result.reason.c_str());
            continue;
          }
        } else {
          const bool same = uidIndexEquals(existing, proposed);
          // repairs an unparseable uid
          const bool repairs = existing.len == kUidInvalidLen &&
                               proposed.len >= 1 &&
                               proposed.len <= kUidMaxBytes;
          if (!same && !repairs) {
            result.reason = "different non-empty RFID refused";
            rejected.push_back(result);
            warnOnce(change.slot - 1, change.field, result.reason.c_str());
            continue;
          }
        }
      }
      change.canonical = value;
      applied.push_back(result);
      continue;
    }

    const char* old = change.field == kName ? record.name : record.playlist;

    // ignores empty values
    if (value.length() == 0) {
      if (old[0] != '\0') {
        result.reason = String("empty over non-empty ") + fieldName(change.field) +
                        " refused";
        rejected.push_back(result);
        warnOnce(change.slot - 1, change.field, result.reason.c_str());
        continue;
      }
      change.canonical = "";
      applied.push_back(result);
      continue;
    }

    if (change.field == kPlaylist) {
      String canonical;
      String reason;
      if (!normalizePlaylist(value, canonical, reason)) {
        result.reason = String("invalid playlist: ") + reason;
        rejected.push_back(result);
        warnOnce(change.slot - 1, change.field, result.reason.c_str());
        continue;
      }
      change.canonical = canonical;
      result.value = canonical;
      applied.push_back(result);
      continue;
    }

    applied.push_back(result);
  }

  // rejects the whole batch
  if (!rejected.empty()) {

    applied.clear();
    return true;
  }

  // rejects duplicate uids
  UidIndex final_uid[kCount];
  for (int i = 0; i < kCount; ++i) {
    final_uid[i] = uid_index_[i];
  }
  for (const Change& change : changes) {
    if (change.field != kRfid) {
      continue;
    }
    UidIndex uid;
    parseUidText(change.canonical.c_str(), uid);
    if (change.canonical.length() == 0) {
      uid.len = 0;
    }
    final_uid[change.slot - 1] = uid;
  }
  for (int i = 0; i < kCount; ++i) {
    if (final_uid[i].len == 0) {
      continue;
    }
    for (int j = i + 1; j < kCount; ++j) {
      if (final_uid[j].len == 0) {
        continue;
      }
      if (uidIndexEquals(final_uid[i], final_uid[j])) {
        SlotFieldResult result;
        result.slot = j + 1;
        result.field = kRfid;
        char uid_text[32];
        formatUidText(final_uid[j], uid_text, sizeof(uid_text));
        result.value = uid_text;
        String other = String(i + 1);
        if (i + 1 < 10) {
          other = String("0") + other;
        }
        result.reason = String("duplicate RFID (also in slot ") + other + ")";
        rejected.push_back(result);
        warnOnce(j, kRfid, result.reason.c_str());
      }
    }
  }
  if (!rejected.empty()) {
    applied.clear();
    return true;
  }

  // recovers the journal first
  if (!recoverJournal()) {
    error = "failed to recover the slot journal";
    return false;
  }

  // stages each touched slot
  bool wrote = false;
  bool touched[kCount];
  for (int i = 0; i < kCount; ++i) {
    touched[i] = false;
  }
  internal_ = true;



  for (int i = 0; i < kCount; ++i) {
    bool slot_touched = false;
    SlotRecord record;
    readRecord(i, record);
    for (const Change& change : changes) {
      if (change.slot - 1 != i) {
        continue;
      }
      bool differs = false;
      if (change.field == kRfid) {
        UidIndex current;
        parseUidText(record.rfid, current);
        if (record.rfid[0] == '\0' &&
            uid_index_[i].len == kUidInvalidLen) {
          current = uid_index_[i];
        }
        UidIndex proposed;
        parseUidText(change.canonical.c_str(), proposed);
        if (change.canonical.length() == 0) {
          proposed.len = 0;
        }
        differs = !uidIndexEquals(current, proposed) &&
                  !(current.len == 0 && proposed.len == 0);
        // falls back to text comparison
        if (current.len == kUidInvalidLen || proposed.len == kUidInvalidLen) {
          differs = String(record.rfid) != change.canonical;
        }
      } else {
        const char* old = change.field == kName ? record.name
                                                : record.playlist;
        differs = String(old) != change.canonical;
      }
      if (!differs) {
        continue;
      }
      setField(record, change.field, change.canonical);
      slot_touched = true;
      wrote = true;
    }
    if (slot_touched) {
      if (!stageRecord(i, record, &uid_index_[i])) {
        internal_ = false;
        clearJournal();
        error = "failed to stage the slot table";
        return false;
      }
      touched[i] = true;
    }
  }
  // persists touched slots
  int touched_indices[kCount];
  int touched_count = 0;
  for (int i = 0; i < kCount; ++i) {
    if (touched[i]) {
      touched_indices[touched_count++] = i;
    }
  }
  internal_ = false;
  if (touched_count > 0 && !persistRecords(touched_indices, touched_count)) {
    error = "failed to persist the slot table";
    return false;
  }
  if (wrote) {
    scheduleRepack();
  }
  return true;
}

bool SlotStore::replaceAll(const std::vector<SlotRecord>& records) {
  StateGuard guard(__FILE__, __LINE__);
  if (records.size() != static_cast<size_t>(kCount)) {
    return false;
  }
  if (nvs_open_ && !recoverJournal()) {
    return false;
  }
  internal_ = true;
  // writes small journaled batches
  constexpr int kBatch = 8;
  int batch[kBatch];
  int batch_count = 0;
  bool stored = true;
  for (int i = 0; i < kCount; ++i) {
    // replaces the slot
    if (!stageRecord(i, records[i], nullptr)) {
      clearJournal();
      stored = false;
      break;
    }
    batch[batch_count++] = i;
    if (batch_count == kBatch || i == kCount - 1) {
      if (!persistRecords(batch, batch_count)) {
        stored = false;
        break;
      }
      batch_count = 0;
    }
  }
  internal_ = false;
  scheduleRepack();
  log_->info("SLOTS", "replaced table from import, %d rfid slots used",
             usedRfidCount());
  return stored;
}

bool SlotStore::removeSlot(int slot, bool& ok, String& message) {
  StateGuard guard(__FILE__, __LINE__);
  ok = false;
  if (slot < 1 || slot > kCount) {
    message = "invalid slot";
    notifications_->emit("slot.invalid", slot);
    return false;
  }
  if (slotEmpty(slot - 1)) {
    message = "slot already empty";
    notifications_->emit("slot.already_empty", slot);
    return false;
  }
  internal_ = true;
  ++revision_;
  // removes the primary key
  const bool stored = persistPrimary(slot - 1, SlotRecord(), nullptr);
  internal_ = false;
  if (!stored) {
    message = "slot storage write failed";
    return false;
  }
  scheduleRepack();
  ok = true;
  message = "slot removed";
  Counters.inc("removes");
  notifications_->emit("slot.removed", slot);
  log_->info("SLOTS", "removed slot %02d", slot);
  return true;
}

// moves or swaps a slot
bool SlotStore::moveSlot(int from, int to, bool& ok, String& message) {
  StateGuard guard(__FILE__, __LINE__);
  ok = false;
  if (from < 1 || from > kCount || to < 1 || to > kCount) {
    message = "invalid move";
    notifications_->emit("slot.move_failed", from, to, message.c_str());
    log_->warn("SLOTS", "ignoring move %d -> %d (invalid slot)", from, to);
    return false;
  }
  if (from == to) {
    message = "source and destination are the same";
    notifications_->emit("slot.move_failed", from, to, message.c_str());
    log_->warn("SLOTS", "ignoring move %d -> %d (same slot)", from, to);
    return false;
  }
  if (slotEmpty(from - 1)) {
    message = "source slot empty";
    notifications_->emit("slot.move_failed", from, to, message.c_str());
    log_->warn("SLOTS", "ignoring move %d -> %d (empty source)", from, to);
    return false;
  }

  internal_ = true;
  if (!recoverJournal()) {
    internal_ = false;
    message = "slot journal recovery failed";
    return false;
  }
  // moves the two records
  SlotRecord source;
  SlotRecord destination;
  readRecord(from - 1, source);
  readRecord(to - 1, destination);
  const UidIndex source_uid = uid_index_[from - 1];
  const UidIndex destination_uid = uid_index_[to - 1];
  const bool occupied = destination_uid.len != 0 || destination.name[0] != '\0' ||
                        destination.playlist[0] != '\0';
  bool staged = stageRecord(to - 1, source, &source_uid);
  if (staged) {
    staged = stageRecord(from - 1, occupied ? destination : SlotRecord(),
                         occupied ? &destination_uid : nullptr);
  }
  if (!staged) {
    clearJournal();
    internal_ = false;
    message = "slot storage write failed";
    return false;
  }
  // commits the pair
  int indices[2] = {from - 1, to - 1};
  const bool stored = persistRecords(indices, 2);
  internal_ = false;
  if (!stored) {
    message = "slot storage write failed";
    return false;
  }
  scheduleRepack();
  ok = true;
  message = occupied ? "swapped" : "moved";
  Counters.inc("moves");
  if (occupied) {
    notifications_->emit("slot.swapped", from, to);
  } else {
    notifications_->emit("slot.moved", from, to);
  }
  log_->info("SLOTS", "move %d -> %d (%s)", from, to, occupied ? "swap" : "move");
  return true;
}

bool SlotStore::addTagToFreeSlot(const String& uid, int& slot) {
  StateGuard guard(__FILE__, __LINE__);
  slot = 0;
  if (uid.length() == 0 || uid.length() > 64) {
    return false;
  }
  int index = freeRfidSlot();
  if (index < 0) {
    return false;
  }
  internal_ = true;
  SlotRecord record;
  readRecord(index, record);
  setField(record, kRfid, uid);
  ++revision_;
  const bool stored = persistPrimary(index, record, nullptr);
  if (!stored) {
    // reports the failed add
    internal_ = false;
    log_->error("SLOTS", "unknown tag %s could not be persisted", uid.c_str());
    return false;
  }
  internal_ = false;
  slot = index + 1;
  scheduleRepack();
  log_->info("SLOTS", "unknown tag %s added to slot %02d", uid.c_str(), slot);
  return true;
}

bool SlotStore::readRfid(int slot, String& out) const {
  StateGuard guard(__FILE__, __LINE__);
  out = "";
  if (slot < 1 || slot > kCount) {
    return false;
  }
  out = at(slot - 1).rfid;
  return true;
}

// scans nvs for a uid
bool SlotStore::findByStoredUid(const String& uid, int& index) {
  StateGuard guard(__FILE__, __LINE__);
  index = -1;
  if (!nvs_open_) {
    return false;
  }
  UidIndex probe;
  parseUidText(uid.c_str(), probe);
  if (probe.len == 0 || probe.len > kUidMaxBytes) {
    return false;
  }
  for (int i = 0; i < kCount; ++i) {
    SlotBlobV2 blob;
    UidIndex stored;
    if (!readSlotBlob(i, blob, stored)) {
      continue;
    }
    if (uidIndexEquals(stored, probe)) {
      index = i;
      return true;
    }
  }
  return false;
}

bool SlotStore::simulateIncomingWrite(int slot, int field, const String& value,
                                      String& reason) {
  StateGuard guard(__FILE__, __LINE__);
  reason = "";
  if (!ready_ || slot < 1 || slot > kCount || field < 0 || field > 2) {
    reason = "slots not ready";
    return false;
  }
  int index = slot - 1;
  SlotRecord record;
  readRecord(index, record);
  const char* old = field == kRfid ? record.rfid
                    : field == kName ? record.name
                                     : record.playlist;
  String trimmed = trimCopy(value);
  size_t limit = field == kPlaylist ? 255 : 64;

  bool refuse = false;
  if (bootWindow()) {
    reason = "boot write window";
    refuse = true;
  } else if (trimmed.length() > static_cast<int>(limit)) {
    reason = String(fieldName(field)) + " too long";
    refuse = true;
  } else if (field == kRfid) {
    const bool occupied = uid_index_[index].len != 0;
    UidIndex proposed;
    parseUidText(trimmed.c_str(), proposed);
    if (trimmed.length() == 0) {
      proposed.len = 0;
    }
    if (occupied && trimmed.length() == 0 &&
        uid_index_[index].len <= kUidMaxBytes) {
      reason = "RFID clear refused";
      refuse = true;
    } else if (occupied && trimmed.length() > 0 &&
               !uidIndexEquals(uid_index_[index], proposed)) {
      // repairs an unparseable uid
      const bool repairs = uid_index_[index].len == kUidInvalidLen &&
                           proposed.len >= 1 && proposed.len <= kUidMaxBytes;
      if (!repairs) {
        reason = "different non-empty RFID refused";
        refuse = true;
      }
    }
  } else if (trimmed.length() == 0) {
    if (old[0] != '\0') {
      reason = String("empty over non-empty ") + fieldName(field) + " refused";
      refuse = true;
    }
  } else if (field == kPlaylist) {
    String canonical;
    String why;
    if (!normalizePlaylist(trimmed, canonical, why)) {
      reason = String("invalid playlist: ") + why;
      refuse = true;
    } else {
      trimmed = canonical;
    }
  }

  // schedules a repair
  if (refuse) {
    warnOnce(index, field, reason.c_str());


    Repair* free_entry = nullptr;
    for (Repair& repair : repairs_) {
      if (repair.active && repair.slot == slot && repair.field == field) {
        repair.due = millis() + kRepairDelayMs;
        free_entry = &repair;
        break;
      }
    }
    if (free_entry == nullptr) {
      for (Repair& repair : repairs_) {
        if (!repair.active) {
          repair.active = true;
          repair.slot = slot;
          repair.field = field;
          repair.due = millis() + kRepairDelayMs;
          free_entry = &repair;
          break;
        }
      }
    }
    return false;
  }

  setField(record, field, trimmed);
  ++revision_;
  if (!persistPrimary(index, record, &uid_index_[index])) {
    reason = "storage write failed";
    return false;
  }
  scheduleRepack();
  return true;
}

// writes without guards
bool SlotStore::setRawField(int slot, int field, const String& value) {
  StateGuard guard(__FILE__, __LINE__);
  if (!ready_ || slot < 1 || slot > kCount || field < 0 || field > 2) {
    return false;
  }
  SlotRecord record;
  readRecord(slot - 1, record);
  setField(record, field, value);
  ++revision_;
  const UidIndex* fallback =
      field == kRfid ? nullptr : &uid_index_[slot - 1];
  if (!persistPrimary(slot - 1, record, fallback)) {
    return false;
  }
  log_->warn("SLOTS", "raw test write slot %02d %s='%s'", slot, fieldName(field),
             value.c_str());
  return true;
}

// restores rejected writes
void SlotStore::repairPending() {
  uint32_t now = millis();
  for (Repair& repair : repairs_) {
    if (!repair.active ||
        static_cast<int32_t>(now - repair.due) < 0) {
      continue;
    }
    repair.active = false;
    SlotRecord record;
    if (!readRecord(repair.slot - 1, record)) {
      log_->warn("SLOTS", "Repaired slot %02d %s skipped: record unreadable",
                 repair.slot, fieldName(repair.field));
      continue;
    }
    const char* good = repair.field == kRfid ? record.rfid
                       : repair.field == kName ? record.name
                                               : record.playlist;
    // rewrites the stored record
    ++revision_;
    persistPrimary(repair.slot - 1, record, &uid_index_[repair.slot - 1]);
    log_->info("SLOTS", "Repaired slot %02d %s from cache '%s'", repair.slot,
               fieldName(repair.field), good);
  }
}

String SlotStore::tableJson() const {
  StateGuard guard(__FILE__, __LINE__);
  String out;
  out.reserve(SlotStore::kCount * 380 + 32);
  out += "{\"slots\":{";
  for (int i = 0; i < kCount; ++i) {
    if (i != 0) {
      out += ',';
    }
    const SlotRecord record = at(i);
    out += "\"";
    if (i + 1 < 10) {
      out += '0';
    }
    out += String(i + 1);
    out += "\":{\"rfid\":\"";
    appendEscaped(out, record.rfid);
    out += "\",\"name\":\"";
    appendEscaped(out, record.name);
    out += "\",\"playlist\":\"";
    appendEscaped(out, record.playlist);
    out += "\"}";
  }
  out += "}}";
  return out;
}

// updates the uid index
void SlotStore::setUidIndex(int index, const UidIndex& uid) {
  const bool was_empty = uid_index_[index].len == 0;
  const bool now_empty = uid.len == 0;
  uid_index_[index] = uid;
  if (was_empty && !now_empty) {
    ++used_rfid_count_;
  } else if (!was_empty && now_empty && used_rfid_count_ > 0) {
    --used_rfid_count_;
  }
}

bool SlotStore::cacheLookup(int index, SlotRecord& out) const {
  for (int i = 0; i < 2; ++i) {
    if (cached_slot_[i] == index) {
      out = cached_[i];
      return true;
    }
  }
  return false;
}

// stores in the reader cache
void SlotStore::cacheStore(int index, const SlotRecord& record) const {
  int entry = -1;
  for (int i = 0; i < 2; ++i) {
    if (cached_slot_[i] == index) {
      entry = i;
      break;
    }
  }
  if (entry < 0) {
    entry = cached_next_;
    cached_next_ = static_cast<uint8_t>((entry + 1) % 2);
  }
  cached_slot_[entry] = index;
  cached_[entry] = record;
}

void SlotStore::invalidateCache(int index) const {
  for (int i = 0; i < 2; ++i) {
    if (cached_slot_[i] == index) {
      cached_slot_[i] = -1;
    }
  }
}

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







// magic and version stamped into every slot blob
constexpr uint32_t kSlotBlobMagic = 0x4A534C54UL;  
constexpr uint8_t kSlotBlobVersion = 1;

// on-flash shape of one slot record
struct __attribute__((packed)) SlotBlob {
  uint32_t magic;
  uint8_t version;
  char rfid[65];
  char name[65];
  char playlist[256];
};

// nvs key for one slot record
void slotBlobKey(int index, char* out, size_t cap) {
  snprintf(out, cap, "b%02d", index + 1);
}

// journal magic, version and keys for atomic multi-slot writes
constexpr uint32_t kSlotJournalMagic = 0x4A534A31UL;
constexpr uint8_t kSlotJournalVersion = 1;

// commit record lists the slots staged before the commit
struct __attribute__((packed)) SlotJournal {
  uint32_t magic;
  uint8_t version;
  uint8_t count;
  uint8_t indices[SlotStore::kCount];
};

// staged copies use j keys, the commit record uses jm
void slotJournalKey(int index, char* out, size_t cap) {
  snprintf(out, cap, "j%02d", index + 1);
}

constexpr const char* kSlotJournalKey = "jm";

// copy a slot record into its blob form
void fillSlotBlob(const SlotRecord& record, SlotBlob& blob) {
  memset(&blob, 0, sizeof(blob));
  blob.magic = kSlotBlobMagic;
  blob.version = kSlotBlobVersion;
  snprintf(blob.rfid, sizeof(blob.rfid), "%s", record.rfid);
  snprintf(blob.name, sizeof(blob.name), "%s", record.name);
  snprintf(blob.playlist, sizeof(blob.playlist), "%s", record.playlist);
}

// a slot is empty when all three fields are blank
bool slotRecordEmpty(const SlotRecord& record) {
  return record.rfid[0] == '\0' && record.name[0] == '\0' &&
         record.playlist[0] == '\0';
}

// strip surrounding whitespace from a copy
String trimCopy(const String& input) {
  String value = input;
  value.trim();
  return value;
}

// copy a string into a fixed-size buffer
void copyTo(char* dst, size_t cap, const String& value) {
  if (cap == 0) {
    return;
  }
  strncpy(dst, value.c_str(), cap - 1);
  dst[cap - 1] = '\0';
}

// accept only 1-based slot numbers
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

// escape a string for json output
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

// json name for a slot field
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

// spotify types the store accepts
bool acceptedType(const String& type) {
  return type == "playlist" || type == "album" || type == "artist" ||
         type == "track" || type == "show" || type == "episode";
}

}  

// legacy nvs key for a single field
String SlotStore::fieldKey(int index, int field) const {
  char key[4];
  snprintf(key, sizeof(key), "%c%02d",
           field == kRfid ? 'r' : (field == kName ? 'n' : 'p'), index + 1);
  return String(key);
}

// random, resume and user/device references are commands
bool SlotStore::isCommandValue(const String& value) {
  return value == "random" || value == "resume" ||
         value.startsWith("user:") || value.startsWith("device:");
}

// reduce a playlist reference to a canonical type:id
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

  // split the input into a type and an id
  String type;
  String ident;
  const String https_prefix = "https://open.spotify.com/";
  const String http_prefix = "http://open.spotify.com/";

  // strip query and fragment from a web link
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
    // handle spotify: uris and bare ids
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

  // trim any query or fragment left on the id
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
  // only known spotify types are accepted
  if (!acceptedType(type)) {
    reason = "unsupported Spotify type";
    return false;
  }
  // rebuild the reference as type:id
  canonical = type + ":" + ident;
  return true;
}

// wire up services and reset the table
void SlotStore::begin(LogService& log, NotificationService& notifications) {
  log_ = &log;
  notifications_ = &notifications;
  for (int i = 0; i < kCount; ++i) {
    slots_[i] = SlotRecord();
  }
  // load, normalise and re-pack after boot
  load();
  canonicaliseAll();
  ready_ = true;

  
  runRepack();
  log_->info("SLOTS", "slot store ready, %d rfid slots used, boot re-pack done",
             usedRfidCount());
}

// open the nvs namespace holding the slot table
void SlotStore::load() {
  nvs_open_ = prefs_.begin("slots", false);
  if (!nvs_open_) {
    NvsGuard::logOpenFailure(*log_, "slots", false);
    log_->warn("SLOTS", "running in RAM without persistence");
    return;
  }
  // finish any multi-slot write interrupted by a power cut
  recoverJournal();
  // load each slot from its atomic blob
  for (int i = 0; i < kCount; ++i) {
    char key[4];
    slotBlobKey(i, key, sizeof(key));
    SlotBlob blob;
    size_t blob_len = prefs_.getBytes(key, &blob, sizeof(blob));
    const bool blob_valid =
        blob_len == sizeof(blob) && blob.magic == kSlotBlobMagic &&
        blob.version == kSlotBlobVersion;

    if (blob_valid) {
      copyTo(slots_[i].rfid, sizeof(slots_[i].rfid), String(blob.rfid));
      copyTo(slots_[i].name, sizeof(slots_[i].name), String(blob.name));
      copyTo(slots_[i].playlist, sizeof(slots_[i].playlist),
             String(blob.playlist));
      continue;
    }

    // report a blob that does not match the current format
    if (blob_len > 0) {
      NvsGuard::logCorruptRecord(*log_, "slots", key,
                                 reinterpret_cast<const uint8_t*>(&blob),
                                 blob_len);
      log_->warn("SLOTS",
                 "slot %02d record is not a valid v%u blob (%u bytes); "
                 "falling back to legacy keys",
                 i + 1, static_cast<unsigned>(kSlotBlobVersion),
                 static_cast<unsigned>(blob_len));
    }

    
    
    // fall back to the old per-field keys
    String rfid = prefs_.getString(fieldKey(i, kRfid).c_str(), "");
    String name = prefs_.getString(fieldKey(i, kName).c_str(), "");
    String playlist = prefs_.getString(fieldKey(i, kPlaylist).c_str(), "");
    copyTo(slots_[i].rfid, sizeof(slots_[i].rfid), rfid);
    copyTo(slots_[i].name, sizeof(slots_[i].name), name);
    copyTo(slots_[i].playlist, sizeof(slots_[i].playlist), playlist);

    // drop legacy keys of an empty slot
    if (slotRecordEmpty(slots_[i])) {
      if (blob_len > 0) {
        prefs_.remove(key);  
      }
      continue;
    }

    // rewrite migrated slots as one blob
    SlotBlob migrated;
    fillSlotBlob(slots_[i], migrated);
    if (prefs_.putBytes(key, &migrated, sizeof(migrated)) == sizeof(migrated)) {
      prefs_.remove(fieldKey(i, kRfid).c_str());
      prefs_.remove(fieldKey(i, kName).c_str());
      prefs_.remove(fieldKey(i, kPlaylist).c_str());
      log_->info("SLOTS", "slot %02d migrated to atomic record", i + 1);
    } else {
      log_->error("SLOTS", "slot %02d migration write failed", i + 1);
    }
  }
}

// write one slot record to its primary key
bool SlotStore::writePrimary(int index) {
  if (!nvs_open_) {
    return false;
  }
  char key[4];
  slotBlobKey(index, key, sizeof(key));
  if (slotRecordEmpty(slots_[index])) {
    prefs_.remove(key);
    return true;
  }
  if (!NvsGuard::allowWrite(*log_, "slots", key)) {
    return false;
  }
  SlotBlob blob;
  fillSlotBlob(slots_[index], blob);
  const size_t written = prefs_.putBytes(key, &blob, sizeof(blob));
  if (written != sizeof(blob)) {
    NvsGuard::logWriteFailure(*log_, "slots", key, sizeof(blob), written);
    return false;
  }
  return true;
}

// write one whole record and report whether it reached nvs
bool SlotStore::persistField(int index, int field) {
  // write the whole record, the field argument is kept for callers
  (void)field;
  ++revision_;
  if (!nvs_open_) {
    return false;
  }
  if (!writePrimary(index)) {
    log_->error("SLOTS", "failed writing atomic record for slot %02d",
                index + 1);
    return false;
  }
  return true;
}

// persist a slot through its rfid field
bool SlotStore::persistSlot(int index) {
  return persistField(index, kRfid);
}

// drop the commit record and any staged copies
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

// finish a journal committed before a power cut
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
    // staged copies without a commit are harmless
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
    char key[4];
    slotJournalKey(index, key, sizeof(key));
    SlotBlob blob;
    const size_t blob_len = prefs_.getBytes(key, &blob, sizeof(blob));
    if (blob_len != sizeof(blob) || blob.magic != kSlotBlobMagic ||
        blob.version != kSlotBlobVersion) {
      ok = false;
      continue;
    }
    char primary[4];
    slotBlobKey(index, primary, sizeof(primary));
    if (prefs_.putBytes(primary, &blob, sizeof(blob)) != sizeof(blob)) {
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

// fault test: write a journal commit record directly
bool SlotStore::debugInjectTornJournal(bool complete) {
  if (!nvs_open_) {
    return false;
  }
  const int indices[2] = {0, 1};
  if (complete) {
    for (int i = 0; i < 2; ++i) {
      char key[4];
      slotJournalKey(indices[i], key, sizeof(key));
      SlotBlob blob;
      fillSlotBlob(slots_[indices[i]], blob);
      if (prefs_.putBytes(key, &blob, sizeof(blob)) != sizeof(blob)) {
        return false;
      }
    }
  } else {
    // torn: the commit lands but the staged copies are gone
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
  log_->warn("SLOTS", "fault test: corrupt record injected in slot %02d (%u bytes)",
             index + 1, static_cast<unsigned>(written));
  return written == sizeof(junk);
}

// stage, commit and apply a set of slots atomically
bool SlotStore::persistRecords(const int* indices, int count) {
  StateGuard guard(__FILE__, __LINE__);
  ++revision_;
  if (!nvs_open_) {
    return false;
  }
  if (count <= 0) {
    return true;
  }
  if (!recoverJournal()) {
    return false;
  }
  // stage every new record before the commit record
  for (int i = 0; i < count; ++i) {
    const int index = indices[i];
    if (index < 0 || index >= kCount) {
      continue;
    }
    SlotBlob blob;
    fillSlotBlob(slots_[index], blob);
    char key[4];
    slotJournalKey(index, key, sizeof(key));
    if (!NvsGuard::allowWrite(*log_, "slots", key)) {
      clearJournal();
      return false;
    }
    const size_t staged = prefs_.putBytes(key, &blob, sizeof(blob));
    if (staged != sizeof(blob)) {
      NvsGuard::logWriteFailure(*log_, "slots", key, sizeof(blob), staged);
      log_->error("SLOTS", "slot journal stage failed for slot %02d",
                  index + 1);
      clearJournal();
      return false;
    }
  }
  // the commit record is the single write that makes the batch real
  SlotJournal journal;
  memset(&journal, 0, sizeof(journal));
  journal.magic = kSlotJournalMagic;
  journal.version = kSlotJournalVersion;
  journal.count = static_cast<uint8_t>(count);
  for (int i = 0; i < count; ++i) {
    journal.indices[i] = static_cast<uint8_t>(indices[i]);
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
  // apply the staged records; boot recovery repeats this if interrupted
  bool ok = true;
  for (int i = 0; i < count; ++i) {
    if (!writePrimary(indices[i])) {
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

// copy a value into the matching record field
void SlotStore::setField(int index, int field, const String& value) {
  if (field == kRfid) {
    copyTo(slots_[index].rfid, sizeof(slots_[index].rfid), value);
  } else if (field == kName) {
    copyTo(slots_[index].name, sizeof(slots_[index].name), value);
  } else {
    copyTo(slots_[index].playlist, sizeof(slots_[index].playlist), value);
  }
}

// rewrite stored playlists into canonical form
void SlotStore::canonicaliseAll() {
  for (int i = 0; i < kCount; ++i) {
    String raw = slots_[i].playlist;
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
    // store the canonical form when it differs
    if (canonical != raw) {
      setField(i, kPlaylist, canonical);
      persistField(i, kPlaylist);
      log_->info("SLOTS", "slot %02d playlist rewritten '%s' -> '%s'", i + 1,
                 raw.c_str(), canonical.c_str());
    }
  }
}

// read a slot by zero-based index
SlotRecord SlotStore::at(int index) const {
  StateGuard guard(__FILE__, __LINE__);
  if (index < 0 || index >= kCount) {
    return SlotRecord();
  }
  return slots_[index];
}

// report whether a slot holds nothing
bool SlotStore::slotEmpty(int index) const {
  StateGuard guard(__FILE__, __LINE__);
  if (index < 0 || index >= kCount) {
    return true;
  }
  return slots_[index].rfid[0] == '\0' && slots_[index].name[0] == '\0' &&
         slots_[index].playlist[0] == '\0';
}

// find the slot holding an rfid
bool SlotStore::findByUid(const String& uid, int& index) const {
  StateGuard guard(__FILE__, __LINE__);
  if (uid.length() == 0) {
    return false;
  }
  for (int i = 0; i < kCount; ++i) {
    if (uid == slots_[i].rfid) {
      index = i;
      return true;
    }
  }
  return false;
}

// first slot without an rfid, or -1
int SlotStore::freeRfidSlot() const {
  StateGuard guard(__FILE__, __LINE__);
  for (int i = 0; i < kCount; ++i) {
    if (slots_[i].rfid[0] == '\0') {
      return i;
    }
  }
  return -1;
}

// count slots that hold an rfid
int SlotStore::usedRfidCount() const {
  StateGuard guard(__FILE__, __LINE__);
  int count = 0;
  for (int i = 0; i < kCount; ++i) {
    if (slots_[i].rfid[0] != '\0') {
      ++count;
    }
  }
  return count;
}

// hold re-packs while a tag is being read
void SlotStore::noteTagRead() {
  StateGuard guard(__FILE__, __LINE__);
  tag_read_until_ = millis() + kTagReadHoldMs;
}

// queue a re-pack after a debounce
void SlotStore::scheduleRepack() {
  StateGuard guard(__FILE__, __LINE__);
  if (!ready_ || internal_ || packing_) {
    return;
  }
  last_schedule_ms_ = millis();
  repack_due_ = last_schedule_ms_ + kRepackDebounceMs;
}

// warn once per slot and field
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

// reorder the table into its canonical layout
void SlotStore::runRepack() {
  StateGuard guard(__FILE__, __LINE__);
  if (packing_) {
    return;
  }
  packing_ = true;

  // classify every slot by what it holds
  int music[SlotStore::kCount], empty[SlotStore::kCount],
      users[SlotStore::kCount], devices[SlotStore::kCount],
      randoms[SlotStore::kCount], resumes[SlotStore::kCount];
  int mc = 0, ec = 0, uc = 0, dc = 0, rc = 0, resc = 0;

  
  
  
  for (int i = 0; i < kCount; ++i) {
    String playlist = slots_[i].playlist;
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
    if (slots_[i].rfid[0] == '\0') {
      continue;  
    }
    if (playlist.length() == 0) {
      empty[ec++] = i;
    } else {
      music[mc++] = i;
    }
  }

  // target position for every slot
  int target[kCount];
  for (int i = 0; i < kCount; ++i) {
    target[i] = -1;
  }

  
  
  
  
  
  // helpers to test and assign a run of slots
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

  
  // music and empty slots take the low end
  if (!in_place_asc(music, mc, 0)) {
    assign_ascending(music, mc, 0);
  }
  if (!in_place_asc(empty, ec, mc)) {
    assign_ascending(empty, ec, mc);
  }

  
  
  
  // command slots pack from the top down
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

  // follow target positions until every slot is placed
  bool any_changed = false;
  bool changed[kCount];
  for (int i = 0; i < kCount; ++i) {
    changed[i] = false;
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
    int t = target[p];
    if (t < 0 || t >= kCount || t == p) {
      target[p] = -1;
      continue;
    }
    SlotRecord temp = slots_[p];
    slots_[p] = slots_[t];
    slots_[t] = temp;
    changed[p] = true;
    changed[t] = true;
    any_changed = true;
    int occupied_target = target[t];
    target[t] = t;
    target[p] = occupied_target;
  }

  // persist the moved slots as one journaled generation
  int moved[kCount];
  int moved_count = 0;
  for (int i = 0; i < kCount; ++i) {
    if (changed[i]) {
      moved[moved_count++] = i;
    }
  }
  if (moved_count > 0) {
    persistRecords(moved, moved_count);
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

// repair rejected writes and run the delayed re-pack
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

// remaining time a tag read blocks a re-pack
uint32_t SlotStore::tagReadHoldMs() const {
  StateGuard guard(__FILE__, __LINE__);
  uint32_t now = millis();
  if (static_cast<int32_t>(tag_read_until_ - now) <= 0) {
    return 0;
  }
  return tag_read_until_ - now;
}

// remaining time until the scheduled re-pack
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

// apply a batch of slot changes from the api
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

  // collect every requested field change first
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

  // validate every change before applying any
  bool boot_window = bootWindow();
  for (Change& change : changes) {
    const SlotRecord& record = slots_[change.slot - 1];
    const char* old = change.field == kRfid ? record.rfid
                      : change.field == kName ? record.name
                                              : record.playlist;
    String value = trimCopy(change.value);
    change.canonical = value;

    SlotFieldResult result;
    result.slot = change.slot;
    result.field = change.field;
    result.value = value;

    // reject fields that are too long
    size_t limit = change.field == kPlaylist ? 255 : 64;
    if (value.length() > static_cast<int>(limit)) {
      result.reason = String(fieldName(change.field)) + " longer than " +
                      String(static_cast<unsigned long>(limit)) + " characters";
      rejected.push_back(result);
      warnOnce(change.slot - 1, change.field, result.reason.c_str());
      continue;
    }

    // reject writes during the boot window
    if (boot_window) {
      result.reason = "boot write window";
      rejected.push_back(result);
      warnOnce(change.slot - 1, change.field, result.reason.c_str());
      continue;
    }

    // an rfid may be set once and never cleared or changed
    if (change.field == kRfid) {
      if (old[0] != '\0') {
        if (value.length() == 0) {
          result.reason = "RFID clear refused";
          rejected.push_back(result);
          warnOnce(change.slot - 1, change.field, result.reason.c_str());
          continue;
        }
        if (value != old) {
          result.reason = "different non-empty RFID refused";
          rejected.push_back(result);
          warnOnce(change.slot - 1, change.field, result.reason.c_str());
          continue;
        }
      }
      change.canonical = value;
      applied.push_back(result);
      continue;
    }

    // empty values cannot overwrite existing content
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

    // playlists must normalise cleanly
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

  // one rejected field discards the whole batch
  if (!rejected.empty()) {

    applied.clear();
    return true;
  }

  // reject a batch that would leave two slots with the same rfid
  String final_rfid[kCount];
  for (int i = 0; i < kCount; ++i) {
    final_rfid[i] = slots_[i].rfid;
  }
  for (const Change& change : changes) {
    if (change.field == kRfid) {
      final_rfid[change.slot - 1] = change.canonical;
    }
  }
  for (int i = 0; i < kCount; ++i) {
    if (final_rfid[i].length() == 0) {
      continue;
    }
    for (int j = i + 1; j < kCount; ++j) {
      if (final_rfid[j] == final_rfid[i]) {
        SlotFieldResult result;
        result.slot = j + 1;
        result.field = kRfid;
        result.value = final_rfid[j];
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

  // write accepted changes and persist touched slots
  bool wrote = false;
  bool touched[kCount];
  for (int i = 0; i < kCount; ++i) {
    touched[i] = false;
  }
  internal_ = true;
  
  
  
  // set every field whose canonical value changed
  for (const Change& change : changes) {
    const SlotRecord& record = slots_[change.slot - 1];
    const char* old = change.field == kRfid ? record.rfid
                      : change.field == kName ? record.name
                                              : record.playlist;
    if (String(old) != change.canonical) {
      setField(change.slot - 1, change.field, change.canonical);
      touched[change.slot - 1] = true;
      wrote = true;
    }
  }
  // persist every touched slot as one journaled generation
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
  // re-pack once the batch is stored
  if (wrote) {
    scheduleRepack();
  }
  return true;
}

// replace the whole table from an import
bool SlotStore::replaceAll(const std::vector<SlotRecord>& records) {
  StateGuard guard(__FILE__, __LINE__);
  if (records.size() != static_cast<size_t>(kCount)) {
    return false;
  }
  internal_ = true;
  for (int i = 0; i < kCount; ++i) {
    slots_[i] = records[i];
  }
  // write the table in small journaled batches. A single 42-blob generation
  // would stage more entries than the 64 KB NVS partition has headroom for.
  constexpr int kBatch = 8;
  int batch[kBatch];
  int batch_count = 0;
  bool stored = true;
  for (int i = 0; i < kCount; ++i) {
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

// clear a slot and notify listeners
bool SlotStore::removeSlot(int slot, bool& ok, String& message) {
  StateGuard guard(__FILE__, __LINE__);
  ok = false;
  if (slot < 1 || slot > kCount) {
    message = "invalid slot";
    notifications_->emit("slot.invalid", slot);
    return false;
  }
  // refuse invalid or already empty slots
  if (slotEmpty(slot - 1)) {
    message = "slot already empty";
    notifications_->emit("slot.already_empty", slot);
    return false;
  }
  internal_ = true;
  setField(slot - 1, kRfid, "");
  setField(slot - 1, kName, "");
  setField(slot - 1, kPlaylist, "");
  const bool stored = persistSlot(slot - 1);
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

// move one slot to another, swapping if occupied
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

  // move or swap the two records
  bool occupied = !slotEmpty(to - 1);
  internal_ = true;
  SlotRecord source = slots_[from - 1];
  SlotRecord destination = slots_[to - 1];
  slots_[to - 1] = source;
  slots_[from - 1] = occupied ? destination : SlotRecord();
  // the pair is one journaled generation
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

// park an unknown tag in the first free rfid slot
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
  setField(index, kRfid, uid);
  const bool stored = persistField(index, kRfid);
  if (!stored) {
    // never report an add that did not reach nvs
    setField(index, kRfid, "");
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

// read the rfid stored in a slot
bool SlotStore::readRfid(int slot, String& out) const {
  StateGuard guard(__FILE__, __LINE__);
  out = "";
  if (slot < 1 || slot > kCount) {
    return false;
  }
  out = slots_[slot - 1].rfid;
  return true;
}

// scan the primary nvs records for a uid, independent of ram order
bool SlotStore::findByStoredUid(const String& uid, int& index) {
  StateGuard guard(__FILE__, __LINE__);
  index = -1;
  if (!nvs_open_ || uid.length() == 0) {
    return false;
  }
  for (int i = 0; i < kCount; ++i) {
    char key[4];
    slotBlobKey(i, key, sizeof(key));
    SlotBlob blob;
    const size_t blob_len = prefs_.getBytes(key, &blob, sizeof(blob));
    if (blob_len != sizeof(blob) || blob.magic != kSlotBlobMagic ||
        blob.version != kSlotBlobVersion) {
      continue;
    }
    if (uid == blob.rfid) {
      index = i;
      return true;
    }
  }
  return false;
}

// validate an incoming write without applying it
bool SlotStore::simulateIncomingWrite(int slot, int field, const String& value,
                                      String& reason) {
  StateGuard guard(__FILE__, __LINE__);
  reason = "";
  if (!ready_ || slot < 1 || slot > kCount || field < 0 || field > 2) {
    reason = "slots not ready";
    return false;
  }
  int index = slot - 1;
  const SlotRecord& record = slots_[index];
  const char* old = field == kRfid ? record.rfid
                    : field == kName ? record.name
                                     : record.playlist;
  String trimmed = trimCopy(value);
  size_t limit = field == kPlaylist ? 255 : 64;

  // decide whether the write must be refused
  bool refuse = false;
  if (bootWindow()) {
    reason = "boot write window";
    refuse = true;
  } else if (trimmed.length() > static_cast<int>(limit)) {
    reason = String(fieldName(field)) + " too long";
    refuse = true;
  } else if (field == kRfid) {
    if (old[0] != '\0' && trimmed.length() == 0) {
      reason = "RFID clear refused";
      refuse = true;
    } else if (old[0] != '\0' && trimmed != old) {
      reason = "different non-empty RFID refused";
      refuse = true;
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

  // a refused write schedules a repair from the cache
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

  setField(index, field, trimmed);
  if (!persistField(index, field)) {
    reason = "storage write failed";
    return false;
  }
  scheduleRepack();
  return true;
}

// bypass the guards for a test write
bool SlotStore::setRawField(int slot, int field, const String& value) {
  StateGuard guard(__FILE__, __LINE__);
  if (!ready_ || slot < 1 || slot > kCount || field < 0 || field > 2) {
    return false;
  }
  setField(slot - 1, field, value);
  if (!persistField(slot - 1, field)) {
    return false;
  }
  log_->warn("SLOTS", "raw test write slot %02d %s='%s'", slot, fieldName(field),
             value.c_str());
  return true;
}

// restore slots whose rejected writes came due
void SlotStore::repairPending() {
  uint32_t now = millis();
  for (Repair& repair : repairs_) {
    if (!repair.active ||
        static_cast<int32_t>(now - repair.due) < 0) {
      continue;
    }
    repair.active = false;
    const SlotRecord& record = slots_[repair.slot - 1];
    const char* good = repair.field == kRfid ? record.rfid
                       : repair.field == kName ? record.name
                                               : record.playlist;
    
    
    
    setField(repair.slot - 1, repair.field, good);
    persistField(repair.slot - 1, repair.field);
    log_->info("SLOTS", "Repaired slot %02d %s from cache '%s'", repair.slot,
               fieldName(repair.field), good);
  }
}

// serialise the whole table as json
String SlotStore::tableJson() const {
  StateGuard guard(__FILE__, __LINE__);
  String out;
  out.reserve(SlotStore::kCount * 380 + 32);
  out += "{\"slots\":{";
  for (int i = 0; i < kCount; ++i) {
    if (i != 0) {
      out += ',';
    }
    out += "\"";
    if (i + 1 < 10) {
      out += '0';
    }
    out += String(i + 1);
    out += "\":{\"rfid\":\"";
    appendEscaped(out, slots_[i].rfid);
    out += "\",\"name\":\"";
    appendEscaped(out, slots_[i].name);
    out += "\",\"playlist\":\"";
    appendEscaped(out, slots_[i].playlist);
    out += "\"}";
  }
  out += "}}";
  return out;
}

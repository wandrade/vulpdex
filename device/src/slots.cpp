#include "slots.h"

#include <stdio.h>
#include <string.h>

#include <algorithm>

#include "counter_store.h"
#include "log.h"
#include "state_lock.h"
#include "notification.h"

namespace {

// Phase 10 power-loss safety. A slot is one atomic NVS blob key ("b01".."b32")
// instead of three separate string keys. NVS commits a key atomically: after
// an interrupted write the namespace holds either the previous complete blob
// or the new complete blob, never a mix of old rfid and new playlist. The
// magic/version header makes a stale or foreign record detectable. Legacy
// r/n/p keys from earlier firmware are read once and migrated.
constexpr uint32_t kSlotBlobMagic = 0x4A534C54UL;  // "JSLT"
constexpr uint8_t kSlotBlobVersion = 1;

struct __attribute__((packed)) SlotBlob {
  uint32_t magic;
  uint8_t version;
  char rfid[65];
  char name[65];
  char playlist[256];
};

void slotBlobKey(int index, char* out, size_t cap) {
  snprintf(out, cap, "b%02d", index + 1);
}

void fillSlotBlob(const SlotRecord& record, SlotBlob& blob) {
  memset(&blob, 0, sizeof(blob));
  blob.magic = kSlotBlobMagic;
  blob.version = kSlotBlobVersion;
  snprintf(blob.rfid, sizeof(blob.rfid), "%s", record.rfid);
  snprintf(blob.name, sizeof(blob.name), "%s", record.name);
  snprintf(blob.playlist, sizeof(blob.playlist), "%s", record.playlist);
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

}  // namespace

String SlotStore::fieldKey(int index, int field) const {
  char key[4];
  snprintf(key, sizeof(key), "%c%02d",
           field == kRfid ? 'r' : (field == kName ? 'n' : 'p'), index + 1);
  return String(key);
}

bool SlotStore::isCommandValue(const String& value) {
  return value == "random" || value == "resume" ||
         value.startsWith("user:") || value.startsWith("device:");
}

bool SlotStore::normalizePlaylist(const String& input, String& canonical,
                                  String& reason) {
  canonical = "";
  reason = "";
  String value = trimCopy(input);
  if (value.length() == 0) {
    return true;  // caller decides whether clearing is legal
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
    // /intl-xx/ locales put the locale first; the real type follows.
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
  for (int i = 0; i < kCount; ++i) {
    slots_[i] = SlotRecord();
  }
  load();
  canonicaliseAll();
  ready_ = true;

  // Plan feature 17: one ordering pass at boot after the cache is built.
  runRepack();
  log_->info("SLOTS", "slot store ready, %d rfid slots used, boot re-pack done",
             usedRfidCount());
}

void SlotStore::load() {
  nvs_open_ = prefs_.begin("slots", false);
  if (!nvs_open_) {
    log_->warn("SLOTS", "cannot open NVS namespace 'slots'; running in RAM");
    return;
  }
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

    if (blob_len > 0) {
      log_->warn("SLOTS",
                 "slot %02d record is not a valid v%u blob (%u bytes); "
                 "falling back to legacy keys",
                 i + 1, static_cast<unsigned>(kSlotBlobVersion),
                 static_cast<unsigned>(blob_len));
    }

    // Legacy layout: one string key per field. Read, then migrate to a single
    // atomic blob so a later write cannot tear the record.
    String rfid = prefs_.getString(fieldKey(i, kRfid).c_str(), "");
    String name = prefs_.getString(fieldKey(i, kName).c_str(), "");
    String playlist = prefs_.getString(fieldKey(i, kPlaylist).c_str(), "");
    copyTo(slots_[i].rfid, sizeof(slots_[i].rfid), rfid);
    copyTo(slots_[i].name, sizeof(slots_[i].name), name);
    copyTo(slots_[i].playlist, sizeof(slots_[i].playlist), playlist);

    if (slotRecordEmpty(slots_[i])) {
      if (blob_len > 0) {
        prefs_.remove(key);  // stale/corrupt blob for an empty slot
      }
      continue;
    }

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

void SlotStore::persistField(int index, int field) {
  // Phase 10: every field write rewrites the whole slot as one NVS blob key.
  // The write is atomic at the key level, so a power loss leaves the previous
  // complete record or the new complete record. `field` is kept for the
  // existing call sites.
  (void)field;
  ++revision_;
  if (!nvs_open_) {
    return;
  }
  char key[4];
  slotBlobKey(index, key, sizeof(key));
  if (slotRecordEmpty(slots_[index])) {
    prefs_.remove(key);
    return;
  }
  SlotBlob blob;
  fillSlotBlob(slots_[index], blob);
  if (prefs_.putBytes(key, &blob, sizeof(blob)) != sizeof(blob)) {
    log_->error("SLOTS", "failed writing atomic record for slot %02d",
                index + 1);
  }
}

void SlotStore::persistSlot(int index) {
  persistField(index, kRfid);
}

void SlotStore::setField(int index, int field, const String& value) {
  if (field == kRfid) {
    copyTo(slots_[index].rfid, sizeof(slots_[index].rfid), value);
  } else if (field == kName) {
    copyTo(slots_[index].name, sizeof(slots_[index].name), value);
  } else {
    copyTo(slots_[index].playlist, sizeof(slots_[index].playlist), value);
  }
}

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
    if (canonical != raw) {
      setField(i, kPlaylist, canonical);
      persistField(i, kPlaylist);
      log_->info("SLOTS", "slot %02d playlist rewritten '%s' -> '%s'", i + 1,
                 raw.c_str(), canonical.c_str());
    }
  }
}

SlotRecord SlotStore::at(int index) const {
  StateGuard guard(__FILE__, __LINE__);
  if (index < 0 || index >= kCount) {
    return SlotRecord();
  }
  return slots_[index];
}

bool SlotStore::slotEmpty(int index) const {
  StateGuard guard(__FILE__, __LINE__);
  if (index < 0 || index >= kCount) {
    return true;
  }
  return slots_[index].rfid[0] == '\0' && slots_[index].name[0] == '\0' &&
         slots_[index].playlist[0] == '\0';
}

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

String SlotStore::playlistForUid(const String& uid, bool& found) const {
  StateGuard guard(__FILE__, __LINE__);
  int index = -1;
  found = findByUid(uid, index);
  return found ? String(slots_[index].playlist) : String();
}

int SlotStore::freeRfidSlot() const {
  StateGuard guard(__FILE__, __LINE__);
  for (int i = 0; i < kCount; ++i) {
    if (slots_[i].rfid[0] == '\0') {
      return i;
    }
  }
  return -1;
}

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

void SlotStore::runRepack() {
  StateGuard guard(__FILE__, __LINE__);
  if (packing_) {
    return;
  }
  packing_ = true;

  int music[32], empty[32], users[32], devices[32], randoms[32], resumes[32];
  int mc = 0, ec = 0, uc = 0, dc = 0, rc = 0, resc = 0;

  // Feature 14: classify by playlist first, then an unused slot is one with no
  // RFID regardless of name, then a registered slot with no playlist is an
  // empty cartridge.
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
      continue;  // unused
    }
    if (playlist.length() == 0) {
      empty[ec++] = i;
    } else {
      music[mc++] = i;
    }
  }

  int total = mc + ec + uc + dc + rc + resc;
  if (total > kCount) {
    log_->warn("SLOTS", "Cannot re-pack: %d filled slots exceed %d", total, kCount);
    packing_ = false;
    return;
  }

  int target[kCount];
  for (int i = 0; i < kCount; ++i) {
    target[i] = -1;
  }

  // A class that already occupies its final block is left untouched. Without
  // this check the bottom-block rule ("the first current slot takes the
  // highest target") reverses equal-class entries on every pass, so a second
  // run would undo the first. When a class still has to be packed, the
  // documented direction is used exactly.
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

  // Top block: music from 01, then empty cartridges directly after.
  if (!in_place_asc(music, mc, 0)) {
    assign_ascending(music, mc, 0);
  }
  if (!in_place_asc(empty, ec, mc)) {
    assign_ascending(empty, ec, mc);
  }

  // Bottom block: ordered downward from 32, skipping absent classes:
  // resume, random, device, user. Within a class the first current slot takes
  // the highest target.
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

  for (int i = 0; i < kCount; ++i) {
    if (changed[i]) {
      persistSlot(i);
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
  if (repack_due_ != 0 && now >= repack_due_ && now >= tag_read_until_ &&
      !internal_ && !packing_) {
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
    int slot = 0;  // 1-based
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

  if (!rejected.empty()) {
    // No partial write: validate everything, then apply nothing.
    applied.clear();
    return true;
  }

  bool wrote = false;
  bool touched[kCount];
  for (int i = 0; i < kCount; ++i) {
    touched[i] = false;
  }
  internal_ = true;
  // Apply every accepted field in RAM first, then persist each affected slot
  // once. With the atomic per-slot blob this makes a multi-field request one
  // NVS commit per slot: a power loss cannot leave a half-applied record.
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
  for (int i = 0; i < kCount; ++i) {
    if (touched[i]) {
      persistSlot(i);
    }
  }
  internal_ = false;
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
  internal_ = true;
  for (int i = 0; i < kCount; ++i) {
    slots_[i] = records[i];
    persistSlot(i);
  }
  internal_ = false;
  scheduleRepack();
  log_->info("SLOTS", "replaced table from import, %d rfid slots used",
             usedRfidCount());
  return true;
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
  setField(slot - 1, kRfid, "");
  setField(slot - 1, kName, "");
  setField(slot - 1, kPlaylist, "");
  persistSlot(slot - 1);
  internal_ = false;
  scheduleRepack();
  ok = true;
  message = "slot removed";
  Counters.inc("removes");
  notifications_->emit("slot.removed", slot);
  log_->info("SLOTS", "removed slot %02d", slot);
  return true;
}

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

  bool occupied = !slotEmpty(to - 1);
  internal_ = true;
  SlotRecord source = slots_[from - 1];
  SlotRecord destination = slots_[to - 1];
  slots_[to - 1] = source;
  slots_[from - 1] = occupied ? destination : SlotRecord();
  persistSlot(from - 1);
  persistSlot(to - 1);
  internal_ = false;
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
  setField(index, kRfid, uid);
  persistField(index, kRfid);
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
  out = slots_[slot - 1].rfid;
  return true;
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
  const SlotRecord& record = slots_[index];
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

  if (refuse) {
    warnOnce(index, field, reason.c_str());
    // Feature 18: repair the incoming entity from the last-good cache after
    // 50 ms. The cache is the slot record, which was never overwritten.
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
  persistField(index, field);
  scheduleRepack();
  return true;
}

bool SlotStore::setRawField(int slot, int field, const String& value) {
  StateGuard guard(__FILE__, __LINE__);
  if (!ready_ || slot < 1 || slot > kCount || field < 0 || field > 2) {
    return false;
  }
  setField(slot - 1, field, value);
  persistField(slot - 1, field);
  log_->warn("SLOTS", "raw test write slot %02d %s='%s'", slot, fieldName(field),
             value.c_str());
  return true;
}

void SlotStore::repairPending() {
  uint32_t now = millis();
  for (Repair& repair : repairs_) {
    if (!repair.active || now < repair.due) {
      continue;
    }
    repair.active = false;
    const SlotRecord& record = slots_[repair.slot - 1];
    const char* good = repair.field == kRfid ? record.rfid
                       : repair.field == kName ? record.name
                                               : record.playlist;
    // Write the cached value back. This is a no-op in RAM (the bad value was
    // never applied) but it is the observable repair path and it re-persists
    // the last good value.
    setField(repair.slot - 1, repair.field, good);
    persistField(repair.slot - 1, repair.field);
    log_->info("SLOTS", "Repaired slot %02d %s from cache '%s'", repair.slot,
               fieldName(repair.field), good);
  }
}

String SlotStore::tableJson() const {
  StateGuard guard(__FILE__, __LINE__);
  String out;
  out.reserve(32 * 380 + 32);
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

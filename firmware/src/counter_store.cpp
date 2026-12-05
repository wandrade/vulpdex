#include "counter_store.h"

#include <string.h>

#include "log.h"
#include "nvs_guard.h"
#include "state_lock.h"

// global counters shared by all services
CounterStore Counters;

void CounterStore::begin(LogService& log) {
  log_ = &log;
  count_ = 0;
  // open the counters namespace
  nvs_open_ = prefs_.begin("counters", false);
  if (!nvs_open_) {
    NvsGuard::logOpenFailure(*log_, "counters", false);
    log_->warn("COUNT", "counters are RAM only");
    return;
  }

  // load every known counter
  static const char* const keys[] = {"polls",  "tagreads", "adds",
                                     "rejects", "repacks", "removes",
                                     "moves",  "refreshes", "prunes"};
  for (const char* key : keys) {
    Entry& entry = entries_[count_++];
    snprintf(entry.key, sizeof(entry.key), "%s", key);
    entry.value = prefs_.getUInt(key, 0);
    entry.persisted = entry.value;
    entry.used = true;
  }
  // report the loaded values
  log_->info("COUNT", "counters loaded: adds=%lu rejects=%lu repacks=%lu",
             static_cast<unsigned long>(get("adds")),
             static_cast<unsigned long>(get("rejects")),
             static_cast<unsigned long>(get("repacks")));
}

// reuse an existing entry or create it
CounterStore::Entry* CounterStore::find(const char* key) {
  for (int i = 0; i < count_; ++i) {
    if (strcmp(entries_[i].key, key) == 0) {
      return &entries_[i];
    }
  }
  if (count_ >= kMax) {
    return nullptr;
  }
  Entry& entry = entries_[count_++];
  snprintf(entry.key, sizeof(entry.key), "%s", key);
  entry.used = true;
  return &entry;
}

// look up an entry without creating it
const CounterStore::Entry* CounterStore::find(const char* key) const {
  for (int i = 0; i < count_; ++i) {
    if (strcmp(entries_[i].key, key) == 0) {
      return &entries_[i];
    }
  }
  return nullptr;
}

// increment a counter and mark it dirty
void CounterStore::inc(const char* key) {
  StateGuard guard(__FILE__, __LINE__);
  Entry* entry = find(key);
  if (entry != nullptr) {
    ++entry->value;
    dirty_ = true;
  }
}

// read a counter value
uint32_t CounterStore::get(const char* key) const {
  StateGuard guard(__FILE__, __LINE__);
  const Entry* entry = find(key);
  return entry != nullptr ? entry->value : 0;
}

// flush dirty counters every five seconds
void CounterStore::loop() {



  // snapshot outside the lock so nvs writes do not hold it
  struct Pending {
    char key[12];
    uint32_t value;
  };
  Pending pending[kMax];
  int pending_count = 0;
  {
    StateGuard guard(__FILE__, __LINE__);
    if (!dirty_ || !nvs_open_) {
      return;
    }
    // rate limit the flush
    uint32_t now = millis();
    if (last_flush_ms_ != 0 && now - last_flush_ms_ < 5000) {
      return;
    }
    last_flush_ms_ = now;
    dirty_ = false;
    for (int i = 0; i < count_ && pending_count < kMax; ++i) {
      Entry& entry = entries_[i];
      if (!entry.used || entry.value == entry.persisted) {
        continue;
      }
      snprintf(pending[pending_count].key, sizeof(pending[pending_count].key),
               "%s", entry.key);
      pending[pending_count].value = entry.value;
      ++pending_count;
    }
  }

  // write the snapshot outside the lock and remember which writes landed
  bool written[kMax];
  for (int i = 0; i < pending_count; ++i) {
    written[i] = NvsGuard::allowWrite(*log_, "counters", pending[i].key) &&
                 prefs_.putUInt(pending[i].key, pending[i].value) > 0;
    if (!written[i]) {
      NvsGuard::logWriteFailure(*log_, "counters", pending[i].key,
                                sizeof(uint32_t), 0);
    }
  }

  if (pending_count > 0) {
    StateGuard guard(__FILE__, __LINE__);
    // only a successful write may mark a value as persisted
    for (int i = 0; i < pending_count; ++i) {
      if (!written[i]) {
        dirty_ = true;
        continue;
      }
      for (int e = 0; e < count_; ++e) {
        if (strcmp(entries_[e].key, pending[i].key) != 0) {
          continue;
        }
        if (entries_[e].value == pending[i].value) {
          entries_[e].persisted = pending[i].value;
        } else {
          dirty_ = true;
        }
        break;
      }
    }
  }
}

// build the counters json object
String CounterStore::json() const {
  StateGuard guard(__FILE__, __LINE__);
  String out;
  out.reserve(200);
  out += '{';
  bool first = true;
  for (int i = 0; i < count_; ++i) {
    if (!entries_[i].used) {
      continue;
    }
    if (!first) {
      out += ',';
    }
    first = false;
    out += '"';
    out += entries_[i].key;
    out += "\":";
    out += static_cast<unsigned long>(entries_[i].value);
  }
  out += '}';
  return out;
}

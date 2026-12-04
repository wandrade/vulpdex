#include "counter_store.h"

#include <string.h>

#include "log.h"
#include "state_lock.h"

CounterStore Counters;

void CounterStore::begin(LogService& log) {
  log_ = &log;
  count_ = 0;
  nvs_open_ = prefs_.begin("counters", false);
  if (!nvs_open_) {
    log_->warn("COUNT", "cannot open NVS namespace 'counters'; RAM only");
    return;
  }
  // Load the counters this firmware knows about. Unknown keys are ignored.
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
  log_->info("COUNT", "counters loaded: adds=%lu rejects=%lu repacks=%lu",
             static_cast<unsigned long>(get("adds")),
             static_cast<unsigned long>(get("rejects")),
             static_cast<unsigned long>(get("repacks")));
}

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

const CounterStore::Entry* CounterStore::find(const char* key) const {
  for (int i = 0; i < count_; ++i) {
    if (strcmp(entries_[i].key, key) == 0) {
      return &entries_[i];
    }
  }
  return nullptr;
}

void CounterStore::inc(const char* key) {
  StateGuard guard(__FILE__, __LINE__);
  Entry* entry = find(key);
  if (entry != nullptr) {
    ++entry->value;
    dirty_ = true;
  }
}

uint32_t CounterStore::get(const char* key) const {
  StateGuard guard(__FILE__, __LINE__);
  const Entry* entry = find(key);
  return entry != nullptr ? entry->value : 0;
}

void CounterStore::loop() {
  // Snapshot the dirty entries under the lock, then write NVS without it.
  // A counter flush used to hold the shared lock for every key (the observed
  // worst case was 43 ms). NVS writes are slow and must never block the
  // reader/tag path or a web request for that long.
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

  for (int i = 0; i < pending_count; ++i) {
    prefs_.putUInt(pending[i].key, pending[i].value);
  }

  if (pending_count > 0) {
    StateGuard guard(__FILE__, __LINE__);
    for (int i = 0; i < pending_count; ++i) {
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

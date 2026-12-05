#include "selections.h"

#include <stdio.h>

#include "log.h"
#include "nvs_guard.h"
#include "state_lock.h"

namespace {

// copy and trim a stored value
String trimCopy(const String& input) {
  String value = input;
  value.trim();
  return value;
}

}  

// parse one- or two-digit selection numbers
bool SelectionStore::parseNumber(const String& input, int max, int& out,
                                 bool& needs_canonical) {
  needs_canonical = false;
  String value = trimCopy(input);
  // empty means no selection
  if (value.length() == 0) {
    out = 0;
    return false;
  }
  if (value.length() == 1) {
    if (value[0] < '1' || value[0] > '9') {
      return false;
    }
    out = value[0] - '0';
    needs_canonical = true;
  } else if (value.length() == 2) {
    if (value[0] < '0' || value[0] > '9' || value[1] < '0' || value[1] > '9') {
      return false;
    }
    out = (value[0] - '0') * 10 + (value[1] - '0');
  } else {
    return false;
  }
  // reject numbers outside the allowed range
  if (out < 1 || out > max) {
    return false;
  }
  char canonical[4];
  // compare against the two-digit form
  snprintf(canonical, sizeof(canonical), "%02d", out);
  needs_canonical = value != canonical;
  return true;
}

// format a number as two digits
String SelectionStore::canonical(int number) {
  char value[4];
  snprintf(value, sizeof(value), "%02d", number);
  return String(value);
}

// snapshot the selected user
String SelectionStore::user() const {
  StateGuard guard(__FILE__, __LINE__);
  return user_;
}

// snapshot the selected device
String SelectionStore::device() const {
  StateGuard guard(__FILE__, __LINE__);
  return device_;
}

void SelectionStore::begin(LogService& log) {
  log_ = &log;
  // open the selections namespace
  nvs_open_ = prefs_.begin("sel", false);
  if (!nvs_open_) {
    NvsGuard::logOpenFailure(*log_, "sel", false);
    log_->warn("SEL", "selections are RAM only");
    return;
  }

  String user = prefs_.getString("user", "");
  String device = prefs_.getString("device", "");
  int number = 0;
  bool repaired = false;
  // repair stored values on boot
  if (user.length() > 0 && parseNumber(user, 12, number, repaired)) {
    user_ = canonical(number);
    // persist the repaired value
    if (user_ != user) {
      save("user", user_);
      log_->warn("SEL", "repaired stored user '%s' to '%s'", user.c_str(),
                 user_.c_str());
    }
  } else if (user.length() > 0) {
    // drop an invalid stored user
    log_->warn("SEL", "stored user '%s' is invalid; clearing", user.c_str());
    prefs_.remove("user");
  }
  if (device.length() > 0 && parseNumber(device, 24, number, repaired)) {
    device_ = canonical(number);
    // persist the repaired value
    if (device_ != device) {
      save("device", device_);
      log_->warn("SEL", "repaired stored device '%s' to '%s'", device.c_str(),
                 device_.c_str());
    }
  } else if (device.length() > 0) {
    // drop an invalid stored device
    log_->warn("SEL", "stored device '%s' is invalid; clearing", device.c_str());
    prefs_.remove("device");
  }
  // report the loaded selections
  log_->info("SEL", "selections user='%s' device='%s'", user_.c_str(),
             device_.c_str());
}

bool SelectionStore::save(const char* key, const String& value) {
  if (!nvs_open_) {
    return false;
  }
  // remove the key when the value is empty
  if (value.length() == 0) {
    prefs_.remove(key);
    return true;
  }
  // persist the value
  if (!NvsGuard::allowWrite(*log_, "sel", key)) {
    return false;
  }
  const size_t written = prefs_.putString(key, value);
  if (written == 0) {
    NvsGuard::logWriteFailure(*log_, "sel", key, value.length(), written);
    return false;
  }
  return true;
}

bool SelectionStore::setUser(const String& value, bool* repaired,
                             const char* writer) {
  StateGuard guard(__FILE__, __LINE__);
  ++revision_;
  if (repaired != nullptr) {
    *repaired = false;
  }
  String trimmed = trimCopy(value);
  // an empty value clears the selection
  if (trimmed.length() == 0) {
    clearUser(writer);
    return true;
  }
  int number = 0;
  bool needs = false;
  // reject invalid numbers
  if (!parseNumber(trimmed, 12, number, needs)) {
    log_->warn("SEL", "%s: ignoring invalid user number '%s'", writer,
               trimmed.c_str());
    return false;
  }
  // store and persist the canonical value
  user_ = canonical(number);
  save("user", user_);
  if (repaired != nullptr) {
    *repaired = needs;
  }
  // record every writer so a changed selection is never silent
  log_->info("SEL", "%s: user='%s' (input '%s'%s)", writer, user_.c_str(),
             trimmed.c_str(), needs ? ", canonicalised" : "");
  return true;
}

bool SelectionStore::setDevice(const String& value, bool* repaired,
                               const char* writer) {
  StateGuard guard(__FILE__, __LINE__);
  ++revision_;
  if (repaired != nullptr) {
    *repaired = false;
  }
  String trimmed = trimCopy(value);
  // an empty value clears the selection
  if (trimmed.length() == 0) {
    clearDevice(writer);
    return true;
  }
  int number = 0;
  bool needs = false;
  // reject invalid numbers
  if (!parseNumber(trimmed, 24, number, needs)) {
    log_->warn("SEL", "%s: ignoring invalid device number '%s'", writer,
               trimmed.c_str());
    return false;
  }
  // store and persist the canonical value
  device_ = canonical(number);
  save("device", device_);
  if (repaired != nullptr) {
    *repaired = needs;
  }
  // record every writer so a changed selection is never silent
  log_->info("SEL", "%s: device='%s' (input '%s'%s)", writer, device_.c_str(),
             trimmed.c_str(), needs ? ", canonicalised" : "");
  return true;
}

// clear the stored user
void SelectionStore::clearUser(const char* writer) {
  StateGuard guard(__FILE__, __LINE__);
  ++revision_;
  user_ = "";
  save("user", user_);
  log_->info("SEL", "%s: user selection cleared", writer);
}

// clear the stored device
void SelectionStore::clearDevice(const char* writer) {
  StateGuard guard(__FILE__, __LINE__);
  ++revision_;
  device_ = "";
  save("device", device_);
  log_->info("SEL", "%s: device selection cleared", writer);
}

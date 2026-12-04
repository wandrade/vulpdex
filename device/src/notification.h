#pragma once

#include <Arduino.h>
#include <stdarg.h>

enum class NotifyLevel : uint8_t { Info = 0, Warn = 1, Error = 2 };

// Plan section 6 notification catalogue. Every catalogue message has a stable
// code, a title, a level and a printf format. `phase` records when the trigger
// is wired: 3 for Phase 3, 7 for playback, 8 for commands and registration.
// `wired` means a production trigger exists in this firmware. Later-phase
// codes can be emitted through the marked debug endpoint so the web UI can be
// verified before their real triggers exist.
//
// Every notification is written to the log and kept in a ring. The web UI
// polls the ring and renders a toast. Warn and error entries are marked
// persistent: the toast stays until dismissed instead of fading out.
class NotificationService {
 public:
  static constexpr size_t kMax = 32;

  struct Definition {
    const char* code;
    const char* title;
    NotifyLevel level;
    bool persistent;
    uint8_t phase;
    bool wired;
    const char* fmt;
    const char* demo;
  };

  // Emit a catalogue code with its arguments.
  void emit(const char* code, ...) __attribute__((format(printf, 2, 3)));
  // Emit the catalogue's preformatted demo text. Used only by the marked
  // debug endpoint, so every code can be rendered before its trigger exists.
  bool emitDemo(const char* code);
  static const Definition* find(const char* code);
  static size_t catalogueCount();
  static String catalogueJson();

  uint32_t count() const { return total_; }
  String json() const;
  // Compact object for /api/status: the most recent entry, or null.
  String lastJson() const;

  struct Entry {
    uint32_t seq = 0;
    uint32_t ms = 0;
    NotifyLevel level = NotifyLevel::Info;
    String code;
    bool persistent = false;
    String title;
    String message;
  };

 private:
  void add(NotifyLevel level, const char* title, const char* code,
           bool persistent, const char* fmt, va_list ap);
  void addFormatted(NotifyLevel level, const char* title, const char* code,
                    bool persistent, const char* message);

  Entry entries_[kMax];
  size_t next_ = 0;
  size_t size_ = 0;
  uint32_t total_ = 0;
};

#pragma once

#include <Arduino.h>

#include "buttons.h"

class ConfigStore;
class DisplayService;
class LedService;
class LogService;
class NotificationService;
class PlaybackController;
class ReaderService;
class Registries;
class SelectionStore;
class SlotStore;





// turn tag reads into commands and playback
class TagHandler : public PlayStopHandler {
 public:
  // settle delays for removal, pairing and follow
  static constexpr uint32_t kRemovalSettleMs = 1000;
  static constexpr uint32_t kRemovalRetryMs = 2500;
  static constexpr uint32_t kRemovalTimeoutMs = 30000;
  static constexpr uint32_t kPairSettleMs = 500;
  static constexpr uint32_t kPairOtherAgeMs = 3000;
  static constexpr uint32_t kFollowSettleMs = 1000;
  // bounded fallback for a tag acknowledgement that never leaves
  static constexpr uint32_t kAckFallbackMs = 30000;
  // both same-kind tags must persist this long before the lockout is entered
  static constexpr uint32_t kLockoutDebounceMs = 1500;
  // how long boot auto-start waits for the Spotify device list
  static constexpr uint32_t kStartupAutostartWaitMs = 30000;

  // wire up the services
  void begin(LogService& log, ReaderService& reader, SlotStore& slots,
             Registries& registries, SelectionStore& selections,
             PlaybackController& playback, ConfigStore& config,
             NotificationService& notifications, DisplayService& display,
             LedService& led);
  void loop();

  
  bool playStop(String& message, bool& playing) override;

  
  // debug entry point
  bool debugCommand(const String& op, const String& arg, String& message);
  
  
  
  bool command(const String& op, const String& arg, String& message,
               const String& source);

  // build the status json
  String statusJson();

  // true when the reader is ready
  bool readerAvailable() const;
  bool startupDone() const { return startup_done_; }

 private:
  // what a tag cartridge does
  enum class Kind : uint8_t {
    Empty,
    Other,
    Media,
    Resume,
    Random,
    UserCommand,
    DeviceCommand,
  };

  // a tag the handler currently holds
  struct Presence {
    String uid;
    uint32_t since = 0;
  };

  // a command and media pair waiting to settle
  struct PairPending {
    bool active = false;
    String trigger;
    String media;
    String command_uid;
    String command_playlist;
    uint32_t due = 0;
  };

  // presence and tag actions
  void reconcile(uint32_t now);
  void onAddition(const String& uid, uint32_t now, const String& other_uid,
                  uint32_t other_since);
  void onRemoval(const String& uid, uint32_t now);
  void processIndividual(const String& uid, Kind kind, const String& playlist,
                         int slot);
  void processPair(uint32_t now);
  void processRemoval(uint32_t now);
  // detect two same-kind tags on the reader and drive the lockout
  void updateLockout();
  // resume the boot music cartridge on the selected device once ready
  void maybeStartupAutostart(uint32_t now);

  // command and media handlers
  bool applyUserCommand(const String& arg, bool pair, const String& trigger);
  bool applyDeviceCommand(const String& arg, bool pair, const String& trigger);
  bool handleResume(const String& uid);
  bool handleRandom(const String& uid);
  bool startMedia(const String& uid, const String& playlist, const String& name,
                  bool random);
  void resumeLast(String& message, bool& ok);

  // slot and playlist helpers
  String playlistForUid(const String& uid, int& slot) const;
  Kind kindForUid(const String& uid, String& playlist) const;
  static Kind kindOfPlaylist(const String& playlist);
  static bool isPlaybackCartridge(const String& playlist);
  static String playlistUri(const String& playlist);
  bool presentMediaPlaylist(String& playlist) const;
  bool presentMediaPlaylist(String& playlist, String& uid) const;
  bool presentPlaybackCartridge() const;
  String firstPublishedTag() const;
  void clearRandomPick();
  void setRandomPick(const String& name);
  bool present(const String& uid) const;
  // start the green ack pulse and remember the tag that earned it
  void acknowledgeFor(const String& uid, uint32_t now);
  void clearAckIfDone(uint32_t now);

  // name and selection helpers
  static String trimCopy(const String& value);
  static String firstWord(const String& value);
  static String accountTail(const String& account);
  static int resolveUser(const String& arg, Registries& registries);
  static int resolveDevice(const String& arg, Registries& registries);

  // services
  LogService* log_ = nullptr;
  ReaderService* reader_ = nullptr;
  SlotStore* slots_ = nullptr;
  Registries* registries_ = nullptr;
  SelectionStore* selections_ = nullptr;
  PlaybackController* playback_ = nullptr;
  ConfigStore* config_ = nullptr;
  NotificationService* notifications_ = nullptr;
  DisplayService* display_ = nullptr;
  LedService* led_ = nullptr;

  // handler state
  bool begun_ = false;
  bool startup_done_ = false;
  // 0 none, 1 media, 2 user, 3 device
  uint8_t lockout_kind_ = 0;
  // debounce for the same-kind pair before entering the lockout
  uint8_t lockout_candidate_kind_ = 0;
  uint32_t lockout_candidate_since_ = 0;
  uint32_t lockout_candidate_polls_ = 0;
  // boot auto-start of the present music cartridge
  bool startup_autostart_pending_ = true;
  uint32_t startup_autostart_deadline_ = 0;
  Presence presence_[2];
  String last_tag_;
  String random_pick_;
  // tag whose acknowledgement is currently lit
  String ack_uid_;
  bool ack_tracking_ = false;
  bool ack_presence_ = false;
  uint32_t ack_deadline_ = 0;

  // pending pair and removal
  PairPending pair_;
  bool removal_pending_ = false;
  String removal_player_;
  uint32_t removal_due_ = 0;
  uint32_t removal_retry_at_ = 0;
  uint32_t removal_deadline_ = 0;

  // follow tracking
  String last_user_value_;
  String last_device_value_;
  bool user_follow_pending_ = false;
  bool device_follow_pending_ = false;
  uint32_t user_follow_due_ = 0;
  uint32_t device_follow_due_ = 0;
  bool suppress_user_follow_ = false;
  bool suppress_device_follow_ = false;

  // activity counters
  uint32_t additions_ = 0;
  uint32_t media_starts_ = 0;
  uint32_t resumes_ = 0;
  uint32_t randoms_ = 0;
  uint32_t user_commands_ = 0;
  uint32_t device_commands_ = 0;
  uint32_t pairs_ = 0;
  uint32_t removals_ = 0;
  uint32_t auto_pauses_ = 0;
  uint32_t user_follows_ = 0;
  uint32_t device_follows_ = 0;
  uint32_t follow_refusals_ = 0;
  uint32_t duplicate_suppressions_ = 0;
  uint32_t unknown_skips_ = 0;
};

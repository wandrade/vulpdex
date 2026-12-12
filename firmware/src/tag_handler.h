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





// tag command handler
class TagHandler : public PlayStopHandler {
 public:
  // settle delays
  static constexpr uint32_t kRemovalSettleMs = 1000;
  static constexpr uint32_t kRemovalRetryMs = 2500;
  static constexpr uint32_t kRemovalTimeoutMs = 30000;
  static constexpr uint32_t kPairSettleMs = 500;
  static constexpr uint32_t kPairOtherAgeMs = 3000;
  static constexpr uint32_t kFollowSettleMs = 1000;
  // ack fallback timeout
  static constexpr uint32_t kAckFallbackMs = 30000;
  // lockout debounce interval
  static constexpr uint32_t kLockoutDebounceMs = 1500;
  // startup autostart wait
  static constexpr uint32_t kStartupAutostartWaitMs = 30000;

  void begin(LogService& log, ReaderService& reader, SlotStore& slots,
             Registries& registries, SelectionStore& selections,
             PlaybackController& playback, ConfigStore& config,
             NotificationService& notifications, DisplayService& display,
             LedService& led);
  void loop();

  
  bool playStop(String& message, bool& playing) override;

  
  bool debugCommand(const String& op, const String& arg, String& message);
  
  
  
  bool command(const String& op, const String& arg, String& message,
               const String& source);

  String statusJson();

  bool readerAvailable() const;
  bool startupDone() const { return startup_done_; }

 private:
  // cartridge action kinds
  enum class Kind : uint8_t {
    Empty,
    Other,
    Media,
    Resume,
    Random,
    UserCommand,
    DeviceCommand,
  };

  struct Presence {
    String uid;
    uint32_t since = 0;
  };

  // pending command and media pair
  struct PairPending {
    bool active = false;
    String trigger;
    String media;
    String command_uid;
    String command_playlist;
    uint32_t due = 0;
  };

  void reconcile(uint32_t now);
  void onAddition(const String& uid, uint32_t now, const String& other_uid,
                  uint32_t other_since);
  void onRemoval(const String& uid, uint32_t now);
  void processIndividual(const String& uid, Kind kind, const String& playlist,
                         int slot);
  void processPair(uint32_t now);
  void processRemoval(uint32_t now);
  // updates the reader lockout
  void updateLockout();
  // starts the boot cartridge
  void maybeStartupAutostart(uint32_t now);

  bool applyUserCommand(const String& arg, bool pair, const String& trigger);
  bool applyDeviceCommand(const String& arg, bool pair, const String& trigger);
  bool handleResume(const String& uid);
  bool handleRandom(const String& uid);
  bool startMedia(const String& uid, const String& playlist, const String& name,
                  bool random);
  void resumeLast(String& message, bool& ok);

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
  // acknowledges a tag
  void acknowledgeFor(const String& uid, uint32_t now);
  void clearAckIfDone(uint32_t now);

  static String trimCopy(const String& value);
  static String firstWord(const String& value);
  static String accountTail(const String& account);
  static int resolveUser(const String& arg, Registries& registries);
  static int resolveDevice(const String& arg, Registries& registries);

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

  bool begun_ = false;
  bool startup_done_ = false;
  // lockout kind
  uint8_t lockout_kind_ = 0;
  // lockout candidate kind
  uint8_t lockout_candidate_kind_ = 0;
  uint32_t lockout_candidate_since_ = 0;
  uint32_t lockout_candidate_polls_ = 0;
  // startup autostart pending
  bool startup_autostart_pending_ = true;
  uint32_t startup_autostart_deadline_ = 0;
  Presence presence_[2];
  String last_tag_;
  String random_pick_;
  // acknowledged tag
  String ack_uid_;
  bool ack_tracking_ = false;
  bool ack_presence_ = false;
  uint32_t ack_deadline_ = 0;

  PairPending pair_;
  bool removal_pending_ = false;
  String removal_player_;
  uint32_t removal_due_ = 0;
  uint32_t removal_retry_at_ = 0;
  uint32_t removal_deadline_ = 0;

  String last_user_value_;
  String last_device_value_;
  bool user_follow_pending_ = false;
  bool device_follow_pending_ = false;
  uint32_t user_follow_due_ = 0;
  uint32_t device_follow_due_ = 0;
  bool suppress_user_follow_ = false;
  bool suppress_device_follow_ = false;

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

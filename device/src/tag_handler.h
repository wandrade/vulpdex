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

// Plan features 49-58. The tag handler is the application layer above the
// reader: it classifies the published pair, applies the rule table, runs the
// four commands, the pair rule, auto-pause, follow rules and the registration
// hook. It never writes a slot field; TagService owns the unknown-tag add.
class TagHandler : public PlayStopHandler {
 public:
  static constexpr uint32_t kRemovalSettleMs = 1000;
  static constexpr uint32_t kPairSettleMs = 500;
  static constexpr uint32_t kPairOtherAgeMs = 3000;
  static constexpr uint32_t kFollowSettleMs = 1000;

  void begin(LogService& log, ReaderService& reader, SlotStore& slots,
             Registries& registries, SelectionStore& selections,
             PlaybackController& playback, ConfigStore& config,
             NotificationService& notifications, DisplayService& display,
             LedService& led);
  void loop();

  // PlayStopHandler: feature 49 precedence.
  bool playStop(String& message, bool& playing) override;

  // Marked debug hook: run a command as if its cartridge had just been placed.
  bool debugCommand(const String& op, const String& arg, String& message);
  // Same real command path used by a cartridge change. The MQTT bridge calls
  // this so a remote user/device command reuses the selection writers, the
  // notification codes and the follow rules instead of writing NVS directly.
  bool command(const String& op, const String& arg, String& message,
               const String& source);

  String statusJson();

  bool readerAvailable() const;
  bool startupDone() const { return startup_done_; }

 private:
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
  void processFollow(uint32_t now);

  bool applyUserCommand(const String& arg, bool pair, const String& trigger);
  bool applyDeviceCommand(const String& arg, bool pair, const String& trigger);
  bool handleResume(const String& uid);
  bool handleRandom(const String& uid);
  bool startMedia(const String& uid, const String& playlist, const String& name,
                  bool random);
  void resumeLast(String& message, bool& ok);
  void followUser();
  void followDevice();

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
  Presence presence_[2];
  String last_tag_;
  String random_pick_;

  PairPending pair_;
  bool removal_pending_ = false;
  String removal_player_;
  uint32_t removal_due_ = 0;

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

#pragma once

#include <Arduino.h>
#include <Preferences.h>

#include <vector>

#include "buttons.h"
#include "registries.h"
#include "spotify.h"

class ButtonService;
class ConfigStore;
class DisplayService;
class JsonValue;
class LedService;
class LogService;
class NotificationService;
class SelectionStore;
class SlotStore;











// playback controller
class PlaybackController : public DeviceSourceProvider,
                           public PlaybackCommandSink {
 public:
  // poll and job timing
  static constexpr uint32_t kDeviceRefreshMs = 30000;
  static constexpr uint32_t kPollPlayingMs = 2000;
  static constexpr uint32_t kPollExternalMs = 2000;
  static constexpr uint32_t kPollIdleMs = 15000;
  static constexpr uint32_t kSourceWaitMs = 10000;
  static constexpr uint32_t kPlayingWaitMs = 30000;
  static constexpr uint32_t kRecordPlayingMs = 30000;
  static constexpr uint8_t kRepeatMaxAttempts = 3;
  static constexpr uint8_t kVolumeMaxAttempts = 3;
  static constexpr uint8_t kPlayMaxAttempts = 5;

  void begin(LogService& log, NotificationService& notifications,
             ConfigStore& config, Registries& registries,
             SelectionStore& selections, SlotStore& slots,
             DisplayService& display, LedService& led,
             SpotifyClient& spotify);
  void setButtonService(ButtonService* buttons) { buttons_ = buttons; }
  void loop();

  
  bool available() const override;
  void sources(std::vector<String>& out) const override;

  
  bool hasTarget() const override;
  String targetName() const override;
  bool playPause(bool playing) override;
  bool next() override;
  bool previous() override;
  bool restartTrack() override;
  bool volumeStep(float delta) override;
  bool toggleShuffle() override;
  void ensureSelectedDevicePlaying() override;
  // follows the selected user
  void ensureSelectedUserPlaying();
  // applies a selection change
  bool selectionChanged(bool user_changed, bool device_changed,
                        bool start_playback);
  // applies a play mode
  bool setPlayModeNow(uint8_t mode, String& message);
  // requests an immediate poll
  void requestPollNow() { requestImmediatePoll(); }
  // sets the reader lockout
  void setLockout(uint8_t kind, const String& line1, const String& line2);
  void clearLockout();
  bool locked() const override;
  // shows the selected device
  void showPlayingOnSelectedDevice();
  String playbackStateLabel() const override;


  bool playContext(const String& playlist_uri, const String& source_name,
                   uint8_t mode, String& message, long position_ms = 0);
  bool resumeSession(String& message);
  // records the tag time
  void setTagLatencyOrigin(uint32_t ms) { tag_origin_ms_ = ms; }
  bool transferTo(const String& source_name, bool ghost_allowed,
                  String& message);
  bool pausePlayback(String& message);
  bool setVolumeAbsolute(float level, String& message);
  bool setShuffleNow(bool on, String& message);
  bool setRepeatNow(uint8_t value, String& message);
  bool refreshDevicesNow(String& message);
  bool pollNow(String& message);
  void cancelJob(const char* reason);
  void setLastPlayed(const String& player, const String& playlist);
  // resets the user token
  void pokeUserToken();
  // clears the lost request
  void workerRecovered();

  
  
  bool userPlayer(const String& account, const String& label, String& name,
                  bool& online) const;
  bool selectedUserPlayer(String& name, bool& online) const;
  bool selectedDeviceSource(String& source) const;
  // checks for a selected device
  bool deviceSelected() const;
  String selectedDeviceUnavailable() const;
  bool realPlaying(String& player) const;
  bool playingToSelectedDevice(String& player) const;
  bool userPlayerPlaying() const;
  bool deviceAvailable(const String& name) const;
  bool pauseDeviceByName(const String& name, String& message);

  String statusJson();
  // appends status json
  void appendStatusJson(String& out);
  bool debugCommand(const JsonValue* root, String& message);

  bool playing() const;

  
  
  // playback state revision
  uint32_t stateRevision() const { return state_revision_; }

 private:
  enum class JobKind : uint8_t { None, Play, Transfer };
  enum class JobStep : uint8_t {
    Idle = 0,
    PauseOthers,
    PauseOthersResult,
    PauseOtherResult,
    StartTransfer,
    TransferResult,
    WaitSource,
    WaitSourceResult,
    StartShuffle,
    ShuffleResult,
    StartPlay,
    PlayResult,
    WaitPlaying,
    WaitPlayingResult,
  };

  struct Job {
    JobKind kind = JobKind::None;
    JobStep step = JobStep::Idle;
    String playlist;
    String source_name;
    String target_id;
    String target_name;
    uint8_t mode = 0;
    long position_ms = 0;
    uint32_t deadline = 0;
    uint32_t next_ms = 0;
    bool ghost = false;
    // play fast-path marks
    bool fast = false;
    bool fast_fallback = false;
    bool play_sent = false;
    bool shuffle_sent = false;
    uint8_t play_attempts = 0;
    uint32_t gen = 0;
    uint32_t tag_ms = 0;
    uint32_t command_ms = 0;
    uint32_t result_ms = 0;
  };

  struct Target {
    bool found = false;
    bool online = false;
    bool restricted = false;
    String name;
    String id;
    String source;
  };

  // sends queued commands
  void maybeSendUserCommands();
  bool userIntentPending() const;
  void onTransportResult(bool ok);
  uint32_t pollIntervalMs() const;
  void flushDeferredWrites();

  void syncActiveUserToken();
  void tickJobs();
  void detectTargetChange();
  void maybeRefreshDevices();
  void maybePoll();
  void requestImmediatePoll();
  // shows transient status
  void showTransientStatus(uint8_t kind, const String& text,
                           uint32_t timeout_ms);
  void clearTransientStatus(uint8_t kind);
  void expireTransientStatus(uint32_t now);
  // moves the session to the target
  bool moveSessionToSelectedDevice();
  // follows the selected user
  bool followSelectedUser(String& message);
  void latchPendingTransfer(const String& id, const String& name);
  void maybeSendPendingTransfer();
  String selectedUserDisplayLabel() const;
  String selectedDeviceDisplayLabel() const;
  // reverts the repeat state
  void revertRepeatFromPlayer();
  void maybeSendVolumeStep();
  void maybePushRepeat();
  void maybePushShuffle();
  void maybeAuthNotice();
  void maybeHealth();
  void handleSpotifyResult(const SpotifyResult& result);
  void onDevices(const SpotifyResult& result);
  void onPlayer(const SpotifyResult& result);
  void onPlaylistName(const SpotifyResult& result);
  void onCommand(const SpotifyResult& result);
  void onJobCommand(const SpotifyResult& result);
  void advanceJobAfterPlayer(const SpotifyPlayerState& state);
  // resolves the command device
  String commandDeviceId() const;
  String commandDeviceName(const String& id) const;
  void logCommandRoute(const char* op, const String& id) const;
  // external cartridge name
  void syncExternalCartridge(const SpotifyPlayerState& state);
  void maybeFetchContextName();
  void applyExternalCartridge(const String& name);

  bool requestDevices();
  bool requestPlayer();
  bool requestTransfer(const String& device_id, bool play);
  bool requestPlayContext(const String& device_id, const String& uri);
  bool requestPlayContextAt(const String& device_id, const String& uri,
                            long position_ms);
  bool requestResume(const String& device_id);
  bool requestPause(const String& device_id);
  bool requestNext(const String& device_id);
  bool requestPrevious(const String& device_id);
  bool requestSeek(const String& device_id, int position_ms);
  bool requestVolume(const String& device_id, int percent);
  bool requestShuffle(const String& device_id, bool on);
  bool requestRepeat(const String& device_id, const String& state);

  void applyPlayerState(const SpotifyPlayerState& state);
  // updates the display split
  void updateActiveDisplayDevice();
  // stores the reported volume
  void adoptVolume(int percent);
  void recordTick();
  void finishJob();
  void failSource();
  bool rateLimited(uint32_t now) const;
  void noteRateLimit(int retry_after);
  Target resolveTarget() const;
  // checks the selected device
  bool selectionAllowsPlayer(const String& name, String& message) const;
  bool deviceByName(const String& name, SpotifyDeviceInfo& out,
                    bool* online = nullptr) const;
  bool deviceIdByName(const String& name, String& id) const;
  // returns the transport device
  String transportDeviceId() const;
  void noteTagCommand(uint32_t tag_ms);
  void noteCommandResult(uint32_t result_ms);
  void noteTagPlaying(uint32_t tag_ms);
  bool userDevice(const String& account, const String& label,
                  SpotifyDeviceInfo& out) const;
  void rememberDevice(const SpotifyDeviceInfo& device);
  void loadLastPlayed();
  void saveLastPlayed();
  bool targetOnline() const;
  bool commandDeviceAvailable() const;
  // defers without a target
  bool deferPushWithoutTarget(const char* label, uint8_t& stage,
                              uint32_t& retry_ms, bool& logged);

  LogService* log_ = nullptr;
  NotificationService* notifications_ = nullptr;
  ConfigStore* config_ = nullptr;
  Registries* registries_ = nullptr;
  SelectionStore* selections_ = nullptr;
  SlotStore* slots_ = nullptr;
  DisplayService* display_ = nullptr;
  LedService* led_ = nullptr;
  SpotifyClient* spotify_ = nullptr;
  ButtonService* buttons_ = nullptr;

  bool begun_ = false;
  std::vector<SpotifyDeviceInfo> devices_;
  bool devices_valid_ = false;
  uint32_t devices_last_ms_ = 0;
  bool devices_due_ = true;
  String devices_error_;

  struct CachedId {
    String norm;
    String id;
  };
  std::vector<CachedId> id_cache_;

  Target target_;
  String target_key_;

  SpotifyPlayerState current_;
  bool have_polled_ = false;
  uint32_t last_poll_ms_ = 0;
  String last_user_token_;
  int last_user_slot_ = -1;
  String poll_error_;
  bool real_state_seen_ = false;
  bool last_real_playing_ = false;

  // external cartridge state
  String external_context_uri_;
  String external_context_name_;
  String external_cartridge_name_;
  bool external_context_pending_ = false;
  bool external_context_failed_ = false;
  bool external_context_playing_ = false;
  uint32_t external_context_retry_ms_ = 0;

  uint32_t next_allowed_ms_ = 0;
  bool rate_limit_notified_ = false;

  // transport failure backoff
  uint32_t transport_fail_streak_ = 0;
  uint32_t next_poll_ms_ = 0;
  bool time_synced_seen_ = false;
  // startup sync pending
  bool startup_sync_pending_ = true;

  // latched user intents
  bool pending_pause_ = false;
  bool pending_resume_ = false;
  bool pending_next_ = false;
  bool pending_previous_ = false;
  bool pending_restart_ = false;
  // command generation
  uint32_t command_gen_ = 0;
  bool startup_login_status_ = false;
  // transient status kind
  uint8_t status_kind_ = 0;
  uint32_t status_until_ms_ = 0;
  // suppresses one transfer
  bool suppress_target_transfer_once_ = false;
  // lockout kind
  uint8_t lockout_kind_ = 0;
  String lockout_line1_;
  String lockout_line2_;
  String lockout_message_;
  // latched transfer
  bool pending_transfer_ = false;
  String pending_transfer_id_;
  String pending_transfer_name_;
  uint32_t pending_transfer_retry_ms_ = 0;
  String pending_pause_id_;

  bool request_pending_ = false;
  SpotifyOp request_op_ = SpotifyOp::None;
  SpotifyOp last_result_op_ = SpotifyOp::None;
  bool last_result_ok_ = false;
  String last_result_error_;
  uint32_t last_result_ms_ = 0;

  Job job_;

  bool record_pending_ = false;
  String record_device_name_;
  String record_device_id_;
  String record_playlist_;
  uint32_t record_started_ms_ = 0;
  uint32_t record_confirmed_ms_ = 0;
  bool record_done_ = false;

  String last_player_;
  String last_playlist_;
  uint32_t last_recorded_ms_ = 0;

  bool volume_step_pending_ = false;
  uint32_t volume_step_retry_ms_ = 0;
  int volume_step_percent_ = 0;
  uint8_t volume_step_attempts_ = 0;
  bool volume_inflight_step_ = false;
  bool repeat_push_pending_ = false;
  uint32_t repeat_push_retry_ms_ = 0;
  uint8_t repeat_push_attempts_ = 0;
  bool shuffle_push_pending_ = false;
  bool shuffle_push_from_config_ = false;
  uint8_t shuffle_pending_mode_ = 0;
  // shuffle state
  uint8_t shuffle_state_ = 0;
  bool shuffle_toggle_pending_ = false;
  uint8_t shuffle_toggle_state_ = 0;
  uint32_t shuffle_toggle_until_ = 0;
  uint32_t shuffle_retry_ms_ = 0;
  // no-target backoff
  uint8_t repeat_push_no_target_stage_ = 0;
  uint32_t repeat_push_no_target_retry_ms_ = 0;
  bool repeat_push_no_target_logged_ = false;
  uint8_t shuffle_no_target_stage_ = 0;
  uint32_t shuffle_no_target_retry_ms_ = 0;
  bool shuffle_no_target_logged_ = false;
  uint8_t last_repeat_ = 0;
  uint8_t last_mode_ = 0;

  // deferred nvs writes
  bool save_record_pending_ = false;
  bool volume_save_pending_ = false;

  bool auth_notified_ = false;
  bool transport_ok_ = true;
  bool health_applied_ = false;
  bool health_unreachable_ = false;
  bool health_token_ = false;
  String last_error_;

  Preferences last_prefs_;
  bool last_nvs_ = false;

  uint32_t device_refreshes_ = 0;
  uint32_t polls_ = 0;
  uint32_t transfers_ = 0;
  uint32_t plays_ = 0;
  uint32_t source_failures_ = 0;
  uint32_t volume_pushes_ = 0;
  uint32_t rate_limit_events_ = 0;
  uint32_t last_job_started_ms_ = 0;
  uint32_t state_revision_ = 0;
  // tag latency marks
  uint32_t tag_origin_ms_ = 0;
  uint32_t pending_resume_tag_ms_ = 0;
  uint32_t last_tag_to_command_ms_ = 0;
  uint32_t last_command_to_result_ms_ = 0;
  uint32_t last_tag_to_playing_ms_ = 0;
  uint32_t latency_samples_ = 0;
  uint32_t poll_cancels_ = 0;
  bool poll_cancel_logged_ = false;
};

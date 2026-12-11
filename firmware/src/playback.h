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











// playback controller for the selected spotify device
class PlaybackController : public DeviceSourceProvider,
                           public PlaybackCommandSink {
 public:
  // timing constants for polling and job waits
  static constexpr uint32_t kDeviceRefreshMs = 30000;
  static constexpr uint32_t kPollPlayingMs = 5000;
  static constexpr uint32_t kPollExternalMs = 5000;
  static constexpr uint32_t kPollIdleMs = 30000;
  static constexpr uint32_t kSourceWaitMs = 10000;
  static constexpr uint32_t kPlayingWaitMs = 30000;
  static constexpr uint32_t kRecordPlayingMs = 30000;
  static constexpr uint8_t kRepeatMaxAttempts = 3;
  static constexpr uint8_t kVolumeMaxAttempts = 3;
  static constexpr uint8_t kPlayMaxAttempts = 5;

  // wire up the controller with its services
  void begin(LogService& log, NotificationService& notifications,
             ConfigStore& config, Registries& registries,
             SelectionStore& selections, SlotStore& slots,
             DisplayService& display, LedService& led,
             SpotifyClient& spotify);
  void setButtonService(ButtonService* buttons) { buttons_ = buttons; }
  void loop();

  
  // device source provider interface
  bool available() const override;
  void sources(std::vector<String>& out) const override;

  
  // transport and target commands
  bool hasTarget() const override;
  String targetName() const override;
  bool playPause(bool playing) override;
  bool next() override;
  bool previous() override;
  bool restartTrack() override;
  bool volumeStep(float delta) override;
  bool toggleShuffle() override;
  void ensureSelectedDevicePlaying() override;
  // after the user menu closes, move playback to the selected user's player
  void ensureSelectedUserPlaying();
  // shared selection-change path for menu commits, tags, cartridges and web
  // writes. Returns true when a play or transfer command was queued/latched.
  bool selectionChanged(bool user_changed, bool device_changed,
                        bool start_playback);
  // apply a play-mode change (0 normal, 1 random) through the same optimistic
  // state used by the Random button
  bool setPlayModeNow(uint8_t mode, String& message);
  // ask for a player poll on the next loop pass, from any task
  void requestPollNow() { requestImmediatePoll(); }
  // reader lockout: freeze every playback action while two same-kind tags sit
  // on the reader. Diagnostics, polling and OTA stay available.
  void setLockout(uint8_t kind, const String& line1, const String& line2);
  void clearLockout();
  bool locked() const override;
  // show the selected device on line two after an automatic boot start
  void showPlayingOnSelectedDevice();
  String playbackStateLabel() const override;


  // high level playback requests
  bool playContext(const String& playlist_uri, const String& source_name,
                   uint8_t mode, String& message, long position_ms = 0);
  bool resumeSession(String& message);
  // record the tag publish time for latency counters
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
  // force the selected per-user token to be re-read after a login
  void pokeUserToken();
  // clear a request that was lost when the Spotify worker was recreated
  void workerRecovered();

  
  
  // player and device lookups
  bool userPlayer(const String& account, const String& label, String& name,
                  bool& online) const;
  bool selectedUserPlayer(String& name, bool& online) const;
  bool selectedDeviceSource(String& source) const;
  // true when the owner has selected a device slot (even offline/missing)
  bool deviceSelected() const;
  // device.unavailable message for the selected device
  String selectedDeviceUnavailable() const;
  bool realPlaying(String& player) const;
  bool playingToSelectedDevice(String& player) const;
  bool userPlayerPlaying() const;
  bool deviceAvailable(const String& name) const;
  bool pauseDeviceByName(const String& name, String& message);

  // status and debug entry points
  String statusJson();
  // append the same status object to an existing json buffer to avoid a
  // second multi-kilobyte temporary on the mqtt publish path
  void appendStatusJson(String& out);
  bool debugCommand(const JsonValue* root, String& message);

  // true when spotify reports playback
  bool playing() const;

  
  
  // bumped whenever playback state changes
  uint32_t stateRevision() const { return state_revision_; }

 private:
  // background job state machine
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

  // pending play or transfer job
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
    // one-call play fast path and its latency marks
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

  // resolved target player
  struct Target {
    bool found = false;
    bool online = false;
    bool restricted = false;
    String name;
    String id;
    String source;
  };

  // playback and transport commands queued for free slots
  void maybeSendUserCommands();
  bool userIntentPending() const;
  void onTransportResult(bool ok);
  uint32_t pollIntervalMs() const;
  // true when the next player poll was asked for by a state change
  bool poll_from_change_ = false;
  void flushDeferredWrites();

  // periodic work driven by loop
  void syncActiveUserToken();
  void tickJobs();
  void detectTargetChange();
  void maybeRefreshDevices();
  void maybePoll();
  // pull player state immediately instead of waiting for the next interval
  void requestImmediatePoll();
  // transient line-two command status shared by start/stop and follows
  void showTransientStatus(uint8_t kind, const String& text,
                           uint32_t timeout_ms);
  void clearTransientStatus(uint8_t kind);
  void expireTransientStatus(uint32_t now);
  // move the active session to the selected device, latching while busy
  bool moveSessionToSelectedDevice();
  // move playback to the selected user's player using the current context
  bool followSelectedUser(String& message);
  void latchPendingTransfer(const String& id, const String& name);
  void maybeSendPendingTransfer();
  String selectedUserDisplayLabel() const;
  String selectedDeviceDisplayLabel() const;
  // put the repeat icon back on the player's real repeat state
  void revertRepeatFromPlayer();
  void maybeSendVolumeStep();
  void maybePushRepeat();
  void maybePushShuffle();
  void maybeAuthNotice();
  void maybeHealth();
  // spotify result handlers
  void handleSpotifyResult(const SpotifyResult& result);
  void onDevices(const SpotifyResult& result);
  void onPlayer(const SpotifyResult& result);
  void onPlaylistName(const SpotifyResult& result);
  void onCommand(const SpotifyResult& result);
  void onJobCommand(const SpotifyResult& result);
  void advanceJobAfterPlayer(const SpotifyPlayerState& state);
  // resolve the device that should receive transport and setting commands
  String commandDeviceId() const;
  String commandDeviceName(const String& id) const;
  void logCommandRoute(const char* op, const String& id) const;
  // external playback cartridge name for the seasonal led pattern
  void syncExternalCartridge(const SpotifyPlayerState& state);
  void maybeFetchContextName();
  void applyExternalCartridge(const String& name);

  // start a spotify request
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

  // apply polled state and job bookkeeping
  void applyPlayerState(const SpotifyPlayerState& state);
  // re-evaluate the two-device split from the last known player state
  void updateActiveDisplayDevice();
  // store the device-reported volume; negative means no valid reading
  void adoptVolume(int percent);
  void recordTick();
  void finishJob();
  void failSource();
  bool rateLimited(uint32_t now) const;
  void noteRateLimit(int retry_after);
  Target resolveTarget() const;
  // enforce the owner's device selection: when a device is selected, only that
  // source may receive a command. Returns false with a device.unavailable
  // message for any other player.
  bool selectionAllowsPlayer(const String& name, String& message) const;
  bool deviceByName(const String& name, SpotifyDeviceInfo& out,
                    bool* online = nullptr) const;
  bool deviceIdByName(const String& name, String& id) const;
  // device id to use for transport commands: active player when it matches
  String transportDeviceId() const;
  // record the latency counters for the current intent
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
  // hold a pending push while no target exists; log once per episode
  bool deferPushWithoutTarget(const char* label, uint8_t& stage,
                              uint32_t& retry_ms, bool& logged);

  // services used by the controller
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

  // controller and device list state
  bool begun_ = false;
  std::vector<SpotifyDeviceInfo> devices_;
  bool devices_valid_ = false;
  uint32_t devices_last_ms_ = 0;
  bool devices_due_ = true;
  String devices_error_;

  // remembered device ids and the active target
  struct CachedId {
    String norm;
    String id;
  };
  std::vector<CachedId> id_cache_;

  Target target_;
  String target_key_;

  // last polled player state
  SpotifyPlayerState current_;
  bool have_polled_ = false;
  uint32_t last_poll_ms_ = 0;
  String last_user_token_;
  int last_user_slot_ = -1;
  String poll_error_;
  bool real_state_seen_ = false;
  bool last_real_playing_ = false;

  // external playback context -> seasonal cartridge name
  String external_context_uri_;
  String external_context_name_;
  String external_cartridge_name_;
  bool external_context_pending_ = false;
  bool external_context_failed_ = false;
  bool external_context_playing_ = false;
  uint32_t external_context_retry_ms_ = 0;

  // rate limit backoff
  uint32_t next_allowed_ms_ = 0;
  bool rate_limit_notified_ = false;

  // transport failure backoff (2.5 s -> 30/60/120 s)
  uint32_t transport_fail_streak_ = 0;
  uint32_t next_poll_ms_ = 0;
  bool time_synced_seen_ = false;
  // one-shot startup refresh of devices, player and selection token
  bool startup_sync_pending_ = true;

  // latched user intentions, retried until the worker accepts them
  bool pending_pause_ = false;
  bool pending_resume_ = false;
  bool pending_next_ = false;
  bool pending_previous_ = false;
  bool pending_restart_ = false;
  // every play/stop intent bumps this; stale job steps and results are dropped
  uint32_t command_gen_ = 0;
  bool startup_login_status_ = false;
  // transient command status on line two: 0 none, 1 start, 2 stop,
  // 3 "Playing on <device>", 4 "Playing as <user>"
  uint8_t status_kind_ = 0;
  uint32_t status_until_ms_ = 0;
  // one-shot guard so a selection refresh does not start a second transfer
  bool suppress_target_transfer_once_ = false;
  // reader lockout kind (0 none, 1 media, 2 user, 3 device)
  uint8_t lockout_kind_ = 0;
  String lockout_line1_;
  String lockout_line2_;
  String lockout_message_;
  // a transfer that could not be queued yet; retried until sent or reselected
  bool pending_transfer_ = false;
  String pending_transfer_id_;
  String pending_transfer_name_;
  uint32_t pending_transfer_retry_ms_ = 0;
  String pending_pause_id_;

  // shared request state
  bool request_pending_ = false;
  SpotifyOp request_op_ = SpotifyOp::None;
  SpotifyOp last_result_op_ = SpotifyOp::None;
  bool last_result_ok_ = false;
  String last_result_error_;
  uint32_t last_result_ms_ = 0;

  // job in progress
  Job job_;

  // last played recording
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

  // pending volume, repeat and shuffle pushes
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
  // 0 = off, 1 = shuffle
  uint8_t shuffle_state_ = 0;
  bool shuffle_toggle_pending_ = false;
  uint8_t shuffle_toggle_state_ = 0;
  uint32_t shuffle_toggle_until_ = 0;
  uint32_t shuffle_retry_ms_ = 0;
  // per-episode backoff and one-shot logging while no target is available
  uint8_t repeat_push_no_target_stage_ = 0;
  uint32_t repeat_push_no_target_retry_ms_ = 0;
  bool repeat_push_no_target_logged_ = false;
  uint8_t shuffle_no_target_stage_ = 0;
  uint32_t shuffle_no_target_retry_ms_ = 0;
  bool shuffle_no_target_logged_ = false;
  uint8_t last_repeat_ = 0;
  uint8_t last_mode_ = 0;

  // deferred writes that must not run under the shared lock
  bool save_record_pending_ = false;
  bool volume_save_pending_ = false;

  // auth and transport health
  bool auth_notified_ = false;
  bool transport_ok_ = true;
  bool health_applied_ = false;
  bool health_unreachable_ = false;
  bool health_token_ = false;
  String last_error_;

  // last played storage
  Preferences last_prefs_;
  bool last_nvs_ = false;

  // counters for status output
  uint32_t device_refreshes_ = 0;
  uint32_t polls_ = 0;
  uint32_t transfers_ = 0;
  uint32_t plays_ = 0;
  uint32_t source_failures_ = 0;
  uint32_t volume_pushes_ = 0;
  uint32_t rate_limit_events_ = 0;
  uint32_t last_job_started_ms_ = 0;
  uint32_t state_revision_ = 0;
  // latency instrumentation raised by the tag path
  uint32_t tag_origin_ms_ = 0;
  uint32_t pending_resume_tag_ms_ = 0;
  uint32_t last_tag_to_command_ms_ = 0;
  uint32_t last_command_to_result_ms_ = 0;
  uint32_t last_tag_to_playing_ms_ = 0;
  uint32_t latency_samples_ = 0;
  uint32_t poll_cancels_ = 0;
  bool poll_cancel_logged_ = false;
};

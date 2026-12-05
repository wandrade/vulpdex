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

// Phase 7: playback controller.
//
// Implements the two Phase 2/5 seams at once:
//   * DeviceSourceProvider - the Spotify device list feeds the Registries
//     union, sticky numbers and offline retention.
//   * PlaybackCommandSink  - the buttons' play/pause/next/previous/volume.
//
// All Spotify I/O is asynchronous: SpotifyClient runs it in a worker task and
// this controller keeps the state machines. A request that takes 75 s in a
// stalled connect therefore cannot starve the reader, display or web server.
class PlaybackController : public DeviceSourceProvider,
                           public PlaybackCommandSink {
 public:
  static constexpr uint32_t kDeviceRefreshMs = 30000;
  static constexpr uint32_t kPollPlayingMs = 2500;
  static constexpr uint32_t kPollIdleMs = 30000;
  static constexpr uint32_t kSourceWaitMs = 10000;
  static constexpr uint32_t kPlayingWaitMs = 30000;
  static constexpr uint32_t kRecordPlayingMs = 30000;
  static constexpr uint32_t kExternalGuardMs = 1500;
  static constexpr float kExternalThreshold = 0.02f;

  void begin(LogService& log, NotificationService& notifications,
             ConfigStore& config, Registries& registries,
             SelectionStore& selections, DisplayService& display,
             LedService& led, SpotifyClient& spotify);
  void setButtonService(ButtonService* buttons) { buttons_ = buttons; }
  void loop();

  // DeviceSourceProvider.
  bool available() const override;
  void sources(std::vector<String>& out) const override;

  // PlaybackCommandSink.
  bool hasTarget() const override;
  String targetName() const override;
  bool playPause(bool playing) override;
  bool next() override;
  bool previous() override;
  bool volumeStep(float delta) override;
  // Physical Like button. Optimistic and queued through the Spotify worker.
  bool toggleLike() override;

  // REST like control. Returns true when the toggle was accepted, even though
  // the Spotify write is asynchronous. On false, error explains why.
  bool toggleLike(String& error);
  bool liked() const { return liked_; }
  bool likeKnown() const { return like_known_; }
  bool likeSupported() const {
    return current_.valid && current_.item_type == "track" &&
           current_.track_id.length() > 0;
  }
  String trackId() const { return current_.track_id; }
  String trackName() const { return current_.track_name; }
  String likeError() const { return like_error_; }

  // Phase 8 primitives, also driven by the marked debug endpoint.
  bool playContext(const String& playlist_uri, const String& source_name,
                   uint8_t mode, String& message, long position_ms = 0);
  bool resumeSession(String& message);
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

  // Phase 8 queries used by the tag handler and the Play/Stop precedence.
  // userPlayer() resolves an account/label pair to a Spotify Connect device.
  bool userPlayer(const String& account, const String& label, String& name,
                  bool& online) const;
  bool selectedUserPlayer(String& name, bool& online) const;
  bool selectedDeviceSource(String& source) const;
  bool realPlaying(String& player) const;
  bool playingToSelectedDevice(String& player) const;
  bool userPlayerPlaying() const;
  bool deviceAvailable(const String& name) const;
  bool pauseDeviceByName(const String& name, String& message);

  String statusJson();
  bool debugCommand(const JsonValue* root, String& message);
  // Last polled real playing state, for the credential-free health block.
  bool playing() const { return last_real_playing_; }

  // Monotonic change counter bumped by player polls, target/device changes and
  // command results. The MQTT bridge uses it as the state change hook.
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
  };

  struct Target {
    bool found = false;
    bool online = false;
    bool restricted = false;
    String name;
    String id;
    String source;
  };

  void syncActiveUserToken();
  void tickJobs();
  void detectTargetChange();
  void maybeRefreshDevices();
  void maybePoll();
  void maybeLike();
  void onLike(const SpotifyResult& result);
  bool requestLikeCheck(const String& track_id);
  bool requestSetLike(const String& track_id, bool liked);
  void resetLikeState();
  void maybeSendVolumeStep();
  void maybePushVolume();
  void maybePushRepeat();
  void maybePushShuffle();
  void maybeAuthNotice();
  void maybeHealth();
  void handleSpotifyResult(const SpotifyResult& result);
  void onDevices(const SpotifyResult& result);
  void onPlayer(const SpotifyResult& result);
  void onCommand(const SpotifyResult& result);
  void onJobCommand(const SpotifyResult& result);
  void advanceJobAfterPlayer(const SpotifyPlayerState& state);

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
  bool requestVolume(const String& device_id, int percent);
  bool requestShuffle(const String& device_id, bool on);
  bool requestRepeat(const String& device_id, const String& state);
  bool requestPending() const { return request_pending_; }

  void applyPlayerState(const SpotifyPlayerState& state);
  void recordTick();
  void finishJob();
  void failSource();
  bool rateLimited(uint32_t now) const;
  void noteRateLimit(int retry_after);
  Target resolveTarget() const;
  bool deviceByName(const String& name, SpotifyDeviceInfo& out,
                    bool* online = nullptr) const;
  bool deviceIdByName(const String& name, String& id) const;
  bool userDevice(const String& account, const String& label,
                  SpotifyDeviceInfo& out) const;
  void rememberDevice(const SpotifyDeviceInfo& device);
  void loadLastPlayed();
  void saveLastPlayed();
  bool targetOnline() const;

  LogService* log_ = nullptr;
  NotificationService* notifications_ = nullptr;
  ConfigStore* config_ = nullptr;
  Registries* registries_ = nullptr;
  SelectionStore* selections_ = nullptr;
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

  uint32_t next_allowed_ms_ = 0;
  bool rate_limit_notified_ = false;

  bool request_pending_ = false;
  SpotifyOp request_op_ = SpotifyOp::None;
  bool liked_ = false;
  bool like_known_ = false;
  bool like_request_active_ = false;
  bool like_toggle_queued_ = false;
  bool like_inflight_target_ = false;
  String like_track_id_;
  String like_error_;
  uint32_t like_retry_ms_ = 0;
  SpotifyOp last_result_op_ = SpotifyOp::None;
  bool last_result_ok_ = false;
  String last_result_error_;
  uint32_t last_result_ms_ = 0;

  Job job_;
  bool job_pause_other_sent_ = false;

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

  bool volume_push_pending_ = false;
  uint32_t last_volume_command_ms_ = 0;
  uint32_t volume_push_retry_ms_ = 0;
  bool volume_step_pending_ = false;
  int volume_step_percent_ = 0;
  bool repeat_push_pending_ = false;
  uint32_t repeat_push_retry_ms_ = 0;
  uint32_t shuffle_retry_ms_ = 0;
  uint8_t last_repeat_ = 0;
  uint8_t last_mode_ = 0;

  bool auth_notified_ = false;
  bool transport_ok_ = true;
  String last_error_;

  Preferences last_prefs_;
  bool last_nvs_ = false;

  uint32_t device_refreshes_ = 0;
  uint32_t polls_ = 0;
  uint32_t transfers_ = 0;
  uint32_t plays_ = 0;
  uint32_t source_failures_ = 0;
  uint32_t volume_pushes_ = 0;
  uint32_t volume_adoptions_ = 0;
  uint32_t rate_limit_events_ = 0;
  uint32_t last_job_started_ms_ = 0;
  uint32_t state_revision_ = 0;
};

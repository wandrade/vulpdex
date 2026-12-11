#pragma once

#include <Arduino.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <WiFiClientSecure.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <new>
#include <stdlib.h>
#include <vector>

class LogService;


// a spotify connect device from the web api
struct SpotifyDeviceInfo {
  String id;
  String name;
  String type;
  bool active = false;
  bool restricted = false;
  int volume_percent = -1;
};



// current playback state for the active device
struct SpotifyPlayerState {
  bool valid = false;
  bool playing = false;
  String device_id;
  String device_name;
  int volume_percent = -1;
  String context_uri;
  String track_name;
  String artist_name;
  long progress_ms = 0;
  long duration_ms = 0;
  bool shuffle = false;
  String repeat;  
};

// work items handled by the spotify worker
enum class SpotifyOp : uint8_t {
  None = 0,
  FetchDevices,
  FetchPlayer,
  FetchPlaylistName,
  Test,
  Transfer,
  PlayContext,
  Resume,
  Pause,
  Next,
  Previous,
  Seek,
  SetVolume,
  SetShuffle,
  SetRepeat,
  Authorize,
};

// outcome of a completed spotify operation
struct SpotifyResult {
  SpotifyOp op = SpotifyOp::None;
  bool ok = false;
  // true when the last request in this operation reached the server
  bool transport = false;
  // true when this operation actually attempted a network request
  bool attempted = false;
  int status = 0;
  int retry_after = 0;
  // wall time spent in the worker for this operation
  uint32_t duration_ms = 0;
  // timing breakdown: queue wait, HTTP exchange, and the moment the worker
  // finished so the owner loop can measure how long the apply waited
  uint32_t queue_ms = 0;
  uint32_t http_ms = 0;
  uint32_t ready_ms = 0;
  // true when the request came from a state change rather than a timer
  bool from_change = false;
  // generation of the authorize request this result belongs to
  uint32_t seq = 0;
  String error;
  std::vector<SpotifyDeviceInfo> devices;
  SpotifyPlayerState player;
  // context uri a FetchPlaylistName result belongs to
  String context_uri;
  String account;
  String display_name;
  String refresh_token;
  String scopes;
};













// background client that serializes spotify api calls
class SpotifyClient {
 public:
  void begin(LogService& log);

  // the owner loop can hand the MQTT bridge's publish buffer back to the
  // system while a Spotify TLS handshake is tight on contiguous memory
  using MemoryReleaseHook = bool (*)(uint32_t wait_ms, void* ctx);
  void setMemoryReleaseHook(MemoryReleaseHook hook, void* ctx) {
    memory_release_hook_ = hook;
    memory_release_ctx_ = ctx;
  }
  // a rate-limited TLS allocation recovery restart requested by the worker
  bool takeRestartRequest();

  bool configured() const { return configured_; }

  bool appCredentialsSet() const;
  bool busy() const;
  bool hasToken() const;
  // true when any refresh token (user or app) can start a session
  bool hasSessionToken() const;
  bool authRejected() const;
  bool authPending() const;
  // true when the last request reached the server over TLS
  bool transportHealthy() const;
  // set by the owner loop once NTP has produced a wall clock
  void setTimeSynced(bool synced);
  bool timeSynced() const;
  String lastError() const;
  int lastStatus() const;

  uint32_t workerStackFree() const;
  uint32_t workerStackSize() const { return 16384; }
  // debug: whether a TLS session is currently held on the heap
  bool apiTlsConnected() { return api_client_.connected() != 0; }
  bool accountsTlsConnected() { return accounts_client_.connected() != 0; }
  // last worker operation duration and cancelled periodic polls
  uint32_t lastOpMs() const { return last_op_ms_; }
  uint32_t pollsCancelled() const { return polls_cancelled_; }
  // supervisor hooks: true when a job has exceeded its bounded run time
  bool workerStalled(uint32_t now_ms) const;
  bool workerRecover(const char* reason);
  // ask the worker (never the caller) to release TLS clients, HTTP buffers
  // and DNS caches under memory pressure
  void requestDropCaches();
  bool cachesDropped() const { return caches_dropped_; }
  // ask the worker to drop a queued periodic poll for a user command
  void cancelPendingPoll() { cancel_poll_ = true; }

  bool loadCredentials();
  
  
  // persist app credentials and a refresh token
  bool saveCredentials(const String& client_id, const String& client_secret,
                       const String& refresh_token, String& error);

  
  // build json for the config and state endpoints
  String configJson() const;
  String stateJson() const;

  
  
  // queue read and test operations
  bool startFetchDevices();
  bool startFetchPlayer();
  bool startFetchPlaylistName(const String& context_uri);
  bool startTest();
  // queue player commands
  bool startTransfer(const String& device_id, bool play);
  bool startPlayContext(const String& device_id, const String& context_uri);
  bool startPlayContextAt(const String& device_id, const String& context_uri,
                          long position_ms);
  bool startResume(const String& device_id);
  bool startPause(const String& device_id);
  bool startNext(const String& device_id);
  bool startPrevious(const String& device_id);
  bool startSeek(const String& device_id, int position_ms);
  bool startSetVolume(const String& device_id, int percent);
  bool startSetShuffle(const String& device_id, bool on);
  bool startSetRepeat(const String& device_id, const String& state);
  // tag the next queued request as caused by a state change, not a timer
  void setNextChange(bool change) { next_from_change_ = change; }




  // queue an authorization code exchange
  bool startAuthorize(const String& code, const String& verifier,
                      const String& redirect_uri);
  // collect a finished result without blocking
  bool takeAuthorizationResult(SpotifyResult& out, uint32_t timeout_ms);
  bool takeResult(SpotifyResult& out);

  // build json for the config and state endpoints  
  // login callback redirect
  static constexpr const char* kRedirectUri =
      "https://wandrade.github.io/jukify/spotify-callback.html";
  bool beginAuthorization(const String& device_url, String& url, String& error);
  bool validateAuthorizationState(const String& state, String& device_url,
                                  String& error);
  String authorizationVerifier();
  void clearAuthorization();
  
  
  // switch the refresh token used for sessions
  void setActiveRefreshToken(const String& token, const String& label);

  
  // debug helpers for auth and network failures
  void debugExpireToken();
  void debugForceRateLimit(int seconds);
  // synthetic server error for the 5xx fault test (one request)
  void debugForceServerError(int code);
  // fault test: hold the next job past the supervisor stall bound
  void debugForceWorkerStall(uint32_t ms);
  bool debugSetHostIp(const String& host, const String& ip);
  void resetAuthFailure();

 private:
  // refresh, retry and dns cache intervals
  static constexpr uint32_t kEarlyRefreshMs = 60000;
  static constexpr uint32_t kAuthRetryMs = 60000;
  static constexpr uint32_t kNetworkRetryMs = 30000;
  static constexpr uint32_t kHostCacheMs = 600000;
  // release the api keep-alive only after a long idle gap: keeping one session
  // across the playing poll interval avoids repeated TLS handshakes that
  // fragment the largest free block. A token refresh releases it explicitly.
  static constexpr uint32_t kApiIdleCloseMs = 10000;

  // raw http result
  struct Result {
    bool transport = false;
    bool attempted = false;
    int status = 0;
    int retry_after = 0;
    String body;
    String error;
  };

  // queued operation with its arguments
  struct Job {
    SpotifyOp op = SpotifyOp::None;
    String a;
    String b;
    String c;
    int number = 0;
    bool flag = false;
    uint32_t seq = 0;
    uint32_t queued_ms = 0;
    bool from_change = false;

    // jobs are allocated with malloc plus placement construction; the
    // matching delete frees with free()
    static void operator delete(void* ptr) noexcept { free(ptr); }
  };

  // status snapshot published to the ui
  struct Snapshot {
    bool configured = false;
    String client_mask;
    bool secret_set = false;
    bool refresh_set = false;
    bool token_present = false;
    bool token_valid = false;
    uint32_t expires_in_ms = 0;
    uint32_t token_refreshes = 0;
    uint32_t requests = 0;
    uint32_t failures = 0;
    uint32_t rate_limits = 0;
    int last_status = 0;
    bool auth_failed = false;
    bool auth_rejected = false;
    bool auth_pending = false;
    bool transport_ok = true;
    uint32_t transport_failures = 0;
    bool time_synced = false;
    String last_error;
    String account;
    String scopes;
    bool scopes_known = false;
  };

  // cached dns entry for a spotify host
  struct HostCache {
    bool valid = false;
    IPAddress ip;
    uint32_t resolved_ms = 0;
  };

  // single state lock helpers (recursive)
  void lockState() const;
  void unlockState() const;

  // worker task and job execution
  static void workerThunk(void* arg);
  void applyCachesDrop();
  // release both TLS clients and HTTP header buffers so the accounts
  // handshake gets a contiguous allocation
  void releaseTransports(const char* reason);
  void workerLoop();
  void executeJob(const Job& job, SpotifyResult& result);
  void publishSnapshot();
  Snapshot snapshotCopy() const;
  // queue a job for the worker
  bool enqueue(SpotifyOp op, const String& a = String(),
               const String& b = String(), int number = 0, bool flag = false,
               uint32_t seq = 0, const String& c = String());

  // tls and http plumbing
  Result doRequest(const String& host, WiFiClientSecure& client,
                   const char* method, const String& path,
                   const String& body, const char* content_type,
                   const char* bearer, const char* basic, bool retry_401);
  bool connectHost(WiFiClientSecure& client, const String& host, HostCache& cache,
                   String& error);
  // token lifecycle
  bool refreshToken(String& error);
  bool parseTokenResponse(const String& body, String& error);
  bool ensureToken(String& error);
  void invalidateToken(const char* reason);
  // record granted scopes without ever substituting the requested set
  void applyGrantedScopes(const String* granted);
  // authenticated api request
  Result request(const char* method, const String& path,
                 const String& body = String(),
                 const char* content_type = "application/json");
  bool commandOk(const Result& result, String& error);
  void setError(const String& error);

  // operation implementations
  bool test(String& error, String& account, String& scopes);
  bool authorize(const String& code, const String& verifier,
                 const String& redirect_uri, SpotifyResult& out);
  bool fetchDevices(std::vector<SpotifyDeviceInfo>& out, String& error);
  bool fetchPlayer(SpotifyPlayerState& out, String& error);
  bool fetchPlaylistName(const String& context_uri, String& name,
                         String& error);
  void releaseMqttForHandshake(uint32_t wait_ms);
  // rate-limited free/largest evidence for allocation-sensitive paths
  void logHeapEvidence(const char* label);
  void scheduleTlsRestart(const char* reason);
  bool connectWithRecovery(WiFiClientSecure& client, const String& host,
                           HostCache& cache, String& error);
  bool transfer(const String& device_id, bool play, String& error);
  bool playContext(const String& device_id, const String& context_uri,
                   long position_ms, String& error);
  bool resume(const String& device_id, String& error);
  bool pause(const String& device_id, String& error);
  bool next(const String& device_id, String& error);
  bool previous(const String& device_id, String& error);
  bool seek(const String& device_id, int position_ms, String& error);
  bool setVolume(const String& device_id, int percent, String& error);
  bool setShuffle(const String& device_id, bool on, String& error);
  bool setRepeat(const String& device_id, const String& state, String& error);

  // encoding and formatting helpers
  static String urlEncode(const String& value);
  static String base64Encode(const String& value);
  static String jsonQuote(const String& value);
  static void appendEscaped(String& out, const String& value);
  static String maskId(const String& value);

  // service state
  LogService* log_ = nullptr;
  bool begun_ = false;
  volatile bool configured_ = false;
  bool insecure_warned_ = false;

  // nvs storage for credentials
  Preferences prefs_;
  bool nvs_open_ = false;
  // TLS allocation recovery and MQTT buffer release
  MemoryReleaseHook memory_release_hook_ = nullptr;
  void* memory_release_ctx_ = nullptr;
  volatile bool restart_requested_ = false;
  bool tls_restart_scheduled_ = false;

  // stored credentials and active token (guarded by state_mutex_)
  String client_id_;
  String client_secret_;
  String refresh_token_;
  String active_refresh_token_;
  String access_token_;
  String scopes_;
  // scopes_ is only meaningful when the server actually reported a grant
  bool scopes_known_ = false;
  String account_;
  String last_error_;
  // token lifetime and retry state
  uint32_t expires_at_ms_ = 0;
  uint32_t token_retry_at_ms_ = 0;
  bool auth_failed_ = false;
  bool auth_rejected_ = false;
  bool auth_pending_ = false;
  uint32_t auth_generation_ = 0;
  // request and failure counters
  uint32_t token_refreshes_ = 0;
  uint32_t requests_ = 0;
  uint32_t failures_ = 0;
  uint32_t rate_limits_ = 0;
  uint32_t transport_failures_ = 0;
  bool transport_ok_ = true;
  bool last_transport_ = false;
  bool last_attempted_ = false;
  bool time_synced_ = false;
  bool time_gate_logged_ = false;
  int last_status_ = 0;
  int last_retry_after_ = 0;
  uint32_t last_request_ms_ = 0;
  uint32_t last_api_activity_ms_ = 0;
  uint32_t last_heap_evidence_ms_ = 0;
  uint32_t max_alloc_seen_ = 0;
  volatile int forced_429_seconds_ = 0;
  volatile int forced_5xx_code_ = 0;
  volatile bool drop_caches_requested_ = false;
  volatile bool caches_dropped_ = false;
  volatile uint32_t debug_stall_job_ms_ = 0;
  // supervisor heartbeat: a job that runs past the bound is treated as stalled
  volatile uint32_t job_started_ms_ = 0;
  volatile bool job_active_ = false;

  // tls clients and host caches
  WiFiClientSecure api_client_;
  WiFiClientSecure accounts_client_;


  HTTPClient api_http_;
  HTTPClient accounts_http_;
  HostCache api_cache_;
  HostCache accounts_cache_;


  // worker queue and shared result state
  QueueHandle_t queue_ = nullptr;
  SemaphoreHandle_t state_mutex_ = nullptr;
  SemaphoreHandle_t auth_sem_ = nullptr;
  TaskHandle_t worker_ = nullptr;
  volatile bool busy_ = false;
  // periodic polls can be dropped when a user command is waiting
  volatile bool cancel_poll_ = false;
  volatile uint32_t last_op_ms_ = 0;
  volatile uint32_t polls_cancelled_ = 0;
  // request timing: origin tag for the next job and the last HTTP exchange
  bool next_from_change_ = false;
  volatile uint32_t last_http_ms_ = 0;
  SpotifyResult result_;
  SpotifyResult auth_result_;
  Snapshot snapshot_;
};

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


struct SpotifyDeviceInfo {
  String id;
  String name;
  String type;
  bool active = false;
  bool restricted = false;
  int volume_percent = -1;
};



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

struct SpotifyResult {
  SpotifyOp op = SpotifyOp::None;
  bool ok = false;
  // true when the server answered
  bool transport = false;
  // true when a request was attempted
  bool attempted = false;
  int status = 0;
  int retry_after = 0;
  // worker time for the operation
  uint32_t duration_ms = 0;
  // queue wait and finish time
  uint32_t queue_ms = 0;
  uint32_t ready_ms = 0;
  // authorize request generation
  uint32_t seq = 0;
  String error;
  std::vector<SpotifyDeviceInfo> devices;
  SpotifyPlayerState player;
  // playlist context uri
  String context_uri;
  String account;
  String display_name;
  String refresh_token;
  String scopes;
};













// serializes spotify api calls
class SpotifyClient {
 public:
  void begin(LogService& log);

  // releases memory before a handshake
  using MemoryReleaseHook = bool (*)(uint32_t wait_ms, void* ctx);
  void setMemoryReleaseHook(MemoryReleaseHook hook, void* ctx) {
    memory_release_hook_ = hook;
    memory_release_ctx_ = ctx;
  }
  // takes the restart request
  bool takeRestartRequest();

  bool configured() const { return configured_; }

  bool appCredentialsSet() const;
  bool busy() const;
  bool hasToken() const;
  // checks for a session token
  bool hasSessionToken() const;
  bool authRejected() const;
  bool authPending() const;
  // checks transport health
  bool transportHealthy() const;
  // sets the clock state
  void setTimeSynced(bool synced);
  bool timeSynced() const;
  String lastError() const;
  int lastStatus() const;

  uint32_t workerStackFree() const;
  uint32_t workerStackSize() const { return 12672; }
  // checks the api tls state
  bool apiTlsConnected() { return api_client_.connected() != 0; }
  bool accountsTlsConnected() { return accounts_client_.connected() != 0; }
  uint32_t lastOpMs() const { return last_op_ms_; }
  uint32_t pollsCancelled() const { return polls_cancelled_; }
  // checks for a stalled job
  bool workerStalled(uint32_t now_ms) const;
  bool workerRecover(const char* reason);
  // requests a cache drop
  void requestDropCaches();
  bool cachesDropped() const { return caches_dropped_; }
  // cancels a queued poll
  void cancelPendingPoll() { cancel_poll_ = true; }

  bool loadCredentials();
  
  
  bool saveCredentials(const String& client_id, const String& client_secret,
                       const String& refresh_token, String& error);

  
  String configJson() const;
  String stateJson() const;

  
  
  bool startFetchDevices();
  bool startFetchPlayer();
  bool startFetchPlaylistName(const String& context_uri);
  bool startTest();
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




  bool startAuthorize(const String& code, const String& verifier,
                      const String& redirect_uri);
  bool takeAuthorizationResult(SpotifyResult& out, uint32_t timeout_ms);
  bool takeResult(SpotifyResult& out);

  // login redirect uri
  static constexpr const char* kRedirectUri =
      "https://wandrade.github.io/jukify/spotify-callback.html";
  bool beginAuthorization(const String& device_url, String& url, String& error);
  bool validateAuthorizationState(const String& state, String& device_url,
                                  String& error);
  String authorizationVerifier();
  void clearAuthorization();
  
  
  // sets the active token
  void setActiveRefreshToken(const String& token, const String& label);

  
  void debugExpireToken();
  void debugForceRateLimit(int seconds);
  // forces a server error
  void debugForceServerError(int code);
  // forces a worker stall
  void debugForceWorkerStall(uint32_t ms);
  bool debugSetHostIp(const String& host, const String& ip);
  void resetAuthFailure();

 private:
  static constexpr uint32_t kEarlyRefreshMs = 60000;
  static constexpr uint32_t kAuthRetryMs = 60000;
  static constexpr uint32_t kNetworkRetryMs = 30000;
  static constexpr uint32_t kHostCacheMs = 600000;
  // api idle close interval
  static constexpr uint32_t kApiIdleCloseMs = 10000;

  struct Result {
    bool transport = false;
    bool attempted = false;
    int status = 0;
    int retry_after = 0;
    String body;
    String error;
  };

  struct Job {
    SpotifyOp op = SpotifyOp::None;
    String a;
    String b;
    String c;
    int number = 0;
    bool flag = false;
    uint32_t seq = 0;
    uint32_t queued_ms = 0;

    // frees job storage
    static void operator delete(void* ptr) noexcept { free(ptr); }
  };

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

  struct HostCache {
    bool valid = false;
    IPAddress ip;
    uint32_t resolved_ms = 0;
  };

  // recursive state lock helpers
  void lockState() const;
  void unlockState() const;

  static void workerThunk(void* arg);
  void applyCachesDrop();
  // releases both transports
  void releaseTransports(const char* reason);
  void workerLoop();
  void executeJob(const Job& job, SpotifyResult& result);
  void publishSnapshot();
  Snapshot snapshotCopy() const;
  bool enqueue(SpotifyOp op, const String& a = String(),
               const String& b = String(), int number = 0, bool flag = false,
               uint32_t seq = 0, const String& c = String());

  Result doRequest(const String& host, WiFiClientSecure& client,
                   const char* method, const String& path,
                   const String& body, const char* content_type,
                   const char* bearer, const char* basic, bool retry_401);
  bool connectHost(WiFiClientSecure& client, const String& host, HostCache& cache,
                   String& error);
  bool refreshToken(String& error);
  bool parseTokenResponse(const String& body, String& error);
  bool ensureToken(String& error);
  void invalidateToken(const char* reason);
  // stores granted scopes
  void applyGrantedScopes(const String* granted);
  Result request(const char* method, const String& path,
                 const String& body = String(),
                 const char* content_type = "application/json");
  bool commandOk(const Result& result, String& error);
  void setError(const String& error);

  bool test(String& error, String& account, String& scopes);
  bool authorize(const String& code, const String& verifier,
                 const String& redirect_uri, SpotifyResult& out);
  bool fetchDevices(std::vector<SpotifyDeviceInfo>& out, String& error);
  bool fetchPlayer(SpotifyPlayerState& out, String& error);
  bool fetchPlaylistName(const String& context_uri, String& name,
                         String& error);
  void releaseMqttForHandshake(uint32_t wait_ms);
  // logs heap evidence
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

  static String urlEncode(const String& value);
  static String base64Encode(const String& value);
  static String jsonQuote(const String& value);
  static void appendEscaped(String& out, const String& value);
  static String maskId(const String& value);

  LogService* log_ = nullptr;
  bool begun_ = false;
  volatile bool configured_ = false;
  bool insecure_warned_ = false;

  Preferences prefs_;
  bool nvs_open_ = false;
  MemoryReleaseHook memory_release_hook_ = nullptr;
  void* memory_release_ctx_ = nullptr;
  volatile bool restart_requested_ = false;
  bool tls_restart_scheduled_ = false;

  // credentials and tokens
  String client_id_;
  String client_secret_;
  String refresh_token_;
  String active_refresh_token_;
  String access_token_;
  String scopes_;
  // true when scopes were reported
  bool scopes_known_ = false;
  String account_;
  String last_error_;
  uint32_t expires_at_ms_ = 0;
  uint32_t token_retry_at_ms_ = 0;
  bool auth_failed_ = false;
  bool auth_rejected_ = false;
  bool auth_pending_ = false;
  uint32_t auth_generation_ = 0;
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
  // job heartbeat
  volatile uint32_t job_started_ms_ = 0;
  volatile bool job_active_ = false;

  WiFiClientSecure api_client_;
  WiFiClientSecure accounts_client_;


  HTTPClient api_http_;
  HTTPClient accounts_http_;
  HostCache api_cache_;
  HostCache accounts_cache_;


  QueueHandle_t queue_ = nullptr;
  SemaphoreHandle_t state_mutex_ = nullptr;
  SemaphoreHandle_t auth_sem_ = nullptr;
  TaskHandle_t worker_ = nullptr;
  volatile bool busy_ = false;
  // cancels a queued poll
  volatile bool cancel_poll_ = false;
  volatile uint32_t last_op_ms_ = 0;
  volatile uint32_t polls_cancelled_ = 0;
  SpotifyResult result_;
  SpotifyResult auth_result_;
  Snapshot snapshot_;
};

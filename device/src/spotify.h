#pragma once

#include <Arduino.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <WiFiClientSecure.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <vector>

class LogService;

// One Spotify Connect device from GET /v1/me/player/devices.
struct SpotifyDeviceInfo {
  String id;
  String name;
  String type;
  bool active = false;
  bool restricted = false;
  int volume_percent = -1;
};

// The account's current playback session from GET /v1/me/player. valid is false
// when Spotify answers 204 (no active device).
struct SpotifyPlayerState {
  bool valid = false;
  bool playing = false;
  String device_id;
  String device_name;
  int volume_percent = -1;
  String context_uri;
  String track_name;
  String track_id;
  String artist_name;
  String item_type;
  long progress_ms = 0;
  long duration_ms = 0;
  bool shuffle = false;
  String repeat;  // off, context, track
};

enum class SpotifyOp : uint8_t {
  None = 0,
  FetchDevices,
  FetchPlayer,
  Test,
  Transfer,
  PlayContext,
  Resume,
  Pause,
  Next,
  Previous,
  SetVolume,
  SetShuffle,
  SetRepeat,
  FetchLike,
  SetLike,
  Authorize,
};

struct SpotifyResult {
  SpotifyOp op = SpotifyOp::None;
  bool ok = false;
  int status = 0;
  int retry_after = 0;
  String error;
  std::vector<SpotifyDeviceInfo> devices;
  SpotifyPlayerState player;
  String account;       // Spotify user id for an authorization result
  String display_name;  // Spotify display name for an authorization result
  String refresh_token; // never logged, only handed to the per-user store
  String scopes;
  String track_id;      // FetchLike / SetLike target
  bool liked = false;   // FetchLike result, or the SetLike target
};

// Phase 7: the Spotify Web API client.
//
// Credentials live in their own NVS namespace ("spotify"): client id, client
// secret and refresh token. The access token is RAM only. Values are never
// logged and GET /api/spotify masks them. Tokens refresh 60 s before expiry.
//
// Network I/O runs in a dedicated FreeRTOS worker so a slow DNS lookup or a
// stalled TLS handshake (the ESP32 client blocks inside lwip_connect) can never
// starve the reader, display or web server. The main loop starts one operation
// at a time and polls for its result; the plan's "one request in flight" holds.
// Host addresses are cached for ten minutes and used with SNI, which avoids the
// device resolver's intermittent wrong answers.
class SpotifyClient {
 public:
  void begin(LogService& log);
  void loop() {}

  bool configured() const { return configured_; }
  // True when both app pieces needed for per-user login are present.
  bool appCredentialsSet() const {
    return client_id_.length() > 0 && client_secret_.length() > 0;
  }
  bool busy() const { return busy_; }
  bool hasToken() const;
  bool tokenValid() const;
  bool authFailed() const;
  bool authRejected() const;
  String account() const;
  String scopes() const;
  // True when the active token was granted user-library-modify. Existing
  // refresh tokens must re-authenticate to add it.
  bool libraryModify() const;
  String lastError() const;
  int lastStatus() const;
  int lastRetryAfter() const { return last_retry_after_; }
  uint32_t requests() const;
  // High-water mark of the TLS worker stack, for the health block.
  uint32_t workerStackFree() const;
  uint32_t failures() const;
  uint32_t tokenRefreshes() const;
  uint32_t rateLimits() const;
  uint32_t lastRequestMs() const;
  uint32_t tokenExpiresInMs() const;

  bool loadCredentials();
  // Empty arguments keep the stored value. All three must be present after
  // the merge. Rejected while the worker is busy.
  bool saveCredentials(const String& client_id, const String& client_secret,
                       const String& refresh_token, String& error);

  // JSON with masked credentials plus observability state. No secrets.
  String configJson() const;
  String stateJson() const;

  // Asynchronous API used by PlaybackController. Each start returns false when
  // the worker is busy or already has a result waiting to be taken.
  bool startFetchDevices();
  bool startFetchPlayer();
  bool startTest();
  bool startTransfer(const String& device_id, bool play);
  bool startPlayContext(const String& device_id, const String& context_uri);
  bool startPlayContextAt(const String& device_id, const String& context_uri,
                          long position_ms);
  bool startResume(const String& device_id);
  bool startPause(const String& device_id);
  bool startNext(const String& device_id);
  bool startPrevious(const String& device_id);
  bool startSetVolume(const String& device_id, int percent);
  bool startSetShuffle(const String& device_id, bool on);
  bool startSetRepeat(const String& device_id, const String& state);
  // Liked Songs. FetchLike reads GET /v1/me/tracks/contains, SetLike uses
  // PUT/DELETE /v1/me/tracks. Both use the active user's token.
  bool startFetchLike(const String& track_id);
  bool startSetLike(const String& track_id, bool liked);
  // Authorization Code + PKCE exchange. Runs in the existing TLS worker so it
  // does not add a second large stack during login. The caller waits on the
  // returned result for up to timeout_ms.
  bool startAuthorize(const String& code, const String& verifier,
                      const String& redirect_uri);
  bool takeAuthorizationResult(SpotifyResult& out, uint32_t timeout_ms);
  bool takeResult(SpotifyResult& out);

  // Synchronous test for the admin REST endpoint. Only valid while the worker
  // is idle; returns false with a "busy" error otherwise.
  bool testNow(String& error, String& account, String& scopes);

  // Authorization Code + PKCE. The verifier/nonce/expiry are held in the
  // "spotify" NVS namespace for the duration of one login and cleared on boot.
  // The redirect URI is registered at GitHub Pages:
  //   https://wandrade.github.io/vulpdex/spotify-callback.html
  static constexpr const char* kRedirectUri =
      "https://wandrade.github.io/vulpdex/spotify-callback.html";
  bool beginAuthorization(const String& device_url, String& url, String& error);
  bool validateAuthorizationState(const String& state, String& device_url,
                                  String& error);
  String authorizationVerifier();
  void clearAuthorization();
  // Switch the refresh token used by the worker. An empty token falls back to
  // the app credential's refresh token. No token is logged.
  void setActiveRefreshToken(const String& token, const String& label);

  // Marked test hooks. The token/IP hooks require an idle worker.
  void debugExpireToken();
  void debugForceRateLimit(int seconds);
  bool debugSetHostIp(const String& host, const String& ip);
  void resetAuthFailure();

 private:
  static constexpr uint32_t kEarlyRefreshMs = 60000;
  static constexpr uint32_t kAuthRetryMs = 60000;
  static constexpr uint32_t kNetworkRetryMs = 30000;
  static constexpr uint32_t kHostCacheMs = 600000;

  struct Result {
    bool transport = false;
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
    String last_error;
    String account;
    String scopes;
    bool library_modify = false;
  };

  struct HostCache {
    bool valid = false;
    IPAddress ip;
    uint32_t resolved_ms = 0;
  };

  static void workerThunk(void* arg);
  void workerLoop();
  void executeJob(const Job& job, SpotifyResult& result);
  void publishSnapshot();
  Snapshot snapshotCopy() const;
  bool enqueue(SpotifyOp op, const String& a = String(),
               const String& b = String(), int number = 0, bool flag = false);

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
  bool transfer(const String& device_id, bool play, String& error);
  bool playContext(const String& device_id, const String& context_uri,
                   long position_ms, String& error);
  bool resume(const String& device_id, String& error);
  bool pause(const String& device_id, String& error);
  bool next(const String& device_id, String& error);
  bool previous(const String& device_id, String& error);
  bool setVolume(const String& device_id, int percent, String& error);
  bool setShuffle(const String& device_id, bool on, String& error);
  bool setRepeat(const String& device_id, const String& state, String& error);
  bool fetchLike(const String& track_id, bool& liked, String& error);
  bool setLike(const String& track_id, bool liked, String& error);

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

  // Worker-owned network state. Never touched by the main loop except through
  // the journaled snapshot or while the worker is idle.
  String client_id_;
  String client_secret_;
  String refresh_token_;        // app credential fallback
  String active_refresh_token_; // selected user's token, empty = fallback
  String access_token_;
  String scopes_;
  String account_;
  String last_error_;
  uint32_t expires_at_ms_ = 0;
  uint32_t token_retry_at_ms_ = 0;
  bool auth_failed_ = false;
  bool auth_rejected_ = false;
  uint32_t token_refreshes_ = 0;
  uint32_t requests_ = 0;
  uint32_t failures_ = 0;
  uint32_t rate_limits_ = 0;
  int last_status_ = 0;
  int last_retry_after_ = 0;
  uint32_t last_request_ms_ = 0;
  volatile int forced_429_seconds_ = 0;

  WiFiClientSecure api_client_;
  WiFiClientSecure accounts_client_;
  // HTTPClient's destructor calls client.stop(). These must outlive each
  // request or the keep-alive socket is torn down on every call.
  HTTPClient api_http_;
  HTTPClient accounts_http_;
  HostCache api_cache_;
  HostCache accounts_cache_;

  // Worker plumbing.
  QueueHandle_t queue_ = nullptr;
  SemaphoreHandle_t result_mutex_ = nullptr;
  SemaphoreHandle_t snapshot_mutex_ = nullptr;
  SemaphoreHandle_t cred_mutex_ = nullptr;
  SemaphoreHandle_t auth_sem_ = nullptr;
  TaskHandle_t worker_ = nullptr;
  volatile bool busy_ = false;
  SpotifyResult result_;
  SpotifyResult auth_result_;
  Snapshot snapshot_;
};

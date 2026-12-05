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
  String track_id;
  String artist_name;
  String item_type;
  long progress_ms = 0;
  long duration_ms = 0;
  bool shuffle = false;
  String repeat;  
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
  String account;       
  String display_name;  
  String refresh_token; 
  String scopes;
  String track_id;      
  bool liked = false;   
};













class SpotifyClient {
 public:
  void begin(LogService& log);
  void loop() {}

  bool configured() const { return configured_; }
  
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
  
  
  bool libraryModify() const;
  String lastError() const;
  int lastStatus() const;
  int lastRetryAfter() const { return last_retry_after_; }
  uint32_t requests() const;
  
  uint32_t workerStackFree() const;
  uint32_t failures() const;
  uint32_t tokenRefreshes() const;
  uint32_t rateLimits() const;
  uint32_t lastRequestMs() const;
  uint32_t tokenExpiresInMs() const;

  bool loadCredentials();
  
  
  bool saveCredentials(const String& client_id, const String& client_secret,
                       const String& refresh_token, String& error);

  
  String configJson() const;
  String stateJson() const;

  
  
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
  
  
  bool startFetchLike(const String& track_id);
  bool startSetLike(const String& track_id, bool liked);
  
  
  
  bool startAuthorize(const String& code, const String& verifier,
                      const String& redirect_uri);
  bool takeAuthorizationResult(SpotifyResult& out, uint32_t timeout_ms);
  bool takeResult(SpotifyResult& out);

  
  
  bool testNow(String& error, String& account, String& scopes);

  
  
  
  
  static constexpr const char* kRedirectUri =
      "https://wandrade.github.io/vulpdex/spotify-callback.html";
  bool beginAuthorization(const String& device_url, String& url, String& error);
  bool validateAuthorizationState(const String& state, String& device_url,
                                  String& error);
  String authorizationVerifier();
  void clearAuthorization();
  
  
  void setActiveRefreshToken(const String& token, const String& label);

  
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

  
  
  String client_id_;
  String client_secret_;
  String refresh_token_;        
  String active_refresh_token_; 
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
  
  
  HTTPClient api_http_;
  HTTPClient accounts_http_;
  HostCache api_cache_;
  HostCache accounts_cache_;

  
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

#include "spotify.h"

#include <HTTPClient.h>
#include <WiFi.h>
#include <mbedtls/sha256.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include <utility>

#include "json_util.h"
#include "log.h"
#include "spotify_ca.h"
#include "version.h"

namespace {

const char kApiHost[] = "api.spotify.com";
const char kAccountsHost[] = "accounts.spotify.com";

bool statusOk(int status) {
  return status == 200 || status == 202 || status == 204;
}

bool statusJsonOk(int status) { return status == 200; }

const char* opName(SpotifyOp op) {
  switch (op) {
    case SpotifyOp::FetchDevices:
      return "fetch_devices";
    case SpotifyOp::FetchPlayer:
      return "fetch_player";
    case SpotifyOp::Test:
      return "test";
    case SpotifyOp::Transfer:
      return "transfer";
    case SpotifyOp::PlayContext:
      return "play_context";
    case SpotifyOp::Resume:
      return "resume";
    case SpotifyOp::Pause:
      return "pause";
    case SpotifyOp::Next:
      return "next";
    case SpotifyOp::Previous:
      return "previous";
    case SpotifyOp::SetVolume:
      return "volume";
    case SpotifyOp::SetShuffle:
      return "shuffle";
    case SpotifyOp::SetRepeat:
      return "repeat";
    case SpotifyOp::FetchLike:
      return "fetch_like";
    case SpotifyOp::SetLike:
      return "set_like";
    case SpotifyOp::Authorize:
      return "authorize";
    case SpotifyOp::None:
    default:
      return "none";
  }
}


String base64UrlEncode(const uint8_t* data, size_t length) {
  static const char* table =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  String out;
  out.reserve((length + 2) / 3 * 4);
  size_t i = 0;
  while (i + 3 <= length) {
    const uint32_t v = (static_cast<uint32_t>(data[i]) << 16) |
                       (static_cast<uint32_t>(data[i + 1]) << 8) |
                       static_cast<uint32_t>(data[i + 2]);
    out += table[(v >> 18) & 0x3F];
    out += table[(v >> 12) & 0x3F];
    out += table[(v >> 6) & 0x3F];
    out += table[v & 0x3F];
    i += 3;
  }
  const size_t rest = length - i;
  if (rest == 1) {
    const uint32_t v = static_cast<uint32_t>(data[i]) << 16;
    out += table[(v >> 18) & 0x3F];
    out += table[(v >> 12) & 0x3F];
  } else if (rest == 2) {
    const uint32_t v = (static_cast<uint32_t>(data[i]) << 16) |
                       (static_cast<uint32_t>(data[i + 1]) << 8);
    out += table[(v >> 18) & 0x3F];
    out += table[(v >> 12) & 0x3F];
    out += table[(v >> 6) & 0x3F];
  }
  return out;
}

int base64UrlValue(char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '-') return 62;
  if (c == '_') return 63;
  return -1;
}

String base64UrlDecode(const String& input) {
  String out;
  out.reserve(input.length() * 3 / 4 + 4);
  uint32_t value = 0;
  int bits = -8;
  for (size_t i = 0; i < input.length(); ++i) {
    const int v = base64UrlValue(input[i]);
    if (v < 0) {
      continue;
    }
    value = (value << 6) | static_cast<uint32_t>(v);
    bits += 6;
    if (bits >= 0) {
      out += static_cast<char>((value >> bits) & 0xFF);
      bits -= 8;
    }
  }
  return out;
}

String randomUrlToken(size_t length) {
  static const char* alphabet =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~";
  String out;
  out.reserve(length);
  for (size_t i = 0; i < length; ++i) {
    out += alphabet[esp_random() % 64];
  }
  return out;
}

const char kAuthorizeScopes[] =
    "user-read-private user-read-email playlist-read-private "
    "playlist-read-collaborative user-modify-playback-state user-library-read "
    "user-library-modify user-follow-read user-read-playback-state "
    "user-read-recently-played user-read-playback-position user-top-read";

}  // namespace

void SpotifyClient::begin(LogService& log) {
  log_ = &log;
  begun_ = true;
  if (!nvs_open_) {
    nvs_open_ = prefs_.begin("spotify", false);
    if (!nvs_open_) {
      log_->warn("SPOT", "cannot open NVS namespace 'spotify'; credentials RAM only");
    }
  }
  loadCredentials();
  // A login that was not completed before a reboot must not be reusable. The
  // user simply starts it again from the Spotify tab.
  clearAuthorization();

  // Phase 10: certificate verification is enabled with a pinned root bundle.
  // The custom connect-by-IP call in connectHost() passes the same bundle
  // explicitly; setCACert here covers any library path that uses _CA_cert.
  api_client_.setCACert(kSpotifyCaBundle);
  accounts_client_.setCACert(kSpotifyCaBundle);
  // Bound a stalled TLS handshake. The library default is 120 s.
  api_client_.setHandshakeTimeout(8);
  accounts_client_.setHandshakeTimeout(8);
  api_client_.setTimeout(10);
  accounts_client_.setTimeout(10);

  snapshot_mutex_ = xSemaphoreCreateMutex();
  cred_mutex_ = xSemaphoreCreateMutex();
  result_mutex_ = xSemaphoreCreateMutex();
  auth_sem_ = xSemaphoreCreateBinary();
  queue_ = xQueueCreate(2, sizeof(Job*));
  if (snapshot_mutex_ != nullptr && cred_mutex_ != nullptr &&
      result_mutex_ != nullptr && auth_sem_ != nullptr && queue_ != nullptr) {
    BaseType_t created = xTaskCreate(workerThunk, "spotify", 10240, this, 1,
                                     &worker_);
    if (created != pdPASS) {
      worker_ = nullptr;
      log_->error("SPOT", "cannot start the Spotify worker task");
    }
  } else {
    log_->error("SPOT", "cannot allocate Spotify worker primitives");
  }
  publishSnapshot();

  if (!insecure_warned_) {
    insecure_warned_ = true;
    log_->info("SPOT",
               "TLS certificate verification ENABLED: pinned roots DigiCert "
               "Global Root G2 (api.spotify.com) and Starfield Root CA G2 "
               "(accounts.spotify.com), hostname checked via SNI");
  }
  log_->info("SPOT", "client ready, configured=%s, worker=%s",
             configured_ ? "yes" : "no", worker_ != nullptr ? "up" : "down");
}

uint32_t SpotifyClient::workerStackFree() const {
  return worker_ != nullptr ? uxTaskGetStackHighWaterMark(worker_) : 0;
}

void SpotifyClient::workerThunk(void* arg) {
  static_cast<SpotifyClient*>(arg)->workerLoop();
}

void SpotifyClient::workerLoop() {
  for (;;) {
    Job* job = nullptr;
    if (xQueueReceive(queue_, &job, portMAX_DELAY) != pdTRUE || job == nullptr) {
      continue;
    }
    SpotifyResult result;
    result.op = job->op;
    executeJob(*job, result);
    delete job;
    result.status = last_status_;
    result.retry_after = last_retry_after_;
    publishSnapshot();
    if (log_ != nullptr) {
      log_->info("SPOT", "worker %s -> %s (%s)", opName(result.op),
                 result.ok ? "ok" : "failed",
                 result.ok ? "" : result.error.c_str());
    }
    if (result.op == SpotifyOp::Authorize) {
      xSemaphoreTake(result_mutex_, portMAX_DELAY);
      auth_result_ = std::move(result);
      xSemaphoreGive(result_mutex_);
      xSemaphoreGive(auth_sem_);
    } else {
      xSemaphoreTake(result_mutex_, portMAX_DELAY);
      result_ = std::move(result);
      xSemaphoreGive(result_mutex_);
    }
  }
}

void SpotifyClient::executeJob(const Job& job, SpotifyResult& result) {
  switch (job.op) {
    case SpotifyOp::FetchDevices:
      result.ok = fetchDevices(result.devices, result.error);
      break;
    case SpotifyOp::FetchPlayer:
      result.ok = fetchPlayer(result.player, result.error);
      break;
    case SpotifyOp::Test:
      result.ok = test(result.error, result.account, result.scopes);
      break;
    case SpotifyOp::Transfer:
      result.ok = transfer(job.a, job.flag, result.error);
      break;
    case SpotifyOp::PlayContext:
      result.ok = playContext(job.a, job.b, job.number, result.error);
      break;
    case SpotifyOp::Resume:
      result.ok = resume(job.a, result.error);
      break;
    case SpotifyOp::Pause:
      result.ok = pause(job.a, result.error);
      break;
    case SpotifyOp::Next:
      result.ok = next(job.a, result.error);
      break;
    case SpotifyOp::Previous:
      result.ok = previous(job.a, result.error);
      break;
    case SpotifyOp::SetVolume:
      result.ok = setVolume(job.a, job.number, result.error);
      break;
    case SpotifyOp::SetShuffle:
      result.ok = setShuffle(job.a, job.flag, result.error);
      break;
    case SpotifyOp::SetRepeat:
      result.ok = setRepeat(job.a, job.b, result.error);
      break;
    case SpotifyOp::FetchLike: {
      bool liked = false;
      result.ok = fetchLike(job.a, liked, result.error);
      result.track_id = job.a;
      result.liked = liked;
      break;
    }
    case SpotifyOp::SetLike:
      result.ok = setLike(job.a, job.flag, result.error);
      result.track_id = job.a;
      result.liked = job.flag;
      break;
    case SpotifyOp::Authorize:
      result.ok = authorize(job.a, job.b, job.c, result);
      break;
    case SpotifyOp::None:
    default:
      result.error = "unknown Spotify operation";
      break;
  }
}

bool SpotifyClient::enqueue(SpotifyOp op, const String& a, const String& b,
                            int number, bool flag) {
  if (queue_ == nullptr || busy_) {
    return false;
  }
  Job* job = new Job();
  if (job == nullptr) {
    return false;
  }
  job->op = op;
  job->a = a;
  job->b = b;
  job->number = number;
  job->flag = flag;
  busy_ = true;
  if (xQueueSend(queue_, &job, 0) != pdTRUE) {
    busy_ = false;
    delete job;
    return false;
  }
  return true;
}

bool SpotifyClient::startFetchDevices() { return enqueue(SpotifyOp::FetchDevices); }
bool SpotifyClient::startFetchPlayer() { return enqueue(SpotifyOp::FetchPlayer); }
bool SpotifyClient::startTest() { return enqueue(SpotifyOp::Test); }

bool SpotifyClient::startTransfer(const String& device_id, bool play) {
  return enqueue(SpotifyOp::Transfer, device_id, String(), 0, play);
}

bool SpotifyClient::startPlayContext(const String& device_id,
                                     const String& context_uri) {
  return enqueue(SpotifyOp::PlayContext, device_id, context_uri);
}

bool SpotifyClient::startPlayContextAt(const String& device_id,
                                       const String& context_uri,
                                       long position_ms) {
  int position = position_ms > 0 ? static_cast<int>(position_ms) : 0;
  return enqueue(SpotifyOp::PlayContext, device_id, context_uri, position);
}

bool SpotifyClient::startResume(const String& device_id) {
  return enqueue(SpotifyOp::Resume, device_id);
}

bool SpotifyClient::startPause(const String& device_id) {
  return enqueue(SpotifyOp::Pause, device_id);
}

bool SpotifyClient::startNext(const String& device_id) {
  return enqueue(SpotifyOp::Next, device_id);
}

bool SpotifyClient::startPrevious(const String& device_id) {
  return enqueue(SpotifyOp::Previous, device_id);
}

bool SpotifyClient::startSetVolume(const String& device_id, int percent) {
  return enqueue(SpotifyOp::SetVolume, device_id, String(), percent);
}

bool SpotifyClient::startSetShuffle(const String& device_id, bool on) {
  return enqueue(SpotifyOp::SetShuffle, device_id, String(), 0, on);
}

bool SpotifyClient::startSetRepeat(const String& device_id,
                                   const String& state) {
  return enqueue(SpotifyOp::SetRepeat, device_id, state);
}

bool SpotifyClient::startFetchLike(const String& track_id) {
  return enqueue(SpotifyOp::FetchLike, track_id);
}

bool SpotifyClient::startSetLike(const String& track_id, bool liked) {
  return enqueue(SpotifyOp::SetLike, track_id, String(), 0, liked);
}

bool SpotifyClient::startAuthorize(const String& code,
                                   const String& verifier,
                                   const String& redirect_uri) {
  if (queue_ == nullptr || busy_) {
    return false;
  }
  Job* job = new Job();
  if (job == nullptr) {
    return false;
  }
  job->op = SpotifyOp::Authorize;
  job->a = code;
  job->b = verifier;
  job->c = redirect_uri;
  busy_ = true;
  if (xQueueSend(queue_, &job, 0) != pdTRUE) {
    busy_ = false;
    delete job;
    return false;
  }
  return true;
}

bool SpotifyClient::takeAuthorizationResult(SpotifyResult& out,
                                            uint32_t timeout_ms) {
  if (auth_sem_ == nullptr) {
    return false;
  }
  if (xSemaphoreTake(auth_sem_, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
    busy_ = false;
    return false;
  }
  if (result_mutex_ != nullptr) {
    xSemaphoreTake(result_mutex_, portMAX_DELAY);
  }
  out = std::move(auth_result_);
  auth_result_ = SpotifyResult();
  if (result_mutex_ != nullptr) {
    xSemaphoreGive(result_mutex_);
  }
  busy_ = false;
  return true;
}

bool SpotifyClient::takeResult(SpotifyResult& out) {
  if (result_mutex_ == nullptr) {
    return false;
  }
  bool got = false;
  xSemaphoreTake(result_mutex_, portMAX_DELAY);
  if (result_.op != SpotifyOp::None) {
    out = std::move(result_);
    result_ = SpotifyResult();
    got = true;
  }
  xSemaphoreGive(result_mutex_);
  if (got) {
    busy_ = false;
  }
  return got;
}

void SpotifyClient::publishSnapshot() {
  if (snapshot_mutex_ == nullptr) {
    return;
  }
  Snapshot snapshot;
  snapshot.configured = configured_;
  if (cred_mutex_ != nullptr) {
    xSemaphoreTake(cred_mutex_, portMAX_DELAY);
    snapshot.client_mask = maskId(client_id_);
    snapshot.secret_set = client_secret_.length() > 0;
    snapshot.refresh_set = refresh_token_.length() > 0;
    xSemaphoreGive(cred_mutex_);
  }
  snapshot.token_present = access_token_.length() > 0;
  uint32_t now = millis();
  int32_t remaining = static_cast<int32_t>(expires_at_ms_ - now);
  snapshot.token_valid = snapshot.token_present && remaining > 0;
  snapshot.expires_in_ms = remaining > 0 ? static_cast<uint32_t>(remaining) : 0;
  snapshot.token_refreshes = token_refreshes_;
  snapshot.requests = requests_;
  snapshot.failures = failures_;
  snapshot.rate_limits = rate_limits_;
  snapshot.last_status = last_status_;
  snapshot.auth_failed = auth_failed_;
  snapshot.auth_rejected = auth_rejected_;
  snapshot.last_error = last_error_;
  snapshot.account = account_;
  snapshot.scopes = scopes_;
  snapshot.library_modify = scopes_.indexOf("user-library-modify") >= 0;
  xSemaphoreTake(snapshot_mutex_, portMAX_DELAY);
  snapshot_ = std::move(snapshot);
  xSemaphoreGive(snapshot_mutex_);
}

SpotifyClient::Snapshot SpotifyClient::snapshotCopy() const {
  Snapshot snapshot;
  if (snapshot_mutex_ == nullptr) {
    return snapshot;
  }
  xSemaphoreTake(snapshot_mutex_, portMAX_DELAY);
  snapshot = snapshot_;
  xSemaphoreGive(snapshot_mutex_);
  return snapshot;
}

bool SpotifyClient::hasToken() const { return snapshotCopy().token_present; }
bool SpotifyClient::tokenValid() const { return snapshotCopy().token_valid; }
bool SpotifyClient::authFailed() const { return snapshotCopy().auth_failed; }
bool SpotifyClient::authRejected() const { return snapshotCopy().auth_rejected; }
String SpotifyClient::account() const { return snapshotCopy().account; }
String SpotifyClient::scopes() const { return snapshotCopy().scopes; }

bool SpotifyClient::libraryModify() const {
  return snapshotCopy().library_modify;
}
String SpotifyClient::lastError() const { return snapshotCopy().last_error; }
int SpotifyClient::lastStatus() const { return snapshotCopy().last_status; }

uint32_t SpotifyClient::requests() const { return snapshotCopy().requests; }
uint32_t SpotifyClient::failures() const { return snapshotCopy().failures; }

uint32_t SpotifyClient::tokenRefreshes() const {
  return snapshotCopy().token_refreshes;
}

uint32_t SpotifyClient::rateLimits() const {
  return snapshotCopy().rate_limits;
}

uint32_t SpotifyClient::lastRequestMs() const { return last_request_ms_; }

uint32_t SpotifyClient::tokenExpiresInMs() const {
  return snapshotCopy().expires_in_ms;
}

bool SpotifyClient::loadCredentials() {
  if (!nvs_open_) {
    configured_ = client_id_.length() > 0 && client_secret_.length() > 0 &&
                  refresh_token_.length() > 0;
    return configured_;
  }
  client_id_ = prefs_.getString("cid", "");
  client_secret_ = prefs_.getString("csec", "");
  refresh_token_ = prefs_.getString("rtok", "");
  configured_ = client_id_.length() > 0 && client_secret_.length() > 0 &&
                refresh_token_.length() > 0;
  return configured_;
}

bool SpotifyClient::beginAuthorization(const String& device_url,
                                       String& url, String& error) {
  error = "";
  url = "";
  if (!nvs_open_) {
    error = "spotify NVS namespace is unavailable";
    return false;
  }
  String cid;
  if (cred_mutex_ != nullptr) {
    xSemaphoreTake(cred_mutex_, portMAX_DELAY);
  }
  cid = client_id_;
  if (cred_mutex_ != nullptr) {
    xSemaphoreGive(cred_mutex_);
  }
  if (cid.length() == 0 || client_secret_.length() == 0) {
    error = "save the Spotify client id and secret first";
    return false;
  }
  String base = device_url;
  base.trim();
  while (base.endsWith("/")) {
    base.remove(base.length() - 1);
  }
  if (!base.startsWith("http://")) {
    error = "device URL must start with http://";
    return false;
  }
  const String verifier = randomUrlToken(64);
  const String nonce = randomUrlToken(32);
  uint8_t digest[32];
  mbedtls_sha256_ret(reinterpret_cast<const unsigned char*>(verifier.c_str()),
                     verifier.length(), digest, 0);
  const String challenge = base64UrlEncode(digest, sizeof(digest));
  const String state_json = String("{\"n\":\"") + nonce + "\",\"d\":\"" +
                            base + "\"}";
  const String state = base64UrlEncode(
      reinterpret_cast<const uint8_t*>(state_json.c_str()), state_json.length());
  if (prefs_.putString("pkce_verifier", verifier) == 0 ||
      prefs_.putString("pkce_nonce", nonce) == 0 ||
      prefs_.putUInt("pkce_expiry", millis() + 600000) == 0) {
    error = "could not store the login state";
    return false;
  }
  url = "https://accounts.spotify.com/authorize?response_type=code";
  url += "&client_id=";
  url += urlEncode(cid);
  url += "&redirect_uri=";
  url += urlEncode(String(kRedirectUri));
  url += "&scope=";
  url += urlEncode(String(kAuthorizeScopes));
  url += "&code_challenge_method=S256&code_challenge=";
  url += challenge;
  url += "&state=";
  url += urlEncode(state);
  log_->info("SPOT", "authorization URL created for %s", base.c_str());
  return true;
}

bool SpotifyClient::validateAuthorizationState(const String& state,
                                               String& device_url,
                                               String& error) {
  error = "";
  device_url = "";
  if (!nvs_open_) {
    error = "spotify NVS namespace is unavailable";
    return false;
  }
  const String nonce = prefs_.getString("pkce_nonce", "");
  const uint32_t expiry = prefs_.getUInt("pkce_expiry", 0);
  if (nonce.length() == 0 ||
      static_cast<int32_t>(expiry - millis()) <= 0) {
    error = "login state expired or was not started";
    return false;
  }
  JsonDoc doc;
  String parse_error;
  const String decoded = base64UrlDecode(state);
  if (!doc.parse(decoded, parse_error)) {
    error = "login state is not valid JSON";
    return false;
  }
  const JsonValue* n = doc.root()->get("n");
  const JsonValue* d = doc.root()->get("d");
  if (n == nullptr || !n->isString() || n->text != nonce) {
    error = "login state nonce does not match";
    return false;
  }
  if (d == nullptr || !d->isString() || !d->text.startsWith("http://")) {
    error = "login state device URL is invalid";
    return false;
  }
  device_url = d->text;
  return true;
}

String SpotifyClient::authorizationVerifier() {
  return prefs_.getString("pkce_verifier", "");
}

void SpotifyClient::clearAuthorization() {
  if (!nvs_open_) {
    return;
  }
  prefs_.remove("pkce_verifier");
  prefs_.remove("pkce_nonce");
  prefs_.remove("pkce_expiry");
}

bool SpotifyClient::authorize(const String& code, const String& verifier,
                              const String& redirect_uri, SpotifyResult& out) {
  out.op = SpotifyOp::Authorize;
  const String cid = client_id_;
  const String csec = client_secret_;
  if (cid.length() == 0 || csec.length() == 0) {
    out.error = "spotify app credentials are not configured";
    return false;
  }

  String body = "grant_type=authorization_code&code=" + urlEncode(code);
  body += "&redirect_uri=" + urlEncode(redirect_uri);
  body += "&client_id=" + urlEncode(cid);
  body += "&client_secret=" + urlEncode(csec);
  body += "&code_verifier=" + urlEncode(verifier);
  Result token = doRequest(kAccountsHost, accounts_client_, "POST", "/api/token",
                           body, "application/x-www-form-urlencoded", nullptr,
                           nullptr, false);
  accounts_client_.stop();
  if (!token.transport || token.status != 200) {
    out.error = token.transport ? String("token exchange HTTP ") + token.status
                                : token.error;
    log_->warn("SPOT", "authorization token exchange failed: %s",
               out.error.c_str());
    return false;
  }

  JsonDoc token_doc;
  String parse_error;
  if (!token_doc.parse(token.body, parse_error)) {
    out.error = "token response is not valid JSON";
    return false;
  }
  const JsonValue* access = token_doc.root()->get("access_token");
  const JsonValue* refresh = token_doc.root()->get("refresh_token");
  const JsonValue* scope = token_doc.root()->get("scope");
  if (access == nullptr || !access->isString() || access->text.length() == 0 ||
      refresh == nullptr || !refresh->isString() ||
      refresh->text.length() == 0) {
    out.error = "token response is missing access_token or refresh_token";
    return false;
  }
  const long expires_in = jsonLong(token_doc.root()->get("expires_in"), 3600);

  // Use the fresh access token only for /v1/me, then restore the active
  // session. The caller stores the refresh token per user.
  const String old_access = access_token_;
  const uint32_t old_expires = expires_at_ms_;
  const String old_scopes = scopes_;
  access_token_ = access->text;
  expires_at_ms_ = millis() + static_cast<uint32_t>(expires_in) * 1000UL;
  if (scope != nullptr && scope->isString()) {
    scopes_ = scope->text;
  } else {
    scopes_ = kAuthorizeScopes;
  }
  Result me = doRequest(kApiHost, api_client_, "GET", "/v1/me", "", nullptr,
                        access_token_.c_str(), nullptr, false);
  access_token_ = old_access;
  expires_at_ms_ = old_expires;
  scopes_ = old_scopes;
  api_client_.stop();
  if (!me.transport || me.status != 200) {
    out.error = me.transport ? String("profile request HTTP ") + me.status
                             : me.error;
    log_->warn("SPOT", "authorization profile request failed: %s",
               out.error.c_str());
    return false;
  }
  JsonDoc me_doc;
  if (!me_doc.parse(me.body, parse_error)) {
    out.error = "profile response is not valid JSON";
    return false;
  }
  const JsonValue* id = me_doc.root()->get("id");
  const JsonValue* display = me_doc.root()->get("display_name");
  if (id == nullptr || !id->isString() || id->text.length() == 0) {
    out.error = "profile response is missing the Spotify user id";
    return false;
  }
  out.op = SpotifyOp::Authorize;
  out.ok = true;
  out.account = id->text;
  out.display_name =
      (display != nullptr && display->isString() && display->text.length() > 0)
          ? display->text
          : id->text;
  out.refresh_token = refresh->text;
  out.scopes = (scope != nullptr && scope->isString()) ? scope->text
                                                        : String(kAuthorizeScopes);
  log_->info("SPOT", "authorization exchange ok for user %s (label '%s')",
             out.account.c_str(), out.display_name.c_str());
  return true;
}

void SpotifyClient::setActiveRefreshToken(const String& token,
                                          const String& label) {
  String next = token;
  next.trim();
  if (cred_mutex_ != nullptr) {
    xSemaphoreTake(cred_mutex_, portMAX_DELAY);
  }
  const bool changed = next != active_refresh_token_;
  if (changed) {
    active_refresh_token_ = next;
    access_token_ = "";
    expires_at_ms_ = 0;
    token_retry_at_ms_ = 0;
    auth_failed_ = false;
    auth_rejected_ = false;
  }
  if (cred_mutex_ != nullptr) {
    xSemaphoreGive(cred_mutex_);
  }
  if (changed && log_ != nullptr) {
    log_->info("SPOT", "active token source: %s",
               next.length() > 0 ? label.c_str() : "app credential fallback");
  }
}

bool SpotifyClient::saveCredentials(const String& client_id,
                                    const String& client_secret,
                                    const String& refresh_token,
                                    String& error) {
  error = "";
  if (busy_) {
    error = "a Spotify request is in progress; retry in a moment";
    return false;
  }
  String cid = client_id;
  String csec = client_secret;
  String rtok = refresh_token;
  cid.trim();
  csec.trim();
  rtok.trim();
  if (cred_mutex_ != nullptr) {
    xSemaphoreTake(cred_mutex_, portMAX_DELAY);
  }
  if (cid.length() == 0) {
    cid = client_id_;
  }
  if (csec.length() == 0) {
    csec = client_secret_;
  }
  if (rtok.length() == 0) {
    rtok = refresh_token_;
  }
  if (cred_mutex_ != nullptr) {
    xSemaphoreGive(cred_mutex_);
  }
  if (cid.length() == 0 || csec.length() == 0 || rtok.length() == 0) {
    error = "client_id, client_secret and refresh_token are required";
    return false;
  }
  if (!nvs_open_) {
    error = "spotify NVS namespace is unavailable";
    return false;
  }
  bool ok = prefs_.putString("cid", cid) && prefs_.putString("csec", csec) &&
            prefs_.putString("rtok", rtok);
  if (!ok) {
    error = "failed to save spotify credentials";
    return false;
  }
  if (cred_mutex_ != nullptr) {
    xSemaphoreTake(cred_mutex_, portMAX_DELAY);
  }
  client_id_ = cid;
  client_secret_ = csec;
  refresh_token_ = rtok;
  if (cred_mutex_ != nullptr) {
    xSemaphoreGive(cred_mutex_);
  }
  configured_ = true;
  invalidateToken("credentials changed");
  resetAuthFailure();
  account_.clear();
  scopes_.clear();
  publishSnapshot();
  if (log_ != nullptr) {
    log_->info("SPOT", "credentials saved (values not logged)");
  }
  return true;
}

String SpotifyClient::maskId(const String& value) {
  if (value.length() == 0) {
    return String();
  }
  if (value.length() <= 6) {
    return String("set");
  }
  return value.substring(0, 4) + "..." + value.substring(value.length() - 2);
}

void SpotifyClient::appendEscaped(String& out, const String& value) {
  for (size_t i = 0; i < value.length(); ++i) {
    unsigned char c = static_cast<unsigned char>(value[i]);
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (c < 0x20) {
          char esc[7];
          snprintf(esc, sizeof(esc), "\\u%04x", c);
          out += esc;
        } else {
          out += static_cast<char>(c);
        }
        break;
    }
  }
}

String SpotifyClient::configJson() const {
  Snapshot s = snapshotCopy();
  String out;
  out.reserve(640);
  out += "{\"ok\":true,\"configured\":";
  out += s.configured ? "true" : "false";
  out += ",\"client_id\":\"";
  appendEscaped(out, s.client_mask);
  out += "\",\"client_secret_set\":";
  out += s.secret_set ? "true" : "false";
  out += ",\"refresh_token_set\":";
  out += s.refresh_set ? "true" : "false";
  out += ",\"account\":\"";
  appendEscaped(out, s.account);
  out += "\",\"scopes\":\"";
  appendEscaped(out, s.scopes);
  out += "\",\"library_modify\":";
  out += s.library_modify ? "true" : "false";
  out += ",\"token_state\":\"";
  out += s.token_valid ? "valid" : (s.token_present ? "expired" : "none");
  out += "\",\"expires_in_s\":";
  out += static_cast<unsigned long>((s.expires_in_ms + 999) / 1000);
  out += ",\"token_refreshes\":";
  out += static_cast<unsigned long>(s.token_refreshes);
  out += ",\"requests\":";
  out += static_cast<unsigned long>(s.requests);
  out += ",\"failures\":";
  out += static_cast<unsigned long>(s.failures);
  out += ",\"rate_limits\":";
  out += static_cast<unsigned long>(s.rate_limits);
  out += ",\"last_status\":";
  out += s.last_status;
  out += ",\"auth_failed\":";
  out += s.auth_failed ? "true" : "false";
  out += ",\"auth_rejected\":";
  out += s.auth_rejected ? "true" : "false";
  out += ",\"last_error\":\"";
  appendEscaped(out, s.last_error);
  out += "\",\"insecure_tls\":false,\"tls_pinned\":true}";
  return out;
}

String SpotifyClient::stateJson() const {
  Snapshot s = snapshotCopy();
  String out;
  out.reserve(340);
  out += "{\"configured\":";
  out += s.configured ? "true" : "false";
  out += ",\"busy\":";
  out += busy_ ? "true" : "false";
  out += ",\"library_modify\":";
  out += s.library_modify ? "true" : "false";
  out += ",\"token\":\"";
  out += s.token_valid ? "valid" : (s.token_present ? "expired" : "none");
  out += "\",\"expires_in_s\":";
  out += static_cast<unsigned long>((s.expires_in_ms + 999) / 1000);
  out += ",\"token_refreshes\":";
  out += static_cast<unsigned long>(s.token_refreshes);
  out += ",\"requests\":";
  out += static_cast<unsigned long>(s.requests);
  out += ",\"failures\":";
  out += static_cast<unsigned long>(s.failures);
  out += ",\"rate_limits\":";
  out += static_cast<unsigned long>(s.rate_limits);
  out += ",\"last_status\":";
  out += s.last_status;
  out += ",\"auth_failed\":";
  out += s.auth_failed ? "true" : "false";
  out += ",\"auth_rejected\":";
  out += s.auth_rejected ? "true" : "false";
  out += ",\"last_error\":\"";
  appendEscaped(out, s.last_error);
  out += "\",\"account\":\"";
  appendEscaped(out, s.account);
  out += "\"}";
  return out;
}

void SpotifyClient::invalidateToken(const char* reason) {
  access_token_.clear();
  expires_at_ms_ = 0;
  if (log_ != nullptr && reason != nullptr) {
    log_->info("SPOT", "access token invalidated: %s", reason);
  }
}

void SpotifyClient::resetAuthFailure() {
  auth_failed_ = false;
  auth_rejected_ = false;
  token_retry_at_ms_ = 0;
  last_error_.clear();
}

void SpotifyClient::debugExpireToken() {
  if (busy_) {
    if (log_ != nullptr) {
      log_->warn("SPOT", "debug: expire ignored, worker busy");
    }
    return;
  }
  if (access_token_.length() > 0) {
    expires_at_ms_ = millis() - 1;
    publishSnapshot();
    if (log_ != nullptr) {
      log_->warn("SPOT", "debug: access token forced expired; next request must refresh");
    }
  } else if (log_ != nullptr) {
    log_->warn("SPOT", "debug: no access token to expire");
  }
}

void SpotifyClient::debugForceRateLimit(int seconds) {
  if (seconds < 1) {
    seconds = 1;
  }
  if (seconds > 300) {
    seconds = 300;
  }
  forced_429_seconds_ = seconds;
  if (log_ != nullptr) {
    log_->warn("SPOT", "debug: next request will return a synthetic 429 (%d s)", seconds);
  }
}

bool SpotifyClient::debugSetHostIp(const String& host, const String& ip) {
  if (busy_) {
    return false;
  }
  IPAddress address;
  if (!address.fromString(ip)) {
    return false;
  }
  HostCache* cache = nullptr;
  if (host == kApiHost) {
    cache = &api_cache_;
  } else if (host == kAccountsHost) {
    cache = &accounts_cache_;
  } else {
    return false;
  }
  cache->valid = true;
  cache->ip = address;
  cache->resolved_ms = millis();
  if (log_ != nullptr) {
    log_->warn("SPOT", "debug: %s pinned to %s", host.c_str(),
               address.toString().c_str());
  }
  return true;
}

String SpotifyClient::base64Encode(const String& value) {
  static const char* table =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  String out;
  out.reserve(((value.length() + 2) / 3) * 4);
  size_t length = value.length();
  for (size_t i = 0; i < length; i += 3) {
    uint32_t a = static_cast<unsigned char>(value[i]);
    uint32_t b = i + 1 < length ? static_cast<unsigned char>(value[i + 1]) : 0;
    uint32_t c = i + 2 < length ? static_cast<unsigned char>(value[i + 2]) : 0;
    uint32_t triple = (a << 16) | (b << 8) | c;
    out += table[(triple >> 18) & 0x3F];
    out += table[(triple >> 12) & 0x3F];
    out += (i + 1 < length) ? table[(triple >> 6) & 0x3F] : '=';
    out += (i + 2 < length) ? table[triple & 0x3F] : '=';
  }
  return out;
}

String SpotifyClient::urlEncode(const String& value) {
  String out;
  out.reserve(value.length() * 3);
  static const char* hex = "0123456789ABCDEF";
  for (size_t i = 0; i < value.length(); ++i) {
    unsigned char c = static_cast<unsigned char>(value[i]);
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
        (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
      out += static_cast<char>(c);
    } else {
      out += '%';
      out += hex[(c >> 4) & 0x0F];
      out += hex[c & 0x0F];
    }
  }
  return out;
}

String SpotifyClient::jsonQuote(const String& value) {
  String out = "\"";
  appendEscaped(out, value);
  out += '"';
  return out;
}

bool SpotifyClient::connectHost(WiFiClientSecure& client, const String& host,
                                HostCache& cache, String& error) {
  error = "";
  if (client.connected()) {
    return true;
  }
  uint32_t now = millis();
  if (!cache.valid || (now - cache.resolved_ms) > kHostCacheMs) {
    IPAddress address;
    uint32_t started = millis();
    if (!WiFi.hostByName(host.c_str(), address)) {
      cache.valid = false;
      error = String("dns lookup failed for ") + host;
      return false;
    }
    cache.ip = address;
    cache.valid = true;
    cache.resolved_ms = now;
    if (log_ != nullptr) {
      log_->info("SPOT", "DNS %s -> %s (%lu ms)", host.c_str(),
                 address.toString().c_str(),
                 static_cast<unsigned long>(millis() - started));
    }
  }
  // Connect to the cached IP, pass the host name for SNI and hostname
  // verification, and pass the pinned root bundle explicitly. This overload
  // takes the CA as an argument, so setCACert() alone would be ignored here.
  if (!client.connect(cache.ip, 443, host.c_str(), kSpotifyCaBundle, nullptr,
                      nullptr)) {
    cache.valid = false;
    error = String("TLS connect failed for ") + host;
    return false;
  }
  if (log_ != nullptr) {
    log_->debug("SPOT", "connected to %s at %s", host.c_str(),
                cache.ip.toString().c_str());
  }
  return true;
}

SpotifyClient::Result SpotifyClient::doRequest(
    const String& host, WiFiClientSecure& client, const char* method,
    const String& path, const String& body, const char* content_type,
    const char* bearer, const char* basic, bool retry_401) {
  Result result;
  String method_text = method != nullptr ? String(method) : String("GET");
  String path_prefix = path;
  int query = path_prefix.indexOf('?');
  if (query >= 0) {
    path_prefix = path_prefix.substring(0, query);
  }

  HostCache& cache = (host == kAccountsHost) ? accounts_cache_ : api_cache_;
  String connect_error;
  if (!connectHost(client, host, cache, connect_error)) {
    // One clean reconnect. The ESP32 TLS stack occasionally fails the first
    // handshake on a weak link; retrying once recovers most of those without
    // hiding a persistent failure.
    client.stop();
    delay(100);
    if (!connectHost(client, host, cache, connect_error)) {
      result.transport = false;
      result.status = 0;
      result.error = connect_error;
      ++failures_;
      setError(result.error);
      if (log_ != nullptr) {
        log_->warn("SPOT", "HTTP %s %s: %s (after retry)",
                   method_text.c_str(), path_prefix.c_str(),
                   connect_error.c_str());
      }
      return result;
    }
  }

  // Reuse the member HTTPClient for the host. A local HTTPClient would stop
  // the shared TLS client in its destructor, forcing a fresh handshake on
  // every request.
  HTTPClient& http = (host == kAccountsHost) ? accounts_http_ : api_http_;
  // The accounts endpoint is one POST per hour and behaves more reliably with
  // Connection: close. The API connection is kept alive for polling.
  http.setReuse(host != kAccountsHost);
  http.setConnectTimeout(6000);
  http.setTimeout(8000);
  if (!http.begin(client, host, 443, path, true)) {
    result.transport = false;
    result.status = 0;
    result.error = "https begin failed";
    ++failures_;
    setError(result.error);
    client.stop();
    if (log_ != nullptr) {
      log_->warn("SPOT", "HTTP %s %s: cannot begin TLS connection",
                 method_text.c_str(), path_prefix.c_str());
    }
    return result;
  }
  http.addHeader("User-Agent", "vulpdex/" VULPDEX_VERSION);
  if (bearer != nullptr && bearer[0] != '\0') {
    http.addHeader("Authorization", String("Bearer ") + bearer);
  } else if (basic != nullptr && basic[0] != '\0') {
    http.addHeader("Authorization", String("Basic ") + basic);
  }
  if (content_type != nullptr && body.length() > 0) {
    http.addHeader("Content-Type", content_type);
  }
  // Spotify answers 411 Length Required when a PUT/POST has no body and no
  // Content-Length. HTTPClient only adds the header for a non-empty payload.
  if (body.length() == 0 &&
      (method_text == "PUT" || method_text == "POST")) {
    http.addHeader("Content-Length", "0");
  }

  uint32_t started = millis();
  int code = 0;
  if (method_text == "GET") {
    code = http.GET();
  } else if (method_text == "PUT") {
    code = http.PUT(body);
  } else if (method_text == "POST") {
    code = http.POST(body);
  } else if (method_text == "DELETE") {
    code = http.sendRequest("DELETE");
  } else {
    code = http.sendRequest(method_text.c_str());
  }

  ++requests_;
  last_status_ = code;
  last_request_ms_ = millis() - started;
  if (log_ != nullptr) {
    log_->debug("SPOT", "HTTP %s %s remote %s", method_text.c_str(),
                path_prefix.c_str(), client.remoteIP().toString().c_str());
  }
  if (code > 0) {
    result.transport = true;
    result.status = code;
    // Never call getString() for a 204 or a response with no Content-Length.
    // HTTPClient would wait for the keep-alive connection to close, which the
    // server never does, and the worker would hang.
    if (code != 204) {
      int size = http.getSize();
      if (size > 0) {
        result.body = http.getString();
      }
    }
    String retry = http.header("Retry-After");
    if (retry.length() > 0) {
      result.retry_after = retry.toInt();
      last_retry_after_ = result.retry_after;
    } else {
      result.retry_after = 0;
      last_retry_after_ = 0;
    }
    if (code >= 400) {
      ++failures_;
      setError(String("HTTP ") + code);
      if (log_ != nullptr) {
        log_->warn("SPOT", "HTTP %s %s -> %d (%lu ms)",
                   method_text.c_str(), path_prefix.c_str(), code,
                   static_cast<unsigned long>(last_request_ms_));
      }
    } else {
      if (log_ != nullptr) {
        log_->info("SPOT", "HTTP %s %s -> %d (%lu ms)",
                   method_text.c_str(), path_prefix.c_str(), code,
                   static_cast<unsigned long>(last_request_ms_));
      }
    }
  } else {
    result.transport = false;
    result.status = code;
    result.error = http.errorToString(code);
    ++failures_;
    setError(result.error);
    if (log_ != nullptr) {
      log_->warn("SPOT", "HTTP %s %s transport error %d: %s (%lu ms)",
                 method_text.c_str(), path_prefix.c_str(), code,
                 result.error.c_str(),
                 static_cast<unsigned long>(last_request_ms_));
    }
  }
  const String conn_header = http.header("Connection");
  http.end();
  // A failed or refused request can leave a half-drained keep-alive socket.
  // Drop it so the next request starts a clean TLS connection.
  if (code < 0 || (code > 0 && code >= 400)) {
    client.stop();
  }
  if (log_ != nullptr) {
    log_->debug("SPOT", "HTTP %s %s code=%d conn=%s client_after=%d",
                method_text.c_str(), path_prefix.c_str(), code,
                conn_header.length() > 0 ? conn_header.c_str() : "none",
                client.connected() ? 1 : 0);
  }
  return result;
}

bool SpotifyClient::parseTokenResponse(const String& body, String& error) {
  JsonDoc doc;
  String parse_error;
  if (!doc.parse(body, parse_error)) {
    error = String("token response is not valid JSON: ") + parse_error;
    return false;
  }
  const JsonValue* token = doc.root()->get("access_token");
  if (token == nullptr || !token->isString() || token->text.length() == 0) {
    error = "token response missing access_token";
    return false;
  }
  long expires_in = jsonLong(doc.root()->get("expires_in"), 0);
  if (expires_in <= 0) {
    expires_in = 3600;
  }
  access_token_ = token->text;
  uint32_t lifetime = static_cast<uint32_t>(expires_in) * 1000UL;
  uint32_t early = kEarlyRefreshMs;
  if (lifetime <= early * 2) {
    early = lifetime / 2;
  }
  expires_at_ms_ = millis() + lifetime - early;
  const JsonValue* scope = doc.root()->get("scope");
  if (scope != nullptr && scope->isString()) {
    scopes_ = scope->text;
  }
  return true;
}

bool SpotifyClient::refreshToken(String& error) {
  error = "";
  String cid;
  String csec;
  String rtok;
  if (cred_mutex_ != nullptr) {
    xSemaphoreTake(cred_mutex_, portMAX_DELAY);
  }
  cid = client_id_;
  csec = client_secret_;
  rtok = active_refresh_token_.length() > 0 ? active_refresh_token_
                                            : refresh_token_;
  if (cred_mutex_ != nullptr) {
    xSemaphoreGive(cred_mutex_);
  }
  if (cid.length() == 0 || csec.length() == 0 || rtok.length() == 0) {
    error = "spotify is not configured";
    return false;
  }
  String body = "grant_type=refresh_token&refresh_token=" + urlEncode(rtok);
  String basic = base64Encode(cid + ":" + csec);
  Result result = doRequest(kAccountsHost, accounts_client_, "POST", "/api/token",
                            body, "application/x-www-form-urlencoded", nullptr,
                            basic.c_str(), false);
  // The accounts connection is not kept: it is used once per hour.
  accounts_client_.stop();

  if (!result.transport || result.status != 200) {
    String detail = result.error.length() > 0 ? result.error : String("HTTP ") + result.status;
    if (result.body.length() > 0) {
      JsonDoc doc;
      String parse_error;
      if (doc.parse(result.body, parse_error)) {
        String code = jsonString(doc.root()->get("error"), "");
        String description = jsonString(doc.root()->get("error_description"), "");
        if (code.length() > 0) {
          detail = code;
          if (description.length() > 0) {
            detail += ": ";
            detail += description;
          }
        }
      }
    }
    bool first_failure = !auth_failed_;
    bool network_failure = !result.transport;
    bool rejected = result.transport && result.status >= 400;
    uint32_t retry_ms = network_failure ? kNetworkRetryMs : kAuthRetryMs;
    auth_failed_ = true;
    auth_rejected_ = rejected;
    token_retry_at_ms_ = millis() + retry_ms;
    last_error_ = String("token refresh failed: ") + detail;
    error = last_error_;
    if (first_failure && log_ != nullptr) {
      log_->error("SPOT", "token refresh failed: %s; retry in %lu s",
                  detail.c_str(), static_cast<unsigned long>(retry_ms / 1000));
    }
    return false;
  }

  if (!parseTokenResponse(result.body, error)) {
    auth_failed_ = true;
    auth_rejected_ = false;
    token_retry_at_ms_ = millis() + kNetworkRetryMs;
    last_error_ = error;
    if (log_ != nullptr) {
      log_->error("SPOT", "%s; retry in %lu s", error.c_str(),
                  static_cast<unsigned long>(kNetworkRetryMs / 1000));
    }
    return false;
  }

  ++token_refreshes_;
  auth_failed_ = false;
  auth_rejected_ = false;
  token_retry_at_ms_ = 0;
  last_error_.clear();
  if (log_ != nullptr) {
    log_->info("SPOT", "token refreshed (expires in %lu s, scope %u chars)",
               static_cast<unsigned long>(
                   (static_cast<int32_t>(expires_at_ms_ - millis()) + 999) / 1000),
               static_cast<unsigned>(scopes_.length()));
  }
  return true;
}

bool SpotifyClient::ensureToken(String& error) {
  error = "";
  if (!configured_) {
    error = "spotify is not configured";
    return false;
  }
  uint32_t now = millis();
  if (access_token_.length() > 0 &&
      static_cast<int32_t>(expires_at_ms_ - now) > 0) {
    return true;
  }
  if (auth_failed_) {
    if (static_cast<int32_t>(token_retry_at_ms_ - now) > 0) {
      error = last_error_.length() > 0 ? last_error_
                                       : String("spotify authentication failed");
      return false;
    }
    auth_failed_ = false;
  }
  return refreshToken(error);
}

SpotifyClient::Result SpotifyClient::request(const char* method,
                                             const String& path,
                                             const String& body,
                                             const char* content_type) {
  Result result;
  if (!begun_) {
    result.error = "spotify client not started";
    return result;
  }
  if (!configured_) {
    result.error = "spotify is not configured";
    setError(result.error);
    return result;
  }
  if (forced_429_seconds_ > 0) {
    result.transport = true;
    result.status = 429;
    result.retry_after = forced_429_seconds_;
    last_status_ = 429;
    last_retry_after_ = forced_429_seconds_;
    forced_429_seconds_ = 0;
    ++rate_limits_;
    if (log_ != nullptr) {
      log_->warn("SPOT", "synthetic 429 returned (Retry-After %d s)",
                 result.retry_after);
    }
    return result;
  }

  String token_error;
  if (!ensureToken(token_error)) {
    result.error = token_error;
    return result;
  }

  result = doRequest(kApiHost, api_client_, method, path, body, content_type,
                     access_token_.c_str(), nullptr, true);

  if (result.transport && result.status == 401) {
    invalidateToken("401 from API");
    if (ensureToken(token_error)) {
      result = doRequest(kApiHost, api_client_, method, path, body,
                         content_type, access_token_.c_str(), nullptr, false);
    } else {
      result.error = token_error;
    }
  }
  if (result.transport && result.status == 429) {
    ++rate_limits_;
  }
  if (result.transport && result.status == 401) {
    auth_failed_ = true;
    token_retry_at_ms_ = millis() + kAuthRetryMs;
    last_error_ = "unauthorized (401)";
    if (log_ != nullptr) {
      log_->error("SPOT", "API returned 401 after refresh; requests paused");
    }
  }
  return result;
}

bool SpotifyClient::commandOk(const Result& result, String& error) {
  if (result.transport && statusOk(result.status)) {
    return true;
  }
  if (!result.transport) {
    error = result.error.length() > 0 ? result.error : String("transport error");
  } else {
    error = String("HTTP ") + result.status;
  }
  return false;
}

bool SpotifyClient::test(String& error, String& account, String& scopes) {
  error = "";
  account = "";
  scopes = "";
  if (!ensureToken(error)) {
    return false;
  }
  Result result = request("GET", "/v1/me");
  if (!result.transport || !statusJsonOk(result.status)) {
    error = result.transport ? String("HTTP ") + result.status : result.error;
    return false;
  }
  JsonDoc doc;
  String parse_error;
  if (!doc.parse(result.body, parse_error)) {
    error = String("profile response is not valid JSON: ") + parse_error;
    return false;
  }
  String display = jsonString(doc.root()->get("display_name"), "");
  String id = jsonString(doc.root()->get("id"), "");
  account_ = display.length() > 0 ? display : id;
  account = account_;
  scopes = scopes_;
  if (log_ != nullptr) {
    log_->info("SPOT", "account check ok (%s), scope %u chars",
               display.length() > 0 ? "display name present" : "id only",
               static_cast<unsigned>(scopes_.length()));
  }
  return account_.length() > 0;
}

bool SpotifyClient::testNow(String& error, String& account, String& scopes) {
  error = "";
  account = "";
  scopes = "";
  if (busy_) {
    error = "a Spotify request is in progress; retry in a moment";
    return false;
  }
  bool ok = test(error, account, scopes);
  publishSnapshot();
  return ok;
}

bool SpotifyClient::fetchDevices(std::vector<SpotifyDeviceInfo>& out,
                                 String& error) {
  out.clear();
  error = "";
  Result result = request("GET", "/v1/me/player/devices");
  if (!result.transport || !statusJsonOk(result.status)) {
    error = result.transport ? String("HTTP ") + result.status : result.error;
    return false;
  }
  JsonDoc doc;
  String parse_error;
  if (!doc.parse(result.body, parse_error)) {
    error = String("devices response is not valid JSON: ") + parse_error;
    return false;
  }
  const JsonValue* devices = doc.root()->get("devices");
  if (devices == nullptr || !devices->isArray()) {
    error = "devices response missing the devices array";
    return false;
  }
  for (const JsonValue* item : devices->items) {
    if (item == nullptr || !item->isObject()) {
      continue;
    }
    SpotifyDeviceInfo device;
    device.id = jsonString(item->get("id"), "");
    device.name = jsonString(item->get("name"), "");
    device.type = jsonString(item->get("type"), "");
    const JsonValue* active = item->get("is_active");
    device.active = active != nullptr && active->type == JsonValue::kBool &&
                    active->boolean;
    const JsonValue* restricted = item->get("is_restricted");
    device.restricted = restricted != nullptr &&
                        restricted->type == JsonValue::kBool &&
                        restricted->boolean;
    const JsonValue* volume = item->get("volume_percent");
    if (volume != nullptr && volume->isNumber()) {
      device.volume_percent = static_cast<int>(volume->number);
    }
    if (device.name.length() > 0) {
      out.push_back(device);
    }
  }
  return true;
}

bool SpotifyClient::fetchPlayer(SpotifyPlayerState& out, String& error) {
  out = SpotifyPlayerState();
  error = "";
  Result result = request("GET", "/v1/me/player");
  if (result.transport && result.status == 204) {
    return true;
  }
  if (!result.transport || !statusJsonOk(result.status)) {
    error = result.transport ? String("HTTP ") + result.status : result.error;
    return false;
  }
  if (result.body.length() == 0) {
    return true;
  }
  JsonDoc doc;
  String parse_error;
  if (!doc.parse(result.body, parse_error)) {
    error = String("player response is not valid JSON: ") + parse_error;
    return false;
  }
  const JsonValue* root = doc.root();
  if (root == nullptr || !root->isObject()) {
    error = "player response is not an object";
    return false;
  }
  out.valid = true;
  const JsonValue* playing = root->get("is_playing");
  out.playing = playing != nullptr && playing->type == JsonValue::kBool &&
                playing->boolean;
  const JsonValue* device = root->get("device");
  if (device != nullptr && device->isObject()) {
    out.device_id = jsonString(device->get("id"), "");
    out.device_name = jsonString(device->get("name"), "");
    const JsonValue* volume = device->get("volume_percent");
    if (volume != nullptr && volume->isNumber()) {
      out.volume_percent = static_cast<int>(volume->number);
    }
  }
  out.progress_ms = jsonLong(root->get("progress_ms"), 0);
  const JsonValue* context = root->get("context");
  if (context != nullptr && context->isObject()) {
    out.context_uri = jsonString(context->get("uri"), "");
  }
  const JsonValue* item = root->get("item");
  if (item != nullptr && item->isObject()) {
    out.track_name = jsonString(item->get("name"), "");
    out.track_id = jsonString(item->get("id"), "");
    out.item_type = jsonString(item->get("type"), "");
    out.duration_ms = jsonLong(item->get("duration_ms"), 0);
    const JsonValue* artists = item->get("artists");
    if (artists != nullptr && artists->isArray() && !artists->items.empty()) {
      const JsonValue* first = artists->items[0];
      if (first != nullptr && first->isObject()) {
        out.artist_name = jsonString(first->get("name"), "");
      }
    }
    if (out.artist_name.length() == 0) {
      const JsonValue* show = item->get("show");
      if (show != nullptr && show->isObject()) {
        out.artist_name = jsonString(show->get("name"), "");
      }
    }
  }
  const JsonValue* shuffle = root->get("shuffle_state");
  out.shuffle = shuffle != nullptr && shuffle->type == JsonValue::kBool &&
                shuffle->boolean;
  out.repeat = jsonString(root->get("repeat_state"), "");
  return true;
}

bool SpotifyClient::transfer(const String& device_id, bool play, String& error) {
  String body = "{\"device_ids\":[" + jsonQuote(device_id) + "],\"play\":";
  body += play ? "true}" : "false}";
  Result result = request("PUT", "/v1/me/player", body);
  return commandOk(result, error);
}

bool SpotifyClient::playContext(const String& device_id,
                                const String& context_uri, long position_ms,
                                String& error) {
  String path = "/v1/me/player/play?device_id=" + urlEncode(device_id);
  String body = "{\"context_uri\":" + jsonQuote(context_uri);
  if (position_ms > 0) {
    body += ",\"position_ms\":";
    body += String(static_cast<long long>(position_ms));
  }
  body += "}";
  Result result = request("PUT", path, body);
  return commandOk(result, error);
}

bool SpotifyClient::resume(const String& device_id, String& error) {
  String path = "/v1/me/player/play?device_id=" + urlEncode(device_id);
  Result result = request("PUT", path, String());
  return commandOk(result, error);
}

bool SpotifyClient::pause(const String& device_id, String& error) {
  String path = "/v1/me/player/pause?device_id=" + urlEncode(device_id);
  Result result = request("PUT", path, String());
  return commandOk(result, error);
}

bool SpotifyClient::next(const String& device_id, String& error) {
  String path = "/v1/me/player/next?device_id=" + urlEncode(device_id);
  Result result = request("POST", path, String());
  return commandOk(result, error);
}

bool SpotifyClient::previous(const String& device_id, String& error) {
  String path = "/v1/me/player/previous?device_id=" + urlEncode(device_id);
  Result result = request("POST", path, String());
  return commandOk(result, error);
}

bool SpotifyClient::setVolume(const String& device_id, int percent,
                              String& error) {
  if (percent < 0) {
    percent = 0;
  }
  if (percent > 100) {
    percent = 100;
  }
  String path = "/v1/me/player/volume?volume_percent=" + String(percent) +
                "&device_id=" + urlEncode(device_id);
  Result result = request("PUT", path, String());
  return commandOk(result, error);
}

bool SpotifyClient::setShuffle(const String& device_id, bool on, String& error) {
  String path = "/v1/me/player/shuffle?state=";
  path += on ? "true" : "false";
  path += "&device_id=" + urlEncode(device_id);
  Result result = request("PUT", path, String());
  return commandOk(result, error);
}

bool SpotifyClient::setRepeat(const String& device_id, const String& state,
                              String& error) {
  String path = "/v1/me/player/repeat?state=" + urlEncode(state) +
                "&device_id=" + urlEncode(device_id);
  Result result = request("PUT", path, String());
  return commandOk(result, error);
}

bool SpotifyClient::fetchLike(const String& track_id, bool& liked,
                              String& error) {
  liked = false;
  error = "";
  if (track_id.length() == 0) {
    error = "no track id";
    return false;
  }
  Result result = request(
      "GET", "/v1/me/tracks/contains?ids=" + urlEncode(track_id));
  if (!result.transport) {
    error = result.error.length() > 0 ? result.error : String("transport error");
    return false;
  }
  if (result.status == 403) {
    if (log_ != nullptr) {
      log_->warn("SPOT", "library read 403: %.160s", result.body.c_str());
    }
    error =
        "Spotify refused the library request (HTTP 403). Re-authenticate this "
        "user so the token grants user-library-read. If it persists, check the "
        "app's Development Mode allowlist.";
    return false;
  }
  if (!statusJsonOk(result.status)) {
    error = String("HTTP ") + result.status;
    return false;
  }
  JsonDoc doc;
  String parse_error;
  if (!doc.parse(result.body, parse_error)) {
    error = String("contains response is not valid JSON: ") + parse_error;
    return false;
  }
  const JsonValue* root = doc.root();
  if (root == nullptr || !root->isArray() || root->items.empty()) {
    error = "contains response is not a non-empty array";
    return false;
  }
  const JsonValue* first = root->items[0];
  if (first == nullptr || first->type != JsonValue::kBool) {
    error = "contains response is not boolean";
    return false;
  }
  liked = first->boolean;
  return true;
}

bool SpotifyClient::setLike(const String& track_id, bool liked,
                            String& error) {
  error = "";
  if (track_id.length() == 0) {
    error = "no track id";
    return false;
  }
  Result result = request(liked ? "PUT" : "DELETE",
                          "/v1/me/tracks?ids=" + urlEncode(track_id));
  if (result.transport && statusOk(result.status)) {
    return true;
  }
  if (result.transport && result.status == 403) {
    if (log_ != nullptr) {
      log_->warn("SPOT", "library write 403: %.160s", result.body.c_str());
    }
    error =
        "Spotify refused the like change (HTTP 403). Re-authenticate this user "
        "so the token grants user-library-modify (Add User again).";
    return false;
  }
  if (!result.transport) {
    error = result.error.length() > 0 ? result.error : String("transport error");
  } else {
    error = String("HTTP ") + result.status;
  }
  return false;
}

void SpotifyClient::setError(const String& error) { last_error_ = error; }

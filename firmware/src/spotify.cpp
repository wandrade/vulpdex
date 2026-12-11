#include "spotify.h"

#include <HTTPClient.h>
#include <WiFi.h>
#include <mbedtls/sha256.h>
#include <math.h>
#include <limits.h>
#include <new>
#include <stdio.h>
#include <time.h>
#include <string.h>

#include <utility>

#include "crash_breadcrumb.h"
#include "json_util.h"
#include "log.h"
#include "memory_guard.h"
#include "nvs_guard.h"
#include "network.h"
#include "spotify_ca.h"
#include "tls_arena.h"
#include "version.h"

namespace {

const char kApiHost[] = "api.spotify.com";
const char kAccountsHost[] = "accounts.spotify.com";

// measured worker high-water was ~5.5 KB before the recursive JSON parse;
// 12 KB keeps a safe reserve for the deepest player documents
constexpr uint32_t kWorkerStack = 16384;

// detect a tls allocation failure so it can be reported clearly
bool isAllocError(const String& error) {
  return error.indexOf("Memory allocation") >= 0 ||
         error.indexOf("memory allocation") >= 0 ||
         error.indexOf("alloc failed") >= 0 ||
         error.indexOf("no mem") >= 0;
}

// accept success responses with or without a body
bool statusOk(int status) {
  return status == 200 || status == 202 || status == 204;
}

// accept only responses that carry json
bool statusJsonOk(int status) { return status == 200; }

// rate-limited heap trace for the request path. The task name makes it easy to
// separate the worker from the web and mqtt tasks in the log.
uint32_t g_last_heap_log_ms = 0;
void logRequestHeap(LogService* log, const char* phase, const char* method,
                    const String& path, uint32_t bytes) {
  if (log == nullptr) {
    return;
  }
  const uint32_t now = millis();
  if (g_last_heap_log_ms != 0 && now - g_last_heap_log_ms < 5000) {
    return;
  }
  g_last_heap_log_ms = now;
  log->debug("SPOT", "%s %s %s %uB free=%lu largest=%lu task=spotify",
             phase != nullptr ? phase : "request",
             method != nullptr ? method : "GET", path.c_str(),
             static_cast<unsigned>(bytes),
             static_cast<unsigned long>(ESP.getFreeHeap()),
             static_cast<unsigned long>(ESP.getMaxAllocHeap()));
}

// map an operation to a short log label
const char* opName(SpotifyOp op) {
  switch (op) {
    case SpotifyOp::FetchDevices:
      return "fetch_devices";
    case SpotifyOp::FetchPlayer:
      return "fetch_player";
    case SpotifyOp::FetchPlaylistName:
      return "fetch_playlist_name";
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
    case SpotifyOp::Seek:
      return "seek";
    case SpotifyOp::SetVolume:
      return "volume";
    case SpotifyOp::SetShuffle:
      return "shuffle";
    case SpotifyOp::SetRepeat:
      return "repeat";
    case SpotifyOp::Authorize:
      return "authorize";
    case SpotifyOp::None:
    default:
      return "none";
  }
}


// encode bytes for the pkce challenge and state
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
  // padding is omitted in url-safe base64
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

// map one base64 character to its value
int base64UrlValue(char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '-') return 62;
  if (c == '_') return 63;
  return -1;
}

// decode a url-safe state value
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

// scopes requested when the user signs in
const char kAuthorizeScopes[] =
    "user-read-private user-read-email playlist-read-private "
    "playlist-read-collaborative user-modify-playback-state "
    "user-follow-read user-read-playback-state "
    "user-read-recently-played user-read-playback-position user-top-read";

// ---------------------------------------------------------------------------
// Streaming /v1/me/player extractor.
//
// The player document carries album images, show metadata and other nested
// data the UI never reads. Building a JsonDoc tree for it needs one large
// transient allocation, which is what fails first on this device. This scanner
// walks the body exactly once, keeps only a small fixed container stack and
// copies the handful of fields the UI uses into fixed stack buffers.
// ---------------------------------------------------------------------------

enum class PlayerContainer : uint8_t {
  Root,
  Device,
  Item,
  Context,
  Artists,
  Other,
};

enum : uint8_t {
  kPlayerStateKey = 0,
  kPlayerStateColon,
  kPlayerStateValue,
  kPlayerStateAfter,
  kPlayerStateArrayValue,
  kPlayerStateArrayAfter,
};

constexpr size_t kPlayerMaxDepth = 16;
constexpr size_t kPlayerKeyCap = 24;
constexpr size_t kPlayerIdCap = 64;
constexpr size_t kPlayerNameCap = 128;
constexpr size_t kPlayerContextCap = 160;
constexpr size_t kPlayerRepeatCap = 16;

struct PlayerFrame {
  PlayerContainer kind = PlayerContainer::Other;
  bool is_array = false;
  uint8_t state = kPlayerStateValue;
  int index = 0;
  bool artist0 = false;
  bool show = false;
  bool after_comma = false;
  char opened_key[kPlayerKeyCap] = {0};
};

bool isJsonSpace(char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

bool isJsonDigit(char c) { return c >= '0' && c <= '9'; }

int jsonHexValue(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// encode one code point into a capped byte buffer
void appendUtf8(char* out, size_t cap, size_t& len, uint32_t cp) {
  if (out == nullptr) {
    return;
  }
  if (cp <= 0x7F) {
    if (len < cap) out[len++] = static_cast<char>(cp);
  } else if (cp <= 0x7FF) {
    if (len < cap) out[len++] = static_cast<char>(0xC0 | (cp >> 6));
    if (len < cap) out[len++] = static_cast<char>(0x80 | (cp & 0x3F));
  } else if (cp <= 0xFFFF) {
    if (len < cap) out[len++] = static_cast<char>(0xE0 | (cp >> 12));
    if (len < cap) out[len++] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    if (len < cap) out[len++] = static_cast<char>(0x80 | (cp & 0x3F));
  } else {
    if (len < cap) out[len++] = static_cast<char>(0xF0 | (cp >> 18));
    if (len < cap) out[len++] = static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
    if (len < cap) out[len++] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    if (len < cap) out[len++] = static_cast<char>(0x80 | (cp & 0x3F));
  }
}

// Read one JSON string starting at the opening quote. The value is decoded
// into out when out is non-null, truncated to cap bytes, and never allocates.
bool parseJsonString(const String& body, size_t& pos, char* out, size_t cap,
                     size_t& out_len) {
  out_len = 0;
  if (pos >= body.length() || body[pos] != '"') {
    return false;
  }
  ++pos;
  while (pos < body.length()) {
    const char c = body[pos++];
    if (c == '"') {
      if (out != nullptr) {
        out[out_len] = '\0';
      }
      return true;
    }
    if (static_cast<unsigned char>(c) < 0x20) {
      return false;
    }
    if (c != '\\') {
      if (out != nullptr && out_len < cap) {
        out[out_len++] = c;
      }
      continue;
    }
    if (pos >= body.length()) {
      return false;
    }
    const char esc = body[pos++];
    if (esc == 'u') {
      if (pos + 4 > body.length()) {
        return false;
      }
      uint32_t cp = 0;
      for (int k = 0; k < 4; ++k) {
        const int h = jsonHexValue(body[pos + k]);
        if (h < 0) {
          return false;
        }
        cp = (cp << 4) | static_cast<uint32_t>(h);
      }
      pos += 4;
      // join a surrogate pair when it is well formed
      if (cp >= 0xD800 && cp <= 0xDBFF) {
        bool valid_low = pos + 6 <= body.length() &&
                         body[pos] == '\\' && body[pos + 1] == 'u';
        uint32_t low = 0;
        if (valid_low) {
          for (int k = 0; k < 4; ++k) {
            const int h = jsonHexValue(body[pos + 2 + k]);
            if (h < 0) {
              valid_low = false;
              break;
            }
            low = (low << 4) | static_cast<uint32_t>(h);
          }
        }
        if (valid_low && low >= 0xDC00 && low <= 0xDFFF) {
          cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
          pos += 6;
        } else {
          cp = 0xFFFD;
        }
      } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
        cp = 0xFFFD;
      }
      appendUtf8(out, cap, out_len, cp);
      continue;
    }
    char decoded = 0;
    switch (esc) {
      case '"': decoded = '"'; break;
      case '\\': decoded = '\\'; break;
      case '/': decoded = '/'; break;
      case 'b': decoded = '\b'; break;
      case 'f': decoded = '\f'; break;
      case 'n': decoded = '\n'; break;
      case 'r': decoded = '\r'; break;
      case 't': decoded = '\t'; break;
      default: return false;
    }
    if (out != nullptr && out_len < cap) {
      out[out_len++] = decoded;
    }
  }
  return false;
}

bool matchJsonLiteral(const String& body, size_t& pos, const char* literal) {
  const size_t n = strlen(literal);
  if (pos + n > body.length()) {
    return false;
  }
  for (size_t k = 0; k < n; ++k) {
    if (body[pos + k] != literal[k]) {
      return false;
    }
  }
  pos += n;
  return true;
}

// Parse a JSON number into its integer part. Fractions and exponents are
// validated but discarded because every tracked numeric field is integral.
bool parseJsonNumber(const String& body, size_t& pos, long& value) {
  const size_t len = body.length();
  size_t p = pos;
  bool negative = false;
  if (p < len && body[p] == '-') {
    negative = true;
    ++p;
  }
  if (p >= len) {
    return false;
  }
  long magnitude = 0;
  if (body[p] == '0') {
    ++p;
  } else if (body[p] >= '1' && body[p] <= '9') {
    while (p < len && isJsonDigit(body[p])) {
      const int digit = body[p] - '0';
      if (magnitude > (LONG_MAX - digit) / 10) {
        magnitude = LONG_MAX;
      } else {
        magnitude = magnitude * 10 + digit;
      }
      ++p;
    }
  } else {
    return false;
  }
  if (p < len && body[p] == '.') {
    ++p;
    if (p >= len || !isJsonDigit(body[p])) {
      return false;
    }
    while (p < len && isJsonDigit(body[p])) {
      ++p;
    }
  }
  if (p < len && (body[p] == 'e' || body[p] == 'E')) {
    ++p;
    if (p < len && (body[p] == '+' || body[p] == '-')) {
      ++p;
    }
    if (p >= len || !isJsonDigit(body[p])) {
      return false;
    }
    while (p < len && isJsonDigit(body[p])) {
      ++p;
    }
  }
  value = negative ? -magnitude : magnitude;
  pos = p;
  return true;
}

// One-pass extractor for /v1/me/player. Returns false only for malformed or
// truncated input. Valid follows the old contract: is_playing and item must
// both be present for the state to be usable.
bool parsePlayerStreaming(const String& body, SpotifyPlayerState& out,
                          String& error) {
  error = "";
  char device_id[kPlayerIdCap + 1] = {0};
  char device_name[kPlayerNameCap + 1] = {0};
  char track_name[kPlayerNameCap + 1] = {0};
  char artist_name[kPlayerNameCap + 1] = {0};
  char show_name[kPlayerNameCap + 1] = {0};
  char context_uri[kPlayerContextCap + 1] = {0};
  char repeat_state[kPlayerRepeatCap + 1] = {0};
  long progress_ms = 0;
  long duration_ms = 0;
  long volume_percent = -1;
  bool playing = false;
  bool shuffle = false;
  bool saw_is_playing = false;
  bool saw_item = false;

  const size_t len = body.length();
  size_t pos = 0;
  while (pos < len && isJsonSpace(body[pos])) {
    ++pos;
  }
  if (pos >= len || body[pos] != '{') {
    error = "expected a json object";
    return false;
  }
  ++pos;

  PlayerFrame stack[kPlayerMaxDepth];
  stack[0].kind = PlayerContainer::Root;
  stack[0].state = kPlayerStateKey;
  size_t depth = 1;
  char pending_key[kPlayerKeyCap] = {0};

  // Parse one value under the current container. Returns false on a malformed
  // token or excessive nesting.
  auto parse_value = [&]() -> bool {
    PlayerFrame& parent = stack[depth - 1];
    const bool in_array = parent.is_array;
    const int element = in_array ? parent.index++ : -1;
    parent.after_comma = false;
    const char c = body[pos];
    auto key_is = [&](const char* key) {
      return !in_array && strcmp(pending_key, key) == 0;
    };
    if (!in_array && parent.kind == PlayerContainer::Root) {
      if (key_is("is_playing")) {
        saw_is_playing = true;
      }
      if (key_is("item")) {
        saw_item = true;
      }
    }

    if (c == '{' || c == '[') {
      const bool is_array = c == '[';
      PlayerContainer kind = PlayerContainer::Other;
      bool show = false;
      bool artist0 = false;
      if (is_array) {
        if (!in_array && parent.kind == PlayerContainer::Item &&
            key_is("artists")) {
          kind = PlayerContainer::Artists;
        }
      } else if (!in_array) {
        if (parent.kind == PlayerContainer::Root) {
          if (key_is("device")) {
            kind = PlayerContainer::Device;
          } else if (key_is("item")) {
            kind = PlayerContainer::Item;
          } else if (key_is("context")) {
            kind = PlayerContainer::Context;
          }
        } else if (parent.kind == PlayerContainer::Item &&
                   key_is("show")) {
          show = true;
        }
      } else if (parent.kind == PlayerContainer::Artists && element == 0) {
        artist0 = true;
      }
      if (depth >= kPlayerMaxDepth) {
        error = "nesting too deep";
        return false;
      }
      PlayerFrame child;
      child.kind = kind;
      child.is_array = is_array;
      child.state = is_array ? kPlayerStateArrayValue : kPlayerStateKey;
      child.artist0 = artist0;
      child.show = show;
      if (!in_array) {
        strncpy(child.opened_key, pending_key, kPlayerKeyCap - 1);
      }
      parent.state =
          in_array ? kPlayerStateArrayAfter : kPlayerStateAfter;
      stack[depth++] = child;
      ++pos;
      return true;
    }

    if (c == '"') {
      char* target = nullptr;
      size_t cap = 0;
      if (!in_array) {
        if (parent.kind == PlayerContainer::Root &&
            key_is("repeat_state")) {
          target = repeat_state;
          cap = kPlayerRepeatCap;
        } else if (parent.kind == PlayerContainer::Context &&
                   key_is("uri")) {
          target = context_uri;
          cap = kPlayerContextCap;
        } else if (parent.kind == PlayerContainer::Device &&
                   key_is("id")) {
          target = device_id;
          cap = kPlayerIdCap;
        } else if (parent.kind == PlayerContainer::Device &&
                   key_is("name")) {
          target = device_name;
          cap = kPlayerNameCap;
        } else if (parent.kind == PlayerContainer::Item &&
                   key_is("name")) {
          target = track_name;
          cap = kPlayerNameCap;
        } else if (parent.kind == PlayerContainer::Other &&
                   parent.artist0 && key_is("name")) {
          target = artist_name;
          cap = kPlayerNameCap;
        } else if (parent.kind == PlayerContainer::Other && parent.show &&
                   key_is("name")) {
          target = show_name;
          cap = kPlayerNameCap;
        }
      }
      size_t captured = 0;
      if (!parseJsonString(body, pos, target, cap, captured)) {
        error = "invalid string";
        return false;
      }
      parent.state =
          in_array ? kPlayerStateArrayAfter : kPlayerStateAfter;
      return true;
    }

    if (c == '-' || isJsonDigit(c)) {
      long value = 0;
      if (!parseJsonNumber(body, pos, value)) {
        error = "invalid number";
        return false;
      }
      if (!in_array) {
        if (parent.kind == PlayerContainer::Root &&
            key_is("progress_ms")) {
          progress_ms = value;
        } else if (parent.kind == PlayerContainer::Item &&
                   key_is("duration_ms")) {
          duration_ms = value;
        } else if (parent.kind == PlayerContainer::Device &&
                   key_is("volume_percent")) {
          volume_percent = static_cast<int>(value);
        }
      }
      parent.state =
          in_array ? kPlayerStateArrayAfter : kPlayerStateAfter;
      return true;
    }

    if (c == 't' || c == 'f' || c == 'n') {
      if (c == 't') {
        if (!matchJsonLiteral(body, pos, "true")) {
          error = "invalid literal";
          return false;
        }
        if (!in_array && parent.kind == PlayerContainer::Root &&
            key_is("is_playing")) {
          playing = true;
        } else if (!in_array && parent.kind == PlayerContainer::Root &&
                   key_is("shuffle_state")) {
          shuffle = true;
        }
      } else if (c == 'f') {
        if (!matchJsonLiteral(body, pos, "false")) {
          error = "invalid literal";
          return false;
        }
        if (!in_array && parent.kind == PlayerContainer::Root &&
            key_is("is_playing")) {
          playing = false;
        } else if (!in_array && parent.kind == PlayerContainer::Root &&
                   key_is("shuffle_state")) {
          shuffle = false;
        }
      } else {
        if (!matchJsonLiteral(body, pos, "null")) {
          error = "invalid literal";
          return false;
        }
        // a null resets the tracked field to its empty value
        if (!in_array) {
          if (parent.kind == PlayerContainer::Root) {
            if (key_is("is_playing")) {
              playing = false;
            } else if (key_is("shuffle_state")) {
              shuffle = false;
            } else if (key_is("repeat_state")) {
              repeat_state[0] = '\0';
            } else if (key_is("progress_ms")) {
              progress_ms = 0;
            }
          } else if (parent.kind == PlayerContainer::Device) {
            if (key_is("id")) {
              device_id[0] = '\0';
            } else if (key_is("name")) {
              device_name[0] = '\0';
            } else if (key_is("volume_percent")) {
              volume_percent = -1;
            }
          } else if (parent.kind == PlayerContainer::Context &&
                     key_is("uri")) {
            context_uri[0] = '\0';
          } else if (parent.kind == PlayerContainer::Item) {
            if (key_is("name")) {
              track_name[0] = '\0';
            } else if (key_is("duration_ms")) {
              duration_ms = 0;
            }
          } else if (parent.kind == PlayerContainer::Other) {
            if (parent.artist0 && key_is("name")) {
              artist_name[0] = '\0';
            } else if (parent.show && key_is("name")) {
              show_name[0] = '\0';
            }
          }
        }
      }
      parent.state =
          in_array ? kPlayerStateArrayAfter : kPlayerStateAfter;
      return true;
    }

    error = "unexpected character";
    return false;
  };

  bool closed = false;
  while (!closed) {
    while (pos < len && isJsonSpace(body[pos])) {
      ++pos;
    }
    if (pos >= len) {
      error = "truncated json";
      return false;
    }
    PlayerFrame& top = stack[depth - 1];
    const char c = body[pos];
    if (top.is_array) {
      if (top.state == kPlayerStateArrayAfter) {
        if (c == ',') {
          ++pos;
          top.state = kPlayerStateArrayValue;
          top.after_comma = true;
          continue;
        }
        if (c == ']') {
          --depth;
          ++pos;
          continue;
        }
        error = "expected ',' or ']'";
        return false;
      }
      if (c == ']') {
        if (top.after_comma) {
          error = "trailing comma";
          return false;
        }
        --depth;
        ++pos;
        continue;
      }
      if (!parse_value()) {
        return false;
      }
      continue;
    }

    if (top.state == kPlayerStateKey) {
      if (c == '}') {
        if (top.after_comma) {
          error = "trailing comma";
          return false;
        }
        --depth;
        ++pos;
        if (depth == 0) {
          closed = true;
        }
        continue;
      }
      if (c != '"') {
        error = "expected an object key";
        return false;
      }
      size_t key_len = 0;
      if (!parseJsonString(body, pos, pending_key, kPlayerKeyCap - 1,
                           key_len)) {
        error = "invalid object key";
        return false;
      }
      top.state = kPlayerStateColon;
      continue;
    }
    if (top.state == kPlayerStateColon) {
      if (c != ':') {
        error = "expected ':'";
        return false;
      }
      ++pos;
      top.state = kPlayerStateValue;
      continue;
    }
    if (top.state == kPlayerStateValue) {
      if (!parse_value()) {
        return false;
      }
      continue;
    }
    // kPlayerStateAfter
    if (c == ',') {
      ++pos;
      top.state = kPlayerStateKey;
      top.after_comma = true;
      continue;
    }
    if (c == '}') {
      --depth;
      ++pos;
      if (depth == 0) {
        closed = true;
      }
      continue;
    }
    error = "expected ',' or '}'";
    return false;
  }

  while (pos < len && isJsonSpace(body[pos])) {
    ++pos;
  }
  if (pos != len) {
    error = "trailing content";
    return false;
  }

  out.playing = playing;
  out.shuffle = shuffle;
  out.progress_ms = progress_ms;
  out.duration_ms = duration_ms;
  out.volume_percent = volume_percent;
  out.device_id = device_id;
  out.device_name = device_name;
  out.context_uri = context_uri;
  out.track_name = track_name;
  out.artist_name = artist_name[0] != '\0' ? artist_name : show_name;
  out.repeat = repeat_state;
  out.valid = saw_is_playing && saw_item;
  return true;
}

}

void SpotifyClient::begin(LogService& log) {
  log_ = &log;
  begun_ = true;
  // open the nvs namespace used for credentials
  if (!nvs_open_) {
    nvs_open_ = prefs_.begin("spotify", false);
    if (!nvs_open_) {
      log_->warn("SPOT", "cannot open NVS namespace 'spotify'; credentials RAM only");
    }
  }
  // load saved credentials and clear stale login state
  loadCredentials();
  
  
  clearAuthorization();

  
  
  
  // pin the spotify roots and set tls timeouts
  api_client_.setCACert(kSpotifyCaBundle);
  accounts_client_.setCACert(kSpotifyCaBundle);
  
  api_client_.setHandshakeTimeout(8);
  accounts_client_.setHandshakeTimeout(8);
  api_client_.setTimeout(10);
  accounts_client_.setTimeout(10);

  // create the state lock, queue and worker task
  state_mutex_ = xSemaphoreCreateRecursiveMutex();
  auth_sem_ = xSemaphoreCreateBinary();
  queue_ = xQueueCreate(2, sizeof(Job*));
  if (state_mutex_ != nullptr && auth_sem_ != nullptr && queue_ != nullptr) {
    BaseType_t created = xTaskCreate(workerThunk, "spotify", kWorkerStack, this,
                                     1, &worker_);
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

// a job that runs past the bounded TLS/HTTP envelope is treated as stalled
bool SpotifyClient::workerStalled(uint32_t now_ms) const {
  if (!job_active_ || job_started_ms_ == 0) {
    return false;
  }
  // 45 s covers the 8 s handshake plus 10 s HTTP timeout and one retry
  return (now_ms - job_started_ms_) > 45000UL;
}

// delete and recreate the worker after a stall
bool SpotifyClient::workerRecover(const char* reason) {
  if (worker_ == nullptr || queue_ == nullptr) {
    return false;
  }
  // never delete a worker that holds the shared state lock: its recursive
  // mutex would stay locked. Try briefly, then defer to the supervisor.
  bool held = false;
  if (state_mutex_ != nullptr) {
    held = xSemaphoreTakeRecursive(state_mutex_, pdMS_TO_TICKS(500)) == pdTRUE;
    if (!held) {
      log_->error("SPOT",
                  "worker recovery skipped (%s): state lock still held",
                  reason != nullptr ? reason : "stalled");
      return false;
    }
  }
  // drain queued jobs so the new worker starts clean
  Job* queued = nullptr;
  while (xQueueReceive(queue_, &queued, 0) == pdTRUE) {
    delete queued;
  }
  TaskHandle_t old = worker_;
  worker_ = nullptr;
  job_active_ = false;
  job_started_ms_ = 0;
  busy_ = false;
  cancel_poll_ = false;
  BaseType_t created = xTaskCreate(workerThunk, "spotify", kWorkerStack, this,
                                   1, &worker_);
  if (created != pdPASS) {
    worker_ = old;
    if (held) {
      xSemaphoreGiveRecursive(state_mutex_);
    }
    log_->error("SPOT", "worker recovery failed: cannot recreate task");
    return false;
  }
  if (held) {
    xSemaphoreGiveRecursive(state_mutex_);
  }
  if (old != nullptr) {
    vTaskDelete(old);
  }
  log_->warn("SPOT", "worker recreated after %s",
             reason != nullptr ? reason : "stall");
  return true;
}

// request a cache drop; the worker applies it between jobs
void SpotifyClient::requestDropCaches() {
  drop_caches_requested_ = true;
}

// release TLS clients, HTTP buffers and DNS caches; worker task only
void SpotifyClient::applyCachesDrop() {
  api_http_.end();
  api_client_.stop();
  accounts_http_.end();
  accounts_client_.stop();
  lockState();
  api_cache_.valid = false;
  accounts_cache_.valid = false;
  caches_dropped_ = true;
  unlockState();
}

// close both keep-alive transports and free their header buffers. The next
// api request reconnects lazily through doRequest. Used before the accounts
// handshake because a live api.spotify.com TLS session fragments the heap at
// exactly the moment the token refresh needs a contiguous allocation.
void SpotifyClient::releaseTransports(const char* reason) {
  (void)reason;
  api_http_.end();
  api_client_.stop();
  accounts_http_.end();
  accounts_client_.stop();
}

// take the single client state lock
void SpotifyClient::lockState() const {
  if (state_mutex_ != nullptr) {
    xSemaphoreTakeRecursive(state_mutex_, portMAX_DELAY);
  }
}

// release the single client state lock
void SpotifyClient::unlockState() const {
  if (state_mutex_ != nullptr) {
    xSemaphoreGiveRecursive(state_mutex_);
  }
}

void SpotifyClient::workerThunk(void* arg) {
  static_cast<SpotifyClient*>(arg)->workerLoop();
}

void SpotifyClient::workerLoop() {
  for (;;) {
    Job* job = nullptr;
    // wait for a job, but wake once a second so a memory-pressure cache drop
    // requested by the main loop runs on the worker, never on the caller
    if (xQueueReceive(queue_, &job, pdMS_TO_TICKS(1000)) != pdTRUE ||
        job == nullptr) {
      if (drop_caches_requested_) {
        drop_caches_requested_ = false;
        applyCachesDrop();
      }
      // low heap: give the TLS buffers back immediately, not after the idle gap
      if ((MemoryGuard::low() || !MemoryGuard::hasHeadroom()) &&
          (api_client_.connected() || accounts_client_.connected())) {
        releaseTransports("low memory idle");
        logHeapEvidence("idle_low");
      }
      // no job for a while: release the api keep-alive so its TLS buffers
      // return to the heap instead of holding the largest free block
      if (api_client_.connected() && last_api_activity_ms_ != 0 &&
          millis() - last_api_activity_ms_ >= kApiIdleCloseMs) {
        api_http_.end();
        api_client_.stop();
        last_api_activity_ms_ = 0;
        log_->debug("SPOT",
                    "api keep-alive closed after idle; free=%lu largest=%lu",
                    static_cast<unsigned long>(ESP.getFreeHeap()),
                    static_cast<unsigned long>(ESP.getMaxAllocHeap()));
      }
      continue;
    }
    if (drop_caches_requested_) {
      drop_caches_requested_ = false;
      applyCachesDrop();
    }
    // drop both TLS sessions before a job under pressure: keeping them alive
    // stalled the device after the first fetch, so the release stays
    if (MemoryGuard::low() || !MemoryGuard::hasHeadroom()) {
      releaseTransports("low memory before job");
      logHeapEvidence("job_low");
    }
    SpotifyResult result;
    result.op = job->op;
    result.seq = job->seq;
    result.from_change = job->from_change;
    job_started_ms_ = millis();
    // how long the request sat in the queue before the worker picked it up
    result.queue_ms = job->queued_ms != 0 && job_started_ms_ >= job->queued_ms
                          ? job_started_ms_ - job->queued_ms
                          : 0;
    job_active_ = true;
    // drop a queued periodic poll when a user command is waiting
    const bool poll =
        job->op == SpotifyOp::FetchPlayer || job->op == SpotifyOp::FetchDevices;
    if (poll && cancel_poll_) {
      cancel_poll_ = false;
      ++polls_cancelled_;
      result.ok = false;
      result.attempted = false;
      result.error = "poll superseded by a user command";
      log_->debug("SPOT", "worker %s cancelled for a user command",
                  opName(result.op));
    } else {
      if (!poll) {
        cancel_poll_ = false;
      }
      executeJob(*job, result);
    }
    job_active_ = false;
    job_started_ms_ = 0;
    result.ready_ms = millis();
    last_op_ms_ = result.duration_ms;
    const uint32_t seq = job->seq;
    delete job;
    // release both TLS sessions between operations when the heap is tight
    if (MemoryGuard::low() || !MemoryGuard::hasHeadroom()) {
      releaseTransports("low memory after job");
    }
    // the result carries its own status; never overwrite it with a stale one
    publishSnapshot();
    // per-job outcome is debug; the playback layer reports real failures and
    // state changes once
    log_->debug("SPOT", "worker %s -> %s (%s)", opName(result.op),
                result.ok ? "ok" : "failed",
                result.ok ? "" : result.error.c_str());
    if (result.op == SpotifyOp::Authorize) {
      bool current = false;
      lockState();
      // discard a result from a superseded authorization attempt
      current = seq == auth_generation_;
      if (current) {
        auth_pending_ = false;
        auth_result_ = std::move(result);
      }
      unlockState();
      if (current) {
        // wake the owner loop waiting on authorization
        xSemaphoreGive(auth_sem_);
      }
    } else {
      // store the result for the next poll
      lockState();
      result_ = std::move(result);
      unlockState();
    }
    // let the LED and other lower-priority work run between jobs
    taskYIELD();
  }
}

void SpotifyClient::executeJob(const Job& job, SpotifyResult& result) {
  // fault test: hold this job in a delay so the supervisor sees a stall
  const uint32_t debug_stall = debug_stall_job_ms_;
  if (debug_stall > 0) {
    debug_stall_job_ms_ = 0;
    log_->warn("SPOT", "fault test: stalling worker job for %lu ms",
               static_cast<unsigned long>(debug_stall));
    vTaskDelay(pdMS_TO_TICKS(debug_stall));
  }
  // transport starts unknown for every job
  last_transport_ = false;
  last_attempted_ = false;
  lockState();
  last_status_ = 0;
  last_retry_after_ = 0;
  unlockState();
  const uint32_t op_start_ms = millis();
  last_http_ms_ = 0;
  switch (job.op) {
    case SpotifyOp::FetchDevices:
      result.ok = fetchDevices(result.devices, result.error);
      break;
    case SpotifyOp::FetchPlayer:
      result.ok = fetchPlayer(result.player, result.error);
      break;
    case SpotifyOp::FetchPlaylistName:
      result.context_uri = job.a;
      result.ok = fetchPlaylistName(job.a, result.display_name, result.error);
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
    case SpotifyOp::Seek:
      result.ok = seek(job.a, job.number, result.error);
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
    case SpotifyOp::Authorize:
      result.ok = authorize(job.a, job.b, job.c, result);
      break;
    case SpotifyOp::None:
    default:
      result.error = "unknown Spotify operation";
      break;
  }
  result.transport = last_transport_;
  result.attempted = last_attempted_;
  result.duration_ms = millis() - op_start_ms;
  result.http_ms = last_http_ms_;
  // the last request in this job owns the status
  lockState();
  result.status = last_status_;
  result.retry_after = result.transport && last_status_ == 429
                           ? last_retry_after_
                           : 0;
  unlockState();
  // one allocation-free boot summary once TLS has actually used the arena
  TlsArena::logSummaryOnce();
}

bool SpotifyClient::enqueue(SpotifyOp op, const String& a, const String& b,
                            int number, bool flag, uint32_t seq,
                            const String& c) {
  // no worker means no work can ever finish; never claim to be busy
  if (queue_ == nullptr || worker_ == nullptr) {
    return false;
  }
  // consume the origin tag exactly once. Every command op is by definition a
  // change; fetch polls are only a change when the caller says so.
  const bool command =
      op == SpotifyOp::Transfer || op == SpotifyOp::PlayContext ||
      op == SpotifyOp::Resume || op == SpotifyOp::Pause ||
      op == SpotifyOp::Next || op == SpotifyOp::Previous ||
      op == SpotifyOp::Seek || op == SpotifyOp::SetVolume ||
      op == SpotifyOp::SetShuffle || op == SpotifyOp::SetRepeat;
  const bool from_change = next_from_change_ || command;
  next_from_change_ = false;
  // claim the single request slot
  lockState();
  if (busy_) {
    unlockState();
    return false;
  }
  busy_ = true;
  unlockState();
  // copy the arguments onto the heap for the worker; malloc keeps a failed
  // allocation from reaching the aborting global operator new
  void* raw = malloc(sizeof(Job));
  if (raw == nullptr) {
    lockState();
    busy_ = false;
    unlockState();
    return false;
  }
  Job* job = new (raw) Job();
  job->op = op;
  job->a = a;
  job->b = b;
  job->c = c;
  job->number = number;
  job->flag = flag;
  job->seq = seq;
  job->queued_ms = millis();
  job->from_change = from_change;
  // hand the job to the worker queue
  if (xQueueSend(queue_, &job, 0) != pdTRUE) {
    lockState();
    busy_ = false;
    unlockState();
    delete job;
    return false;
  }
  return true;
}

// queue read and test requests
bool SpotifyClient::startFetchDevices() { return enqueue(SpotifyOp::FetchDevices); }
bool SpotifyClient::startFetchPlayer() { return enqueue(SpotifyOp::FetchPlayer); }
bool SpotifyClient::startFetchPlaylistName(const String& context_uri) {
  return enqueue(SpotifyOp::FetchPlaylistName, context_uri);
}
bool SpotifyClient::startTest() { return enqueue(SpotifyOp::Test); }

// queue a device transfer
bool SpotifyClient::startTransfer(const String& device_id, bool play) {
  return enqueue(SpotifyOp::Transfer, device_id, String(), 0, play);
}

// queue context playback on a device
bool SpotifyClient::startPlayContext(const String& device_id,
                                     const String& context_uri) {
  return enqueue(SpotifyOp::PlayContext, device_id, context_uri);
}

// queue context playback from a saved position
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

bool SpotifyClient::startSeek(const String& device_id, int position_ms) {
  if (position_ms < 0) {
    position_ms = 0;
  }
  return enqueue(SpotifyOp::Seek, device_id, String(), position_ms);
}

// queue volume and playback mode changes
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

bool SpotifyClient::startAuthorize(const String& code,
                                   const String& verifier,
                                   const String& redirect_uri) {
  if (queue_ == nullptr || worker_ == nullptr) {
    return false;
  }
  // drain a stale wake-up before arming this attempt
  if (auth_sem_ != nullptr) {
    while (xSemaphoreTake(auth_sem_, 0) == pdTRUE) {
    }
  }
  // arm a new generation and drop any old result
  lockState();
  const uint32_t seq = ++auth_generation_;
  auth_pending_ = true;
  auth_result_ = SpotifyResult();
  unlockState();
  if (!enqueue(SpotifyOp::Authorize, code, verifier, 0, false, seq,
               redirect_uri)) {
    lockState();
    if (auth_generation_ == seq) {
      auth_pending_ = false;
    }
    unlockState();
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
    // the worker may still be running; never release the request slot here
    return false;
  }
  // take ownership of the stored result
  bool got = false;
  lockState();
  if (auth_result_.op == SpotifyOp::Authorize &&
      auth_result_.seq == auth_generation_) {
    out = std::move(auth_result_);
    auth_result_ = SpotifyResult();
    auth_pending_ = false;
    busy_ = false;
    got = true;
  } else {
    // discard a stale result from a superseded attempt
    auth_result_ = SpotifyResult();
  }
  unlockState();
  return got;
}

bool SpotifyClient::takeResult(SpotifyResult& out) {
  if (state_mutex_ == nullptr) {
    return false;
  }
  bool got = false;
  // swap out a finished result if one exists
  lockState();
  if (result_.op != SpotifyOp::None) {
    out = std::move(result_);
    result_ = SpotifyResult();
    busy_ = false;
    got = true;
  }
  unlockState();
  return got;
}

void SpotifyClient::publishSnapshot() {
  if (state_mutex_ == nullptr) {
    return;
  }
  Snapshot snapshot;
  // copy every shared field under the single state lock
  lockState();
  snapshot.configured = configured_;
  snapshot.client_mask = maskId(client_id_);
  snapshot.secret_set = client_secret_.length() > 0;
  snapshot.refresh_set = refresh_token_.length() > 0;
  // derive token lifetime from the expiry time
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
  snapshot.auth_pending = auth_pending_;
  snapshot.transport_ok = transport_ok_;
  snapshot.transport_failures = transport_failures_;
  snapshot.time_synced = time_synced_;
  snapshot.last_error = last_error_;
  snapshot.account = account_;
  snapshot.scopes = scopes_;
  snapshot.scopes_known = scopes_known_;
  snapshot_ = std::move(snapshot);
  unlockState();
}

SpotifyClient::Snapshot SpotifyClient::snapshotCopy() const {
  Snapshot snapshot;
  if (state_mutex_ == nullptr) {
    return snapshot;
  }
  // take a consistent copy under the lock
  lockState();
  snapshot = snapshot_;
  unlockState();
  return snapshot;
}

bool SpotifyClient::appCredentialsSet() const {
  lockState();
  const bool set = client_id_.length() > 0 && client_secret_.length() > 0;
  unlockState();
  return set;
}

bool SpotifyClient::busy() const {
  lockState();
  const bool busy = busy_;
  unlockState();
  return busy;
}

bool SpotifyClient::authPending() const {
  lockState();
  const bool pending = auth_pending_;
  unlockState();
  return pending;
}

bool SpotifyClient::transportHealthy() const {
  lockState();
  const bool ok = transport_ok_;
  unlockState();
  return ok;
}

void SpotifyClient::setTimeSynced(bool synced) {
  lockState();
  const bool changed = time_synced_ != synced;
  time_synced_ = synced;
  if (synced) {
    time_gate_logged_ = false;
  }
  unlockState();
  if (!changed) {
    return;
  }
  log_->info("SPOT", "clock %s; Spotify requests %s",
             synced ? "synced (NTP)" : "not synced",
             synced ? "enabled" : "held until NTP");
  publishSnapshot();
}

bool SpotifyClient::timeSynced() const {
  lockState();
  const bool synced = time_synced_;
  unlockState();
  return synced;
}

bool SpotifyClient::hasToken() const {
  lockState();
  const bool present = access_token_.length() > 0;
  unlockState();
  return present;
}

bool SpotifyClient::hasSessionToken() const {
  lockState();
  const bool present = access_token_.length() > 0 ||
                       active_refresh_token_.length() > 0 ||
                       refresh_token_.length() > 0;
  unlockState();
  return present;
}

bool SpotifyClient::authRejected() const {
  lockState();
  const bool rejected = auth_rejected_;
  unlockState();
  return rejected;
}

String SpotifyClient::lastError() const { return snapshotCopy().last_error; }
int SpotifyClient::lastStatus() const { return snapshotCopy().last_status; }

bool SpotifyClient::loadCredentials() {
  lockState();
  // fall back to credentials already held in ram
  if (!nvs_open_) {
    configured_ = client_id_.length() > 0 && client_secret_.length() > 0;
    const bool ok = configured_;
    unlockState();
    return ok;
  }
  // read credentials from nvs
  client_id_ = prefs_.getString("cid", "");
  client_secret_ = prefs_.getString("csec", "");
  refresh_token_ = prefs_.getString("rtok", "");
  // app credentials are what "configured" means; a refresh token is optional
  // because a per-user token can drive the session on a fresh device
  configured_ = client_id_.length() > 0 && client_secret_.length() > 0;
  const bool ok = configured_;
  unlockState();
  return ok;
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
  String csec;
  // copy the app credentials under the lock
  lockState();
  cid = client_id_;
  csec = client_secret_;
  unlockState();
  if (cid.length() == 0 || csec.length() == 0) {
    error = "save the Spotify client id and secret first";
    return false;
  }
  // normalize the device url used as the return address
  String base = device_url;
  base.trim();
  while (base.endsWith("/")) {
    base.remove(base.length() - 1);
  }
  if (!base.startsWith("http://")) {
    error = "device URL must start with http://";
    return false;
  }
  // build the pkce verifier challenge and signed state
  const String verifier = randomUrlToken(64);
  const String nonce = randomUrlToken(32);
  uint8_t digest[32];
  mbedtls_sha256_ret(reinterpret_cast<const unsigned char*>(verifier.c_str()),
                     verifier.length(), digest, 0);
  const String challenge = base64UrlEncode(digest, sizeof(digest));
  // wrap the nonce and device url into the state value
  const String state_json = String("{\"n\":\"") + nonce + "\",\"d\":\"" +
                            base + "\"}";
  const String state = base64UrlEncode(
      reinterpret_cast<const uint8_t*>(state_json.c_str()), state_json.length());
  // remember the login state for the callback
  if (!NvsGuard::allowWrite(*log_, "spotify", "pkce") ||
      prefs_.putString("pkce_verifier", verifier) == 0 ||
      prefs_.putString("pkce_nonce", nonce) == 0 ||
      prefs_.putUInt("pkce_expiry", millis() + 600000) == 0) {
    error = "could not store the login state";
    return false;
  }
  // assemble the authorization url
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
  // check that a login is pending and not expired
  const String nonce = prefs_.getString("pkce_nonce", "");
  const uint32_t expiry = prefs_.getUInt("pkce_expiry", 0);
  if (nonce.length() == 0 ||
      static_cast<int32_t>(expiry - millis()) <= 0) {
    error = "login state expired or was not started";
    return false;
  }
  // decode and parse the returned state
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
  // confirm the device url is a plain http address
  if (d == nullptr || !d->isString() || !d->text.startsWith("http://")) {
    error = "login state device URL is invalid";
    return false;
  }
  device_url = d->text;
  return true;
}

String SpotifyClient::authorizationVerifier() {
  // read back the verifier saved for this login
  return prefs_.getString("pkce_verifier", "");
}

void SpotifyClient::clearAuthorization() {
  if (!nvs_open_) {
    return;
  }
  // drop any stored login state
  prefs_.remove("pkce_verifier");
  prefs_.remove("pkce_nonce");
  prefs_.remove("pkce_expiry");
}

bool SpotifyClient::authorize(const String& code, const String& verifier,
                              const String& redirect_uri, SpotifyResult& out) {
  out.op = SpotifyOp::Authorize;
  String cid;
  String csec;
  lockState();
  cid = client_id_;
  csec = client_secret_;
  unlockState();
  if (cid.length() == 0 || csec.length() == 0) {
    out.error = "spotify app credentials are not configured";
    return false;
  }

  // exchange the authorization code for tokens
  String body = "grant_type=authorization_code&code=" + urlEncode(code);
  body += "&redirect_uri=" + urlEncode(redirect_uri);
  body += "&client_id=" + urlEncode(cid);
  body += "&client_secret=" + urlEncode(csec);
  body += "&code_verifier=" + urlEncode(verifier);

  // the accounts host needs a fresh tls session; releasing the api keep-alive
  // and its header buffers buys the allocation room for the handshake
  releaseTransports("authorize");
  Result token = doRequest(kAccountsHost, accounts_client_, "POST", "/api/token",
                           body, "application/x-www-form-urlencoded", nullptr,
                           nullptr, false);
  accounts_client_.stop();
  // one retry after freeing everything when the handshake ran out of memory
  if (!token.transport && (isAllocError(token.error) ||
                           token.error.indexOf("TLS") >= 0)) {
    vTaskDelay(pdMS_TO_TICKS(250));
    releaseTransports("authorize retry");
    token = doRequest(kAccountsHost, accounts_client_, "POST", "/api/token",
                      body, "application/x-www-form-urlencoded", nullptr,
                      nullptr, false);
    accounts_client_.stop();
  }
  // report a failed exchange
  if (!token.transport || token.status != 200) {
    if (!token.transport && isAllocError(token.error)) {
      out.error = "insufficient memory, reboot and retry";
    } else {
      out.error = token.transport ? String("token exchange HTTP ") + token.status
                                  : token.error;
    }
    lockState();
    last_error_ = out.error;
    unlockState();
    log_->warn("SPOT", "authorization token exchange failed: %s",
               out.error.c_str());
    return false;
  }

  // parse the token response
  JsonDoc token_doc;
  String parse_error;
  if (!token_doc.parse(token.body, parse_error)) {
    out.error = "token response is not valid JSON";
    return false;
  }
  // pull the tokens and granted scopes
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

  

  // use the new token briefly to read the profile
  String old_access;
  uint32_t old_expires = 0;
  String old_scopes;
  bool old_scopes_known = false;
  String bearer;
  lockState();
  old_access = access_token_;
  old_expires = expires_at_ms_;
  old_scopes = scopes_;
  old_scopes_known = scopes_known_;
  access_token_ = access->text;
  expires_at_ms_ = millis() + static_cast<uint32_t>(expires_in) * 1000UL;
  // never substitute the requested scopes for an unreported grant
  scopes_ = (scope != nullptr && scope->isString()) ? scope->text : String();
  scopes_known_ = scope != nullptr && scope->isString();
  bearer = access_token_;
  unlockState();
  Result me = doRequest(kApiHost, api_client_, "GET", "/v1/me", "", nullptr,
                        bearer.c_str(), nullptr, false);
  // put the previous token state back
  lockState();
  access_token_ = old_access;
  expires_at_ms_ = old_expires;
  scopes_ = old_scopes;
  scopes_known_ = old_scopes_known;
  unlockState();
  api_client_.stop();
  // report a failed profile request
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
  // require the spotify user id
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
  // report only what the server granted; empty means it was not stated
  out.scopes = (scope != nullptr && scope->isString()) ? scope->text
                                                        : String();
  log_->info("SPOT", "authorization exchange ok for user %s (label '%s')",
             out.account.c_str(), out.display_name.c_str());
  return true;
}

void SpotifyClient::setActiveRefreshToken(const String& token,
                                          const String& label) {
  String next = token;
  next.trim();
  // swap the active token under the shared state lock
  lockState();
  const bool changed = next != active_refresh_token_;
  // a new token invalidates the current access token
  if (changed) {
    active_refresh_token_ = next;
    access_token_ = "";
    expires_at_ms_ = 0;
    token_retry_at_ms_ = 0;
    auth_failed_ = false;
    auth_rejected_ = false;
    // scopes belong to the previous token holder; mark them unknown
    scopes_.clear();
    scopes_known_ = false;
  }
  unlockState();
  // log which token source is now active
  if (changed) {
    log_->info("SPOT", "active token source: %s",
               next.length() > 0 ? label.c_str() : "app credential fallback");
    publishSnapshot();
  }
}

bool SpotifyClient::saveCredentials(const String& client_id,
                                    const String& client_secret,
                                    const String& refresh_token,
                                    String& error) {
  error = "";
  String cid = client_id;
  String csec = client_secret;
  String rtok = refresh_token;
  cid.trim();
  csec.trim();
  rtok.trim();
  lockState();
  // fill blank fields from the stored credentials
  if (cid.length() == 0) {
    cid = client_id_;
  }
  if (csec.length() == 0) {
    csec = client_secret_;
  }
  const bool rotated = cid != client_id_ || csec != client_secret_;
  if (rtok.length() == 0 && !rotated) {
    rtok = refresh_token_;
  }
  // only app credentials are required; a user token can supply the session
  if (cid.length() == 0 || csec.length() == 0) {
    unlockState();
    error = "client_id and client_secret are required";
    return false;
  }
  if (!nvs_open_) {
    unlockState();
    error = "spotify NVS namespace is unavailable";
    return false;
  }
  // save the credentials to nvs
  if (!NvsGuard::allowWrite(*log_, "spotify", "credentials")) {
    unlockState();
    error = "spotify credentials not persisted (NVS write failed)";
    return false;
  }
  bool ok = prefs_.putString("cid", cid) && prefs_.putString("csec", csec);
  if (ok) {
    if (rtok.length() == 0) {
      prefs_.remove("rtok");
    } else {
      ok = prefs_.putString("rtok", rtok);
    }
  }
  if (!ok) {
    unlockState();
    error = "failed to save spotify credentials";
    return false;
  }
  // publish the new credentials to the client state
  client_id_ = cid;
  client_secret_ = csec;
  refresh_token_ = rtok;
  configured_ = true;
  // rotating the app invalidates every token issued for the old app
  if (rotated) {
    active_refresh_token_.clear();
    log_->warn("SPOT",
               "app credentials changed; the active per-user token was "
               "cleared and users must sign in again");
  }
  // reset token and account state for the new credentials
  access_token_.clear();
  expires_at_ms_ = 0;
  token_retry_at_ms_ = 0;
  auth_failed_ = false;
  auth_rejected_ = false;
  account_.clear();
  scopes_.clear();
  scopes_known_ = false;
  last_error_.clear();
  unlockState();
  publishSnapshot();
  log_->info("SPOT", "credentials saved (refresh token %s)",
             rtok.length() > 0 ? "present" : "absent");
  return true;
}

String SpotifyClient::maskId(const String& value) {
  // mask credential and id values for display
  if (value.length() == 0) {
    return String();
  }
  if (value.length() <= 6) {
    return String("set");
  }
  return value.substring(0, 4) + "..." + value.substring(value.length() - 2);
}

void SpotifyClient::appendEscaped(String& out, const String& value) {
  // escape characters that cannot appear in json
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
  // assemble the config json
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
  out += "\",\"scopes_known\":";
  out += s.scopes_known ? "true" : "false";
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
  out += ",\"auth_pending\":";
  out += s.auth_pending ? "true" : "false";
  out += ",\"transport_ok\":";
  out += s.transport_ok ? "true" : "false";
  out += ",\"transport_failures\":";
  out += static_cast<unsigned long>(s.transport_failures);
  out += ",\"ntp_synced\":";
  out += s.time_synced ? "true" : "false";
  out += ",\"last_error\":\"";
  appendEscaped(out, s.last_error);
  out += "\",\"insecure_tls\":false,\"tls_pinned\":true}";
  return out;
}

String SpotifyClient::stateJson() const {
  // assemble the state json
  Snapshot s = snapshotCopy();
  String out;
  out.reserve(340);
  out += "{\"configured\":";
  out += s.configured ? "true" : "false";
  out += ",\"busy\":";
  out += busy() ? "true" : "false";
  out += ",\"scopes_known\":";
  out += s.scopes_known ? "true" : "false";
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
  out += ",\"auth_pending\":";
  out += s.auth_pending ? "true" : "false";
  out += ",\"transport_ok\":";
  out += s.transport_ok ? "true" : "false";
  out += ",\"ntp_synced\":";
  out += s.time_synced ? "true" : "false";
  out += ",\"last_error\":\"";
  appendEscaped(out, s.last_error);
  out += "\",\"account\":\"";
  appendEscaped(out, s.account);
  out += "\",\"tls_arena\":{\"size\":";
  out += static_cast<unsigned long>(TlsArena::size());
  out += ",\"used\":";
  out += static_cast<unsigned long>(TlsArena::used());
  out += ",\"high_water\":";
  out += static_cast<unsigned long>(TlsArena::highWater());
  out += ",\"failures\":";
  out += static_cast<unsigned long>(TlsArena::failures());
  out += "}}";
  return out;
}

void SpotifyClient::invalidateToken(const char* reason) {
  // force the next request to fetch a new token
  lockState();
  access_token_.clear();
  expires_at_ms_ = 0;
  unlockState();
  log_->info("SPOT", "access token invalidated: %s", reason);
}

void SpotifyClient::resetAuthFailure() {
  // clear the paused auth state
  lockState();
  auth_failed_ = false;
  auth_rejected_ = false;
  token_retry_at_ms_ = 0;
  last_error_.clear();
  unlockState();
}

void SpotifyClient::debugExpireToken() {
  // refuse while the worker is busy
  if (busy()) {
    log_->warn("SPOT", "debug: expire ignored, worker busy");
    return;
  }
  // push the expiry into the past
  lockState();
  const bool has_token = access_token_.length() > 0;
  if (has_token) {
    expires_at_ms_ = millis() - 1;
  }
  unlockState();
  if (has_token) {
    publishSnapshot();
    log_->warn("SPOT", "debug: access token forced expired; next request must refresh");
  } else {
    log_->warn("SPOT", "debug: no access token to expire");
  }
}

void SpotifyClient::debugForceWorkerStall(uint32_t ms) {
  if (ms == 0) {
    ms = 60000;
  }
  if (ms > 90000) {
    ms = 90000;
  }
  debug_stall_job_ms_ = ms;
  log_->warn("SPOT", "fault test: next worker job will stall %lu ms",
             static_cast<unsigned long>(ms));
}

void SpotifyClient::debugForceServerError(int code) {
  if (code < 500 || code > 599) {
    code = 503;
  }
  forced_5xx_code_ = code;
  log_->warn("SPOT", "debug: next request will return a synthetic %d", code);
}

void SpotifyClient::debugForceRateLimit(int seconds) {
  if (seconds < 1) {
    seconds = 1;
  }
  if (seconds > 300) {
    seconds = 300;
  }
  // arm the next request to return a rate limit
  lockState();
  forced_429_seconds_ = seconds;
  unlockState();
  log_->warn("SPOT", "debug: next request will return a synthetic 429 (%d s)", seconds);
}

bool SpotifyClient::debugSetHostIp(const String& host, const String& ip) {
  if (busy()) {
    return false;
  }
  IPAddress address;
  if (!address.fromString(ip)) {
    return false;
  }
  // pick the cache for the host
  HostCache* cache = nullptr;
  if (host == kApiHost) {
    cache = &api_cache_;
  } else if (host == kAccountsHost) {
    cache = &accounts_cache_;
  } else {
    return false;
  }
  lockState();
  // close the matching keep-alive so the pin is actually used on the next
  // request; the worker is idle here (busy() was checked above)
  if (cache == &api_cache_) {
    api_http_.end();
    api_client_.stop();
  } else {
    accounts_http_.end();
    accounts_client_.stop();
  }
  cache->valid = true;
  cache->ip = address;
  cache->resolved_ms = millis();
  unlockState();
  log_->warn("SPOT", "debug: %s pinned to %s", host.c_str(),
             address.toString().c_str());
  return true;
}

String SpotifyClient::base64Encode(const String& value) {
  static const char* table =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  String out;
  out.reserve(((value.length() + 2) / 3) * 4);
  size_t length = value.length();
  // encode three bytes at a time with padding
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
  // percent-encode everything outside the unreserved set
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
  // reuse an open connection
  if (client.connected()) {
    return true;
  }
  uint32_t now = millis();
  // resolve the host when the cache is missing or stale
  if (!cache.valid || (now - cache.resolved_ms) > kHostCacheMs) {
    IPAddress address;
    uint32_t started = millis();
    bool resolved = false;
    {
      // the lwIP resolver is shared with the MQTT worker and is not reentrant
      DnsGuard guard;
      resolved = WiFi.hostByName(host.c_str(), address);
    }
    if (!resolved) {
      cache.valid = false;
      error = String("dns lookup failed for ") + host;
      return false;
    }
    cache.ip = address;
    cache.valid = true;
    cache.resolved_ms = now;
    log_->debug("SPOT", "DNS %s -> %s (%lu ms)", host.c_str(),
                address.toString().c_str(),
                static_cast<unsigned long>(millis() - started));
  }
  // never hold two TLS sessions: drop the other host's keep-alive first
  if (&client == &api_client_) {
    if (accounts_client_.connected()) {
      accounts_http_.end();
      accounts_client_.stop();
    }
  } else if (&client == &accounts_client_) {
    if (api_client_.connected()) {
      api_http_.end();
      api_client_.stop();
    }
  }
  // always free the MQTT publish buffer before a tight TLS handshake; the
  // MQTT task will not reallocate while this worker is busy
  releaseMqttForHandshake(150);
  logHeapEvidence("tls_connect");
  // TLS record buffers and handshake state come from the static arena, so
  // heap fragmentation no longer blocks a handshake. Keep the old guard only
  // if the arena failed to register and mbedTLS would fall back to the heap.
  if (!TlsArena::registered() && ESP.getMaxAllocHeap() < 28672) {
    error = "TLS deferred: heap fragmented";
    log_->debug("SPOT",
                "TLS connect deferred: largest=%lu free=%lu",
                static_cast<unsigned long>(ESP.getMaxAllocHeap()),
                static_cast<unsigned long>(ESP.getFreeHeap()));
    cache.valid = false;
    return false;
  }
  // one connect attempt per request; the caller owns any retry policy
  const String ip = cache.ip.toString();
  log_->debug("SPOT",
              "TLS connect begin %s at %s heap free=%lu largest=%lu "
              "task=spotify",
              host.c_str(), ip.c_str(),
              static_cast<unsigned long>(ESP.getFreeHeap()),
              static_cast<unsigned long>(ESP.getMaxAllocHeap()));
  if (!client.connect(cache.ip, 443, host.c_str(), kSpotifyCaBundle, nullptr,
                      nullptr)) {
    // under critical heap, do not build error strings or log lines; that is
    // where the failing handshake used to take the device down
    if (ESP.getFreeHeap() < 8192 || ESP.getMaxAllocHeap() < 2048) {
      cache.valid = false;
      error = "low memory";
      return false;
    }
    // keep the resolved address for the error report before invalidating
    cache.valid = false;
    char tls_buf[128] = {0};
    client.lastError(tls_buf, sizeof(tls_buf));
    const String tls_error = tls_buf;
    String kind = "TLS";
    if (!timeSynced()) {
      kind = "TLS/time (clock not synced)";
    } else if (tls_error.indexOf("not yet valid") >= 0 ||
               tls_error.indexOf("expired") >= 0 ||
               tls_error.indexOf("ASN1") >= 0) {
      kind = "TLS/time (certificate date check)";
    }
    error = kind + String(" connect failed for ") + host + " at " + ip;
    if (tls_error.length() > 0) {
      error += String(": ") + tls_error;
    }
    const bool pressure = MemoryGuard::low();
    if (pressure) {
      error += String(" (low memory: free=") +
               String(MemoryGuard::freeHeap()) + " largest=" +
               String(MemoryGuard::largestBlock()) + ")";
      log_->error("SPOT",
                  "TLS connect failed under MEMORY PRESSURE for %s: "
                  "free=%lu largest=%lu floor=low",
                  host.c_str(),
                  static_cast<unsigned long>(MemoryGuard::freeHeap()),
                  static_cast<unsigned long>(MemoryGuard::largestBlock()));
    } else {
      log_->warn("SPOT",
                 "TLS connect failed for %s: heap free=%lu max_block=%lu",
                 host.c_str(),
                 static_cast<unsigned long>(ESP.getFreeHeap()),
                 static_cast<unsigned long>(ESP.getMaxAllocHeap()));
    }
    return false;
  }
  log_->debug("SPOT",
              "connected to %s at %s; free heap=%lu max_block=%lu",
              host.c_str(), ip.c_str(),
              static_cast<unsigned long>(ESP.getFreeHeap()),
              static_cast<unsigned long>(ESP.getMaxAllocHeap()));
  return true;
}

bool SpotifyClient::connectWithRecovery(WiFiClientSecure& client,
                                         const String& host, HostCache& cache,
                                         String& error) {
  if (connectHost(client, host, cache, error)) {
    return true;
  }
  if (!isAllocError(error)) {
    return false;
  }
  // free the MQTT publish buffer and every cached TLS/HTTP allocation, give
  // the allocator a moment, then retry the handshake exactly once
  releaseMqttForHandshake(250);
  releaseTransports("TLS allocation retry");
  client.stop();
  vTaskDelay(pdMS_TO_TICKS(120));
  error = "";
  if (connectHost(client, host, cache, error)) {
    return true;
  }
  if (isAllocError(error)) {
    scheduleTlsRestart("handshake allocation");
  }
  return false;
}

void SpotifyClient::releaseMqttForHandshake(uint32_t wait_ms) {
  if (memory_release_hook_ == nullptr) {
    return;
  }
  const bool ok = memory_release_hook_(wait_ms, memory_release_ctx_);
  if (log_ != nullptr) {
    log_->debug("SPOT", "mqtt buffer release for TLS handshake: %s",
                ok ? "ok" : "timeout");
  }
}

// rate-limited evidence: free/largest now plus the running minimums
void SpotifyClient::logHeapEvidence(const char* label) {
  if (log_ == nullptr) {
    return;
  }
  const uint32_t now = millis();
  if (last_heap_evidence_ms_ != 0 &&
      now - last_heap_evidence_ms_ < 10000UL) {
    return;
  }
  last_heap_evidence_ms_ = now;
  const uint32_t free_now = static_cast<uint32_t>(ESP.getFreeHeap());
  const uint32_t largest =
      static_cast<uint32_t>(ESP.getMaxAllocHeap());
  if (MemoryGuard::low()) {
    log_->warn("SPOT",
               "heap %s free=%lu largest=%lu min_free=%lu min_largest=%lu "
               "max_alloc=%lu",
               label != nullptr ? label : "evidence",
               static_cast<unsigned long>(free_now),
               static_cast<unsigned long>(largest),
               static_cast<unsigned long>(MemoryGuard::minFreeHeap()),
               static_cast<unsigned long>(MemoryGuard::minLargestBlock()),
               static_cast<unsigned long>(max_alloc_seen_));
  } else {
    log_->info("SPOT",
               "heap %s free=%lu largest=%lu min_free=%lu min_largest=%lu "
               "max_alloc=%lu",
               label != nullptr ? label : "evidence",
               static_cast<unsigned long>(free_now),
               static_cast<unsigned long>(largest),
               static_cast<unsigned long>(MemoryGuard::minFreeHeap()),
               static_cast<unsigned long>(MemoryGuard::minLargestBlock()),
               static_cast<unsigned long>(max_alloc_seen_));
  }
}

void SpotifyClient::scheduleTlsRestart(const char* reason) {
  if (tls_restart_scheduled_) {
    return;
  }
  const time_t now = time(nullptr);
  if (now < 1600000000) {
    log_->warn("SPOT",
               "TLS allocation failure but the clock is not valid; restart "
               "not scheduled");
    return;
  }
  Preferences prefs;
  if (prefs.begin("spotify", false)) {
    const uint32_t last = prefs.getULong("tls_rst", 0);
    const uint32_t stamp = static_cast<uint32_t>(now);
    if (last != 0 && stamp - last < 1800UL) {
      prefs.end();
      log_->warn("SPOT",
                 "TLS allocation failure; recovery restart suppressed (%lu s "
                 "since the last one)",
                 static_cast<unsigned long>(stamp - last));
      return;
    }
    if (!prefs.putULong("tls_rst", stamp)) {
      log_->warn("SPOT", "cannot persist the TLS restart timestamp");
    }
    prefs.end();
  } else {
    log_->warn("SPOT", "cannot open Spotify NVS for the TLS restart timestamp");
  }
  tls_restart_scheduled_ = true;
  log_->warn("SPOT",
             "TLS allocation failure (%s); automatic restart disabled, "
             "recovery deferred to the normal retry path",
             reason != nullptr ? reason : "handshake");
}

bool SpotifyClient::takeRestartRequest() {
  lockState();
  const bool requested = restart_requested_;
  restart_requested_ = false;
  unlockState();
  return requested;
}

SpotifyClient::Result SpotifyClient::doRequest(
    const String& host, WiFiClientSecure& client, const char* method,
    const String& path, const String& body, const char* content_type,
    const char* bearer, const char* basic, bool retry_401) {
  Result result;
  // normalize the method and strip the query for logs
  String method_text = method != nullptr ? String(method) : String("GET");
  String path_prefix = path;
  int query = path_prefix.indexOf('?');
  if (query >= 0) {
    path_prefix = path_prefix.substring(0, query);
  }

  // every request starts with a clean transport status
  lockState();
  last_status_ = 0;
  last_retry_after_ = 0;
  unlockState();

  // no wall clock means certificate dates cannot be validated
  if (!timeSynced()) {
    last_transport_ = false;
    last_attempted_ = false;
    result.transport = false;
    result.status = 0;
    result.error = "clock not synced (NTP pending)";
    lockState();
    ++failures_;
    last_error_ = result.error;
    const bool first = !time_gate_logged_;
    time_gate_logged_ = true;
    unlockState();
    if (first) {
      log_->info("SPOT",
                 "HTTP %s %s held: clock not synced, waiting for NTP",
                 method_text.c_str(), path_prefix.c_str());
    }
    return result;
  }

  // pick the host cache and issue exactly one connect attempt
  char crumb_op[32];
  snprintf(crumb_op, sizeof(crumb_op), "spot %s %.16s", method_text.c_str(),
           path_prefix.c_str());
  CrashBreadcrumb::Guard crumb(crumb_op, "spotify");
  logRequestHeap(log_, "begin", method_text.c_str(), path_prefix, 0);
  HostCache& cache = (host == kAccountsHost) ? accounts_cache_ : api_cache_;
  HTTPClient& http = (host == kAccountsHost) ? accounts_http_ : api_http_;
  String connect_error;
  if (!connectWithRecovery(client, host, cache, connect_error)) {
    last_transport_ = false;
    last_attempted_ = true;
    result.transport = false;
    result.status = 0;
    result.error = connect_error;
    lockState();
    ++failures_;
    const uint32_t streak = ++transport_failures_;
    transport_ok_ = false;
    last_error_ = result.error;
    unlockState();
    if (streak == 1) {
      log_->warn("SPOT", "HTTP %s %s: %s", method_text.c_str(),
                 path_prefix.c_str(), connect_error.c_str());
    } else {
      log_->debug("SPOT", "HTTP %s %s: %s (attempt %lu)", method_text.c_str(),
                  path_prefix.c_str(), connect_error.c_str(),
                  static_cast<unsigned long>(streak));
    }
    client.stop();
    return result;
  }

  // at most two sends: one retry when the server dropped the connection
  bool transport_fail = false;
  String failure_error;
  uint32_t started = millis();
  for (int attempt = 0; attempt < 2; ++attempt) {
    if (attempt > 0) {
      // the dropped socket cannot be reused
      client.stop();
      String retry_error;
      if (!connectWithRecovery(client, host, cache, retry_error)) {
        transport_fail = true;
        failure_error = retry_error;
        break;
      }
    }
    // tune reuse and timeouts for this host
    http.setReuse(host != kAccountsHost);
    http.setConnectTimeout(6000);
    http.setTimeout(8000);
    if (!http.begin(client, host, 443, path, true)) {
      http.end();
      transport_fail = true;
      failure_error = "https begin failed";
      break;
    }
    http.addHeader("User-Agent", "jukify/" JUKIFY_VERSION);
    if (bearer != nullptr && bearer[0] != '\0') {
      http.addHeader("Authorization", String("Bearer ") + bearer);
    } else if (basic != nullptr && basic[0] != '\0') {
      http.addHeader("Authorization", String("Basic ") + basic);
    }
    if (content_type != nullptr && body.length() > 0) {
      http.addHeader("Content-Type", content_type);
    }
    // empty bodies still need an explicit length
    if (body.length() == 0 &&
        (method_text == "PUT" || method_text == "POST")) {
      http.addHeader("Content-Length", "0");
    }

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
    lockState();
    last_status_ = code;
    unlockState();
    const String remote = client.remoteIP().toString();

    if (code <= 0) {
      http.end();
      // a lost connection gets exactly one fresh attempt
      if (code == HTTPC_ERROR_CONNECTION_LOST && attempt == 0) {
        log_->debug("SPOT", "HTTP %s %s connection lost; retrying once",
                    method_text.c_str(), path_prefix.c_str());
        continue;
      }
      client.stop();
      transport_fail = true;
      failure_error = http.errorToString(code);
      break;
    }

    // read the body: -1 means chunked, 0 means no body
    result.transport = true;
    result.status = code;
    result.body = "";
    bool chunked = false;
    if (code != 204) {
      const int size = http.getSize();
      chunked = size < 0;
      if (size != 0) {
        // defer a large response body unless there is a real contiguous block.
        // small bodies, especially the token response, only need a couple of
        // kilobytes and must not be refused by the optional-work floor.
        bool body_headroom = MemoryGuard::hasHeadroom();
        if (!body_headroom) {
          const bool small_known = size > 0 && size <= 2048;
          const bool token_call = path.startsWith("/api/token");
          if ((small_known || token_call) &&
              ESP.getFreeHeap() >= 8192 && ESP.getMaxAllocHeap() >= 2048) {
            body_headroom = true;
          }
        }
        if (!body_headroom) {
          releaseMqttForHandshake(50);
          body_headroom = MemoryGuard::hasHeadroom();
          if (!body_headroom) {
            const bool small_known = size > 0 && size <= 2048;
            const bool token_call = path.startsWith("/api/token");
            if ((small_known || token_call) &&
                ESP.getFreeHeap() >= 8192 && ESP.getMaxAllocHeap() >= 2048) {
              body_headroom = true;
            }
          }
          if (!body_headroom) {
            http.end();
            client.stop();
            transport_fail = true;
            failure_error = "low heap for response body";
            logHeapEvidence("resp_deferred");
            break;
          }
        }
        result.body = http.getString();
        if (result.body.length() > max_alloc_seen_) {
          max_alloc_seen_ = result.body.length();
        }
        logHeapEvidence("resp_body");
      }
    }
    // a declared length that does not match means a truncated body
    const String declared_header = http.header("Content-Length");
    const int declared = declared_header.length() > 0 ? declared_header.toInt() : 0;
    // capture the rate limit hint
    const String retry = http.header("Retry-After");
    result.retry_after = retry.length() > 0 ? retry.toInt() : 0;
    lockState();
    last_retry_after_ = result.retry_after;
    unlockState();
    http.end();

    const bool short_body =
        !chunked && declared > 0 &&
        static_cast<int>(result.body.length()) != declared;
    // never keep a chunked or truncated socket for reuse
    if (chunked || short_body) {
      client.stop();
    }
    if (short_body) {
      const unsigned got = static_cast<unsigned>(result.body.length());
      result.transport = false;
      result.status = 0;
      result.body = "";
      transport_fail = true;
      failure_error = String("short body (") + got + " of " + declared +
                      " bytes)";
      break;
    }
    if (code >= 400) {
      client.stop();
    }
    log_->debug("SPOT", "HTTP %s %s code=%d remote=%s chunked=%d bytes=%u",
                method_text.c_str(), path_prefix.c_str(), code,
                remote.c_str(), chunked ? 1 : 0,
                static_cast<unsigned>(result.body.length()));
    break;
  }

  last_request_ms_ = millis() - started;
  if (host == kApiHost) {
    // keep-alive is allowed during a burst, then released by the idle loop
    last_api_activity_ms_ = millis();
  }
  if (transport_fail) {
    last_transport_ = false;
    last_attempted_ = true;
    result.transport = false;
    result.status = 0;
    result.error = failure_error;
    lockState();
    ++failures_;
    const uint32_t streak = ++transport_failures_;
    transport_ok_ = false;
    last_status_ = 0;
    last_retry_after_ = 0;
    last_error_ = result.error.length() > 0 ? result.error
                                            : String("transport error");
    unlockState();
    if (streak == 1) {
      log_->warn("SPOT", "HTTP %s %s transport error: %s (%lu ms)",
                 method_text.c_str(), path_prefix.c_str(),
                 result.error.c_str(),
                 static_cast<unsigned long>(last_request_ms_));
    } else {
      log_->debug("SPOT", "HTTP %s %s transport error: %s (attempt %lu, %lu ms)",
                  method_text.c_str(), path_prefix.c_str(),
                  result.error.c_str(), static_cast<unsigned long>(streak),
                  static_cast<unsigned long>(last_request_ms_));
    }
    return result;
  }

  // the server answered over TLS; the link is healthy even on an error code
  last_transport_ = true;
  last_attempted_ = true;
  lockState();
  transport_ok_ = true;
  transport_failures_ = 0;
  if (result.status >= 400) {
    ++failures_;
    last_error_ = String("HTTP ") + result.status;
  }
  unlockState();
  if (result.status >= 400) {
    log_->warn("SPOT", "HTTP %s %s -> %d (%lu ms)", method_text.c_str(),
               path_prefix.c_str(), result.status,
               static_cast<unsigned long>(last_request_ms_));
  } else {
    log_->debug("SPOT", "HTTP %s %s -> %d (%lu ms)", method_text.c_str(),
                path_prefix.c_str(), result.status,
                static_cast<unsigned long>(last_request_ms_));
  }
  logRequestHeap(log_, "end", method_text.c_str(), path_prefix,
                 static_cast<uint32_t>(result.body.length()));
  return result;
}

void SpotifyClient::applyGrantedScopes(const String* granted) {
  // caller holds the state lock
  if (granted == nullptr) {
    // the server did not restate the grant; keep the last known truth
    return;
  }
  scopes_ = *granted;
  scopes_known_ = true;
}

bool SpotifyClient::parseTokenResponse(const String& body, String& error) {
  JsonDoc doc;
  String parse_error;
  if (!doc.parse(body, parse_error)) {
    error = String("token response is not valid JSON: ") + parse_error;
    return false;
  }
  // read the access token
  const JsonValue* token = doc.root()->get("access_token");
  if (token == nullptr || !token->isString() || token->text.length() == 0) {
    error = "token response missing access_token";
    return false;
  }
  // default the lifetime when the server omits it
  long expires_in = jsonLong(doc.root()->get("expires_in"), 0);
  if (expires_in <= 0) {
    expires_in = 3600;
  }
  // refresh early so requests do not race expiry
  uint32_t lifetime = static_cast<uint32_t>(expires_in) * 1000UL;
  uint32_t early = kEarlyRefreshMs;
  if (lifetime <= early * 2) {
    early = lifetime / 2;
  }
  // update the scopes only when the server reports the granted set
  const JsonValue* scope = doc.root()->get("scope");
  const bool scope_reported = scope != nullptr && scope->isString();
  String granted = scope_reported ? scope->text : String();
  lockState();
  access_token_ = token->text;
  expires_at_ms_ = millis() + lifetime - early;
  applyGrantedScopes(scope_reported ? &granted : nullptr);
  unlockState();
  return true;
}

bool SpotifyClient::refreshToken(String& error) {
  error = "";
  String cid;
  String csec;
  String rtok;
  // copy credentials and the active refresh token under the lock
  lockState();
  cid = client_id_;
  csec = client_secret_;
  rtok = active_refresh_token_.length() > 0 ? active_refresh_token_
                                            : refresh_token_;
  const bool user_token = active_refresh_token_.length() > 0;
  unlockState();
  // require the app credentials, then a token from either source
  if (cid.length() == 0 || csec.length() == 0) {
    error = "spotify app credentials are not configured";
    return false;
  }
  if (rtok.length() == 0) {
    error = user_token ? String("no Spotify user token is active")
                       : String("no Spotify user is signed in (use Add User)");
    return false;
  }
  // ask the accounts host for a new access token
  String body = "grant_type=refresh_token&refresh_token=" + urlEncode(rtok);
  String basic = base64Encode(cid + ":" + csec);
  // the api keep-alive holds a TLS session and HTTP header buffers that
  // fragment the heap exactly when the accounts handshake needs a contiguous
  // block. Drop them before the token POST, then let the next API request
  // reconnect lazily in doRequest. Polls are deferred by the heap monitor while
  // it reports low memory.
  if (MemoryGuard::low()) {
    MemoryGuard::notePollDeferred();
  }
  releaseTransports("token refresh");
  Result result = doRequest(kAccountsHost, accounts_client_, "POST", "/api/token",
                            body, "application/x-www-form-urlencoded", nullptr,
                            basic.c_str(), false);
  accounts_client_.stop();

  // one retry after a short settle when the first handshake could not get a
  // contiguous block; the failed attempt has already freed its partial state
  if (!result.transport && (isAllocError(result.error) ||
                            result.error.indexOf("TLS") >= 0)) {
    vTaskDelay(pdMS_TO_TICKS(250));
    releaseTransports("token refresh retry");
    result = doRequest(kAccountsHost, accounts_client_, "POST", "/api/token",
                       body, "application/x-www-form-urlencoded", nullptr,
                       basic.c_str(), false);
    accounts_client_.stop();
  }

  // build a useful error from a refused refresh
  if (!result.transport || result.status != 200) {
    const bool alloc_failure = !result.transport && isAllocError(result.error);
    String detail =
        alloc_failure
            ? String("memory pressure: no contiguous block for the token TLS "
                     "handshake (free=") +
                  String(MemoryGuard::freeHeap()) + " largest=" +
                  String(MemoryGuard::largestBlock()) + ")"
            : (result.error.length() > 0 ? result.error
                                         : String("HTTP ") + result.status);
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
  // pause retries and remember the failure
    bool first_failure = false;
    bool network_failure = !result.transport;
    bool rejected = result.transport && result.status >= 400;
    uint32_t retry_ms = network_failure ? kNetworkRetryMs : kAuthRetryMs;
    lockState();
    first_failure = !auth_failed_;
    auth_failed_ = true;
    auth_rejected_ = rejected;
    token_retry_at_ms_ = millis() + retry_ms;
    last_error_ = String("token refresh failed: ") + detail;
    error = last_error_;
    unlockState();
    // log only the first failure in a streak
    if (first_failure) {
      log_->error("SPOT", "token refresh failed: %s", detail.c_str());
    }
    publishSnapshot();
    return false;
  }

  // store the new token or record a parse failure
  if (!parseTokenResponse(result.body, error)) {
    lockState();
    auth_failed_ = true;
    auth_rejected_ = false;
    token_retry_at_ms_ = millis() + kNetworkRetryMs;
    last_error_ = error;
    unlockState();
    log_->error("SPOT", "token refresh failed: %s", error.c_str());
    return false;
  }

  // clear the failure state after a good refresh
  lockState();
  ++token_refreshes_;
  auth_failed_ = false;
  auth_rejected_ = false;
  token_retry_at_ms_ = 0;
  last_error_.clear();
  unlockState();
  log_->info("SPOT", "token refreshed");
  publishSnapshot();
  return true;
}

bool SpotifyClient::ensureToken(String& error) {
  error = "";
  lockState();
  const bool configured = configured_;
  const bool token_present = access_token_.length() > 0;
  const int32_t token_left = static_cast<int32_t>(expires_at_ms_ - millis());
  const bool failed = auth_failed_;
  const int32_t retry_left = static_cast<int32_t>(token_retry_at_ms_ - millis());
  const String last = last_error_;
  if (!configured) {
    unlockState();
    error = "spotify app credentials are not configured";
    return false;
  }
  // reuse a token that is still valid
  if (token_present && token_left > 0) {
    unlockState();
    return true;
  }
  // respect the retry window after a failure
  if (failed && retry_left > 0) {
    unlockState();
    error = last.length() > 0 ? last
                              : String("spotify authentication failed");
    return false;
  }
  if (failed) {
    auth_failed_ = false;
  }
  unlockState();
  // otherwise refresh now
  return refreshToken(error);
}

SpotifyClient::Result SpotifyClient::request(const char* method,
                                             const String& path,
                                             const String& body,
                                             const char* content_type) {
  Result result;
  // refuse requests before startup
  if (!begun_) {
    result.error = "spotify client not started";
    return result;
  }
  lockState();
  const bool configured = configured_;
  const int forced = forced_429_seconds_;
  if (forced > 0) {
    forced_429_seconds_ = 0;
  }
  unlockState();
  if (!configured) {
    result.error = "spotify app credentials are not configured";
    setError(result.error);
    return result;
  }
  // return the synthetic rate limit when armed
  if (forced > 0) {
    last_transport_ = true;
    last_attempted_ = false;
    result.transport = true;
    result.status = 429;
    result.retry_after = forced;
    lockState();
    last_status_ = 429;
    last_retry_after_ = forced;
    ++rate_limits_;
    unlockState();
    log_->warn("SPOT", "synthetic 429 returned (Retry-After %d s)",
               result.retry_after);
    return result;
  }

  // synthetic 5xx for the server-error fault test
  int forced_5xx = 0;
  lockState();
  forced_5xx = forced_5xx_code_;
  if (forced_5xx > 0) {
    forced_5xx_code_ = 0;
  }
  unlockState();
  if (forced_5xx > 0) {
    last_transport_ = true;
    last_attempted_ = false;
    result.transport = true;
    result.status = forced_5xx;
    lockState();
    last_status_ = forced_5xx;
    ++failures_;
    last_error_ = String("HTTP ") + forced_5xx;
    unlockState();
    log_->warn("SPOT", "synthetic %d returned for the fault test", forced_5xx);
    return result;
  }

  // make sure a token is available
  String token_error;
  if (!ensureToken(token_error)) {
    result.error = token_error;
    return result;
  }

  // copy the bearer so a refresh cannot swap it mid-request
  String bearer;
  lockState();
  bearer = access_token_;
  unlockState();
  uint32_t http_start_ms = millis();
  result = doRequest(kApiHost, api_client_, method, path, body, content_type,
                     bearer.c_str(), nullptr, true);
  last_http_ms_ = millis() - http_start_ms;

  // refresh once and retry after a 401
  if (result.transport && result.status == 401) {
    invalidateToken("401 from API");
    if (ensureToken(token_error)) {
      lockState();
      bearer = access_token_;
      unlockState();
      http_start_ms = millis();
      result = doRequest(kApiHost, api_client_, method, path, body,
                         content_type, bearer.c_str(), nullptr, false);
      last_http_ms_ = millis() - http_start_ms;
    } else {
      result.error = token_error;
    }
  }
  if (result.transport && result.status == 429) {
    lockState();
    ++rate_limits_;
    unlockState();
  }
  // pause requests when the retry is still rejected
  if (result.transport && result.status == 401) {
    lockState();
    auth_failed_ = true;
    token_retry_at_ms_ = millis() + kAuthRetryMs;
    last_error_ = "unauthorized (401)";
    unlockState();
    log_->error("SPOT", "API returned 401 after refresh; requests paused");
  }
  return result;
}

bool SpotifyClient::commandOk(const Result& result, String& error) {
  // map a result to success or an error message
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
  // make sure a token is available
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
  // prefer the display name over the id
  String display = jsonString(doc.root()->get("display_name"), "");
  String id = jsonString(doc.root()->get("id"), "");
  lockState();
  account_ = display.length() > 0 ? display : id;
  account = account_;
  scopes = scopes_;
  const bool have_account = account_.length() > 0;
  unlockState();
  log_->info("SPOT", "account check ok (%s)",
             display.length() > 0 ? "display name present" : "id only");
  return have_account;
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
  CrashBreadcrumb::Guard guard("spot_parse_devices", "spotify");
  logHeapEvidence("devices_parse_begin");
  if (!MemoryGuard::hasHeadroom()) {
    releaseTransports("devices parse low");
  }
  if (!MemoryGuard::hasHeadroom()) {
    error = "low memory: device parse deferred";
    return false;
  }
  JsonDoc doc;
  String parse_error;
  if (!doc.parse(result.body, parse_error)) {
    error = String("devices response is not valid JSON: ") + parse_error;
    return false;
  }
  result.body = "";
  logHeapEvidence("devices_parse_end");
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
    // read the flags and volume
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
    // skip entries without a name
    if (device.name.length() > 0) {
      out.push_back(device);
    }
  }
  return true;
}

bool SpotifyClient::fetchPlayer(SpotifyPlayerState& out, String& error) {
  out = SpotifyPlayerState();
  error = "";
  // fetch the current playback state
  Result result = request("GET", "/v1/me/player");
  // no active playback is a valid empty state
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
  CrashBreadcrumb::Guard guard("spot_parse_player", "spotify");
  logHeapEvidence("player_parse_begin");
  const uint32_t body_len = static_cast<uint32_t>(result.body.length());
  String parse_error;
  if (!parsePlayerStreaming(result.body, out, parse_error)) {
    error = String("player response is not valid JSON: ") + parse_error;
    return false;
  }
  // the scanner copied every field it needs; release the raw body before
  // anything else can hold it
  result.body = "";
  logHeapEvidence("player_parse_end");
  // rate-limited evidence of what the extractor captured
  static uint32_t last_player_state_log_ms = 0;
  const uint32_t now = millis();
  if (last_player_state_log_ms == 0 ||
      now - last_player_state_log_ms >= 10000UL) {
    last_player_state_log_ms = now;
    log_->debug("SPOT",
                "player %s track='%.48s' artist='%.40s' device='%.48s' "
                "shuffle=%d repeat='%.8s' progress=%ld body=%uB",
                out.valid ? "ok" : "incomplete", out.track_name.c_str(),
                out.artist_name.c_str(), out.device_name.c_str(),
                out.shuffle ? 1 : 0, out.repeat.c_str(), out.progress_ms,
                static_cast<unsigned>(body_len));
  }
  return true;
}

bool SpotifyClient::fetchPlaylistName(const String& context_uri, String& name,
                                      String& error) {
  name = "";
  error = "";
  static const char kPrefix[] = "spotify:playlist:";
  if (!context_uri.startsWith(kPrefix)) {
    error = "context is not a playlist uri";
    return false;
  }
  String id = context_uri.substring(sizeof(kPrefix) - 1);
  if (id.length() == 0) {
    error = "playlist uri has no id";
    return false;
  }
  // optional work: defer while the heap is below the hard floor
  if (!MemoryGuard::hasHeadroom()) {
    error = "low memory: playlist name deferred";
    return false;
  }
  // only the name is needed; the full playlist object is large
  Result result = request("GET", String("/v1/playlists/") + id + "?fields=name");
  if (!result.transport || !statusJsonOk(result.status)) {
    error = result.transport ? String("HTTP ") + result.status : result.error;
    return false;
  }
  if (result.body.length() == 0) {
    error = "empty playlist response";
    return false;
  }
  CrashBreadcrumb::Guard guard("spot_parse_playlist", "spotify");
  logHeapEvidence("playlist_parse_begin");
  if (!MemoryGuard::hasHeadroom()) {
    releaseTransports("playlist parse low");
  }
  if (!MemoryGuard::hasHeadroom()) {
    error = "low memory: playlist parse deferred";
    return false;
  }
  JsonDoc doc;
  String parse_error;
  if (!doc.parse(result.body, parse_error)) {
    error = String("playlist response is not valid JSON: ") + parse_error;
    return false;
  }
  result.body = "";
  logHeapEvidence("playlist_parse_end");
  name = jsonString(doc.root()->get("name"), "");
  if (name.length() == 0) {
    error = "playlist response missing name";
    return false;
  }
  log_->debug("SPOT", "playlist %s name '%s'", id.c_str(), name.c_str());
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
  // build the play request for the target device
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

bool SpotifyClient::seek(const String& device_id, int position_ms,
                         String& error) {
  String path = "/v1/me/player/seek?position_ms=" + String(position_ms) +
                "&device_id=" + urlEncode(device_id);
  Result result = request("PUT", path, String());
  return commandOk(result, error);
}

bool SpotifyClient::setVolume(const String& device_id, int percent,
                              String& error) {
  // keep the volume in range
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

void SpotifyClient::setError(const String& error) {
  lockState();
  last_error_ = error;
  unlockState();
}

#include "log.h"

#include "state_lock.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// global logger
LogService Log;

void LogService::begin(unsigned long baud) {
  // start the usb serial port
  Serial.begin(baud);

  // never block the loop on a missing host
  Serial.setTxTimeoutMs(0);
  begun_ = true;
}

// one-letter level used in every log line
char LogService::levelChar(LogLevel level) {
  switch (level) {
    case LogLevel::Debug:
      return 'D';
    case LogLevel::Info:
      return 'I';
    case LogLevel::Warn:
      return 'W';
    case LogLevel::Error:
      return 'E';
  }
  return 'I';
}

// format one line and send it to the ring and serial
void LogService::vlogf(LogLevel level, const char* tag, const char* fmt, va_list ap) {
  StateGuard guard(__FILE__, __LINE__);
  char msg[160];
  vsnprintf(msg, sizeof(msg), fmt, ap);

  // build the line header
  char line[224];
  int n = snprintf(line, sizeof(line), "#%lu %c %s: ",
                   static_cast<unsigned long>(nextSeq_++), levelChar(level), tag);
  if (n < 0) {
    return;
  }
  size_t used = static_cast<size_t>(n);
  if (used >= sizeof(line) - 2) {
    used = sizeof(line) - 2;
  }
  // clamp the message to the line buffer
  size_t room = sizeof(line) - used - 2;  
  size_t m = strlen(msg);
  if (m > room) {
    m = room;
  }
  memcpy(line + used, msg, m);
  used += m;
  line[used++] = '\n';
  line[used] = '\0';

  // keep the line in the ring buffer
  appendLine(line, used);
  if (begun_) {



    // mirror to usb only when the host is reading
    size_t room = static_cast<size_t>(Serial.availableForWrite());
    if (room >= used) {
      Serial.write(reinterpret_cast<const uint8_t*>(line), used);
    }
  }
}

// level-specific wrappers
void LogService::logf(LogLevel level, const char* tag, const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vlogf(level, tag, fmt, ap);
  va_end(ap);
}

void LogService::debug(const char* tag, const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vlogf(LogLevel::Debug, tag, fmt, ap);
  va_end(ap);
}

void LogService::info(const char* tag, const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vlogf(LogLevel::Info, tag, fmt, ap);
  va_end(ap);
}

void LogService::warn(const char* tag, const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vlogf(LogLevel::Warn, tag, fmt, ap);
  va_end(ap);
}

void LogService::error(const char* tag, const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vlogf(LogLevel::Error, tag, fmt, ap);
  va_end(ap);
}

// append to the ring and drop whole lines on overflow
void LogService::appendLine(const char* line, size_t len) {
  bool overflowed = false;
  for (size_t i = 0; i < len; ++i) {
    if (len_ == kRingSize) {
      start_ = (start_ + 1) % kRingSize;
      --len_;
      overflowed = true;
    }
    ring_[(start_ + len_) % kRingSize] = line[i];
    ++len_;
  }

  
  // advance to the next line boundary
  if (overflowed) {
    while (len_ > 0 && ring_[start_] != '\n') {
      start_ = (start_ + 1) % kRingSize;
      --len_;
    }
    if (len_ > 0 && ring_[start_] == '\n') {
      start_ = (start_ + 1) % kRingSize;
      --len_;
    }
  }
}

// escape a line for json output
static void appendJsonEscaped(String& out, const char* s, size_t len) {
  for (size_t i = 0; i < len; ++i) {
    unsigned char c = static_cast<unsigned char>(s[i]);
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

// build the log json with a sequence filter
String LogService::json(uint32_t since) const {
  StateGuard guard(__FILE__, __LINE__);
  String out;
  out.reserve(len_ + 96);
  out += "{\"lines\":[";

  bool first = true;
  char line[256];
  size_t lineLen = 0;

  // walk the ring one line at a time
  for (size_t i = 0; i < len_; ++i) {
    char c = ring_[(start_ + i) % kRingSize];
    if (lineLen < sizeof(line) - 1) {
      line[lineLen++] = c;
    }
    if (c != '\n') {
      continue;
    }

    line[lineLen] = '\0';
    size_t textLen = lineLen;
    if (textLen > 0 && line[textLen - 1] == '\n') {
      --textLen;
    }

    // read the sequence number from the prefix
    uint32_t seq = 0;
    if (line[0] == '#') {
      seq = static_cast<uint32_t>(strtoul(line + 1, nullptr, 10));
    }

    // skip lines already sent
    if (seq > since) {
      if (!first) {
        out += ',';
      }
      first = false;
      char prefix[48];
      snprintf(prefix, sizeof(prefix), "{\"seq\":%lu,\"line\":\"",
               static_cast<unsigned long>(seq));
      out += prefix;
      appendJsonEscaped(out, line, textLen);
      out += "\"}";
    }
    lineLen = 0;
  }

  // add the next sequence and buffer size
  out += "],\"next\":";
  out += static_cast<unsigned long>(lastSeq());
  out += ",\"buffered\":";
  out += static_cast<unsigned long>(len_);
  out += "}";
  return out;
}

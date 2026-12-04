#include "log.h"

#include "state_lock.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LogService Log;

void LogService::begin(unsigned long baud) {
  Serial.begin(baud);
  // USB CDC must never block the boot when no monitor is attached.
  Serial.setTxTimeoutMs(0);
  begun_ = true;
}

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

void LogService::vlogf(LogLevel level, const char* tag, const char* fmt, va_list ap) {
  StateGuard guard(__FILE__, __LINE__);
  char msg[160];
  vsnprintf(msg, sizeof(msg), fmt, ap);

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
  size_t room = sizeof(line) - used - 2;  // keep room for '\n' and NUL
  size_t m = strlen(msg);
  if (m > room) {
    m = room;
  }
  memcpy(line + used, msg, m);
  used += m;
  line[used++] = '\n';
  line[used] = '\0';

  appendLine(line, used);
  if (begun_) {
    // USBCDC::write() spins forever when the host has the CDC port open but is
    // not draining its TX ring; that blocks the whole cooperative loop and
    // takes HTTP and OTA down with it. Only write when the whole line fits.
    size_t room = static_cast<size_t>(Serial.availableForWrite());
    if (room >= used) {
      Serial.write(reinterpret_cast<const uint8_t*>(line), used);
    }
  }
}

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

  // Never expose a partially overwritten first line.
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

String LogService::json(uint32_t since) const {
  StateGuard guard(__FILE__, __LINE__);
  String out;
  out.reserve(len_ + 96);
  out += "{\"lines\":[";

  bool first = true;
  char line[256];
  size_t lineLen = 0;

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

    uint32_t seq = 0;
    if (line[0] == '#') {
      seq = static_cast<uint32_t>(strtoul(line + 1, nullptr, 10));
    }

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

  out += "],\"next\":";
  out += static_cast<unsigned long>(lastSeq());
  out += ",\"buffered\":";
  out += static_cast<unsigned long>(len_);
  out += "}";
  return out;
}

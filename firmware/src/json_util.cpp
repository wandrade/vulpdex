#include "json_util.h"

#include <Arduino.h>
#include <stdlib.h>
#include <string.h>

JsonValue::~JsonValue() {
  // free every child and member
  for (JsonValue* child : items) {
    delete child;
  }
  for (auto& member : members) {
    delete member.second;
  }
}

const JsonValue* JsonValue::get(const char* key) const {
  // only objects have named members
  if (type != kObject || key == nullptr) {
    return nullptr;
  }
  for (const auto& member : members) {
    if (member.first == key) {
      return member.second;
    }
  }
  return nullptr;
}

const JsonValue* JsonValue::at(size_t index) const {
  // only arrays have indexed items
  if (type != kArray || index >= items.size()) {
    return nullptr;
  }
  return items[index];
}

String JsonValue::asString(const String& fallback) const {
  return type == kString ? text : fallback;
}

// free the parsed root
JsonDoc::~JsonDoc() { delete root_; }

namespace {

// every node allocation is allowed to fail without aborting
JsonValue* allocValue() { return jsonNewValue(); }

// recursive descent json parser
class Parser {
 public:
  explicit Parser(const String& input) : s_(input) {}

  JsonValue* parse(String& error) {
    skipWhitespace();
    JsonValue* value = parseValue(0, error);
    if (value == nullptr) {
      return nullptr;
    }
    skipWhitespace();
    if (pos_ != s_.length()) {
      error = "trailing characters after JSON value";
      delete value;
      return nullptr;
    }
    return value;
  }

 private:
  // guard against deeply nested input
  static constexpr int kMaxDepth = 16;

  // skip spaces, tabs and newlines
  void skipWhitespace() {
    while (pos_ < s_.length()) {
      char c = s_[pos_];
      if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
        ++pos_;
      } else {
        break;
      }
    }
  }

  // consume one expected character
  bool consume(char expected) {
    skipWhitespace();
    if (pos_ < s_.length() && s_[pos_] == expected) {
      ++pos_;
      return true;
    }
    return false;
  }

  JsonValue* parseValue(int depth, String& error) {
    if (depth > kMaxDepth) {
      error = "JSON nesting too deep";
      return nullptr;
    }
    // hand the CPU over regularly so a long parse cannot starve other tasks
    if ((++yield_ops_ & 0xFFU) == 0U) {
      taskYIELD();
    }
    skipWhitespace();
    if (pos_ >= s_.length()) {
      error = "unexpected end of JSON";
      return nullptr;
    }
    // dispatch on the first character
    char c = s_[pos_];
    if (c == '{') {
      return parseObject(depth, error);
    }
    if (c == '[') {
      return parseArray(depth, error);
    }
    if (c == '"') {
      return parseString(error);
    }
    if (c == 't' || c == 'f' || c == 'n') {
      return parseLiteral(error);
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
      return parseNumber(error);
    }
    error = String("unexpected character '") + c + "'";
    return nullptr;
  }

  JsonValue* parseObject(int depth, String& error) {
    JsonValue* value = allocValue();
    if (value == nullptr) {
      error = "out of memory";
      return nullptr;
    }
    value->type = JsonValue::kObject;
    ++pos_;  
    skipWhitespace();
    // empty object
    if (pos_ < s_.length() && s_[pos_] == '}') {
      ++pos_;
      return value;
    }
    while (true) {
      skipWhitespace();
      if (pos_ >= s_.length() || s_[pos_] != '"') {
        error = "expected object key";
        delete value;
        return nullptr;
      }
      ++pos_;
      String key;
      if (!parseStringBody(key, error)) {
        delete value;
        return nullptr;
      }
      skipWhitespace();
      if (pos_ >= s_.length() || s_[pos_] != ':') {
        error = "expected ':' after object key";
        delete value;
        return nullptr;
      }
      ++pos_;
      JsonValue* child = parseValue(depth + 1, error);
      if (child == nullptr) {
        delete value;
        return nullptr;
      }
      // store the member and continue after a comma
      if (!value->members.emplace_back(key, child)) {
        error = "out of memory";
        delete child;
        delete value;
        return nullptr;
      }
      skipWhitespace();
      if (pos_ < s_.length() && s_[pos_] == ',') {
        ++pos_;
        continue;
      }
      if (pos_ < s_.length() && s_[pos_] == '}') {
        ++pos_;
        return value;
      }
      error = "expected ',' or '}' in object";
      delete value;
      return nullptr;
    }
  }

  JsonValue* parseArray(int depth, String& error) {
    JsonValue* value = allocValue();
    if (value == nullptr) {
      error = "out of memory";
      return nullptr;
    }
    value->type = JsonValue::kArray;
    ++pos_;  
    skipWhitespace();
    // empty array
    if (pos_ < s_.length() && s_[pos_] == ']') {
      ++pos_;
      return value;
    }
    // parse the next item
    while (true) {
      JsonValue* child = parseValue(depth + 1, error);
      if (child == nullptr) {
        delete value;
        return nullptr;
      }
      if (!value->items.push_back(child)) {
        error = "out of memory";
        delete child;
        delete value;
        return nullptr;
      }
      skipWhitespace();
      if (pos_ < s_.length() && s_[pos_] == ',') {
        ++pos_;
        continue;
      }
      if (pos_ < s_.length() && s_[pos_] == ']') {
        ++pos_;
        return value;
      }
      error = "expected ',' or ']' in array";
      delete value;
      return nullptr;
    }
  }

  JsonValue* parseString(String& error) {
    ++pos_;
    JsonValue* value = allocValue();
    if (value == nullptr) {
      error = "out of memory";
      return nullptr;
    }
    value->type = JsonValue::kString;
    if (!parseStringBody(value->text, error)) {
      delete value;
      return nullptr;
    }
    return value;
  }

  static void appendUtf8(String& out, uint32_t cp) {
    if (cp <= 0x7F) {
      out += static_cast<char>(cp);
    } else if (cp <= 0x7FF) {
      out += static_cast<char>(0xC0 | (cp >> 6));
      out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp <= 0xFFFF) {
      out += static_cast<char>(0xE0 | (cp >> 12));
      out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
      out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
      out += static_cast<char>(0xF0 | (cp >> 18));
      out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
      out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
      out += static_cast<char>(0x80 | (cp & 0x3F));
    }
  }

  static int hexDigit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  }

  bool parseHex4(uint32_t& out) {
    if (pos_ + 4 > s_.length()) {
      return false;
    }
    out = 0;
    for (int i = 0; i < 4; ++i) {
      int digit = hexDigit(s_[pos_++]);
      if (digit < 0) {
        return false;
      }
      out = (out << 4) | static_cast<uint32_t>(digit);
    }
    return true;
  }

  bool parseStringBody(String& out, String& error) {
    out = "";
    while (pos_ < s_.length()) {
      char c = s_[pos_++];
      if (c == '"') {
        return true;
      }
      if (c != '\\') {
        out += c;
        continue;
      }
      if (pos_ >= s_.length()) {
        error = "unterminated escape in string";
        return false;
      }
      char escape = s_[pos_++];
      switch (escape) {
        case '"':
          out += '"';
          break;
        case '\\':
          out += '\\';
          break;
        case '/':
          out += '/';
          break;
        case 'b':
          out += '\b';
          break;
        case 'f':
          out += '\f';
          break;
        case 'n':
          out += '\n';
          break;
        case 'r':
          out += '\r';
          break;
        case 't':
          out += '\t';
          break;
        case 'u': {
          uint32_t cp = 0;
          if (!parseHex4(cp)) {
            error = "invalid \\u escape";
            return false;
          }
          
          // combine a surrogate pair
          if (cp >= 0xD800 && cp <= 0xDBFF && pos_ + 6 <= s_.length() &&
              s_[pos_] == '\\' && s_[pos_ + 1] == 'u') {
            size_t save = pos_;
            pos_ += 2;
            uint32_t low = 0;
            if (parseHex4(low) && low >= 0xDC00 && low <= 0xDFFF) {
              cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
            } else {
              pos_ = save;
            }
          }
          appendUtf8(out, cp);
          break;
        }
        default:
          error = "invalid escape in string";
          return false;
      }
    }
    error = "unterminated string";
    return false;
  }

  JsonValue* parseLiteral(String& error) {
    JsonValue* value = allocValue();
    if (value == nullptr) {
      error = "out of memory";
      return nullptr;
    }
    if (s_.startsWith("true", pos_)) {
      value->type = JsonValue::kBool;
      value->boolean = true;
      pos_ += 4;
      return value;
    }
    if (s_.startsWith("false", pos_)) {
      value->type = JsonValue::kBool;
      value->boolean = false;
      pos_ += 5;
      return value;
    }
    if (s_.startsWith("null", pos_)) {
      value->type = JsonValue::kNull;
      pos_ += 4;
      return value;
    }
    delete value;
    error = "invalid literal";
    return nullptr;
  }

  // scan a numeric token
  JsonValue* parseNumber(String& error) {
    size_t start = pos_;
    if (pos_ < s_.length() && s_[pos_] == '-') {
      ++pos_;
    }
    while (pos_ < s_.length()) {
      char c = s_[pos_];
      if ((c >= '0' && c <= '9') || c == '.' || c == 'e' || c == 'E' ||
          c == '+' || c == '-') {
        ++pos_;
      } else {
        break;
      }
    }
    if (pos_ == start) {
      error = "invalid number";
      return nullptr;
    }
    JsonValue* value = allocValue();
    if (value == nullptr) {
      error = "out of memory";
      return nullptr;
    }
    value->type = JsonValue::kNumber;
    value->number = s_.substring(start, pos_).toDouble();
    return value;
  }

  const String& s_;
  size_t pos_ = 0;
  uint32_t yield_ops_ = 0;
};

}  

// parse a document and replace any previous root
bool JsonDoc::parse(const String& input, String& error) {
  delete root_;
  root_ = nullptr;
  Parser parser(input);
  root_ = parser.parse(error);
  return root_ != nullptr;
}

String jsonString(const JsonValue* node, const String& fallback) {
  if (node == nullptr || node->type != JsonValue::kString) {
    return fallback;
  }
  return node->text;
}

// accept numbers and numeric strings
long jsonLong(const JsonValue* node, long fallback, bool* ok) {
  if (ok != nullptr) {
    *ok = false;
  }
  if (node == nullptr) {
    return fallback;
  }
  if (node->type == JsonValue::kNumber) {
    if (ok != nullptr) {
      *ok = true;
    }
    return static_cast<long>(node->number);
  }
  if (node->type == JsonValue::kString) {
    String trimmed = node->text;
    trimmed.trim();
    if (trimmed.length() == 0) {
      return fallback;
    }
    char* end = nullptr;
    long value = strtol(trimmed.c_str(), &end, 10);
    if (end != nullptr && *end == '\0') {
      if (ok != nullptr) {
        *ok = true;
      }
      return value;
    }
  }
  return fallback;
}

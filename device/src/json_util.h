#pragma once

#include <Arduino.h>

#include <utility>
#include <vector>

// Minimal JSON DOM used by the Phase 2 REST endpoints. The Arduino core does
// not ship a JSON parser, and the project deliberately keeps no external
// library dependency. Values own their children through pointers so the
// recursive type stays legal on the ESP32-C3 C++ standard.
class JsonValue {
 public:
  enum Type : uint8_t { kNull, kBool, kNumber, kString, kArray, kObject };

  JsonValue() = default;
  ~JsonValue();
  JsonValue(const JsonValue&) = delete;
  JsonValue& operator=(const JsonValue&) = delete;

  Type type = kNull;
  bool boolean = false;
  double number = 0;
  String text;
  std::vector<JsonValue*> items;
  std::vector<std::pair<String, JsonValue*>> members;

  bool isObject() const { return type == kObject; }
  bool isArray() const { return type == kArray; }
  bool isString() const { return type == kString; }
  bool isNumber() const { return type == kNumber; }

  // Object member lookup. Returns nullptr when absent or not an object.
  const JsonValue* get(const char* key) const;
  // Array element lookup. Returns nullptr when out of range.
  const JsonValue* at(size_t index) const;
  // String value, or fallback when this node is not a string.
  String asString(const String& fallback = String()) const;
};

class JsonDoc {
 public:
  JsonDoc() = default;
  ~JsonDoc();
  JsonDoc(const JsonDoc&) = delete;
  JsonDoc& operator=(const JsonDoc&) = delete;

  bool parse(const String& input, String& error);
  const JsonValue* root() const { return root_; }

 private:
  JsonValue* root_ = nullptr;
};

// Convenience accessors.
String jsonString(const JsonValue* node, const String& fallback = String());
long jsonLong(const JsonValue* node, long fallback = 0, bool* ok = nullptr);

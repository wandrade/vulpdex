#pragma once

#include <Arduino.h>

#include <utility>
#include <vector>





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

  
  const JsonValue* get(const char* key) const;
  
  const JsonValue* at(size_t index) const;
  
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


String jsonString(const JsonValue* node, const String& fallback = String());
long jsonLong(const JsonValue* node, long fallback = 0, bool* ok = nullptr);

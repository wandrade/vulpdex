#pragma once

#include <Arduino.h>

#include <new>
#include <utility>

// Allocation-safe singly linked list. std::vector aborts on allocation
// failure with -fno-exceptions, which turns a low-heap JSON parse into a
// panic. Every node is allocated with nothrow new and insertion reports
// failure so the parser can unwind cleanly.
template <typename T>
class JsonList {
 public:
  JsonList() = default;
  ~JsonList() { clear(); }
  JsonList(const JsonList&) = delete;
  JsonList& operator=(const JsonList&) = delete;

  struct Node {
    T value;
    Node* next = nullptr;
    template <typename... Args>
    explicit Node(Args&&... args) : value(std::forward<Args>(args)...) {}
  };

  class iterator {
   public:
    explicit iterator(Node* node = nullptr) : node_(node) {}
    T& operator*() const { return node_->value; }
    T* operator->() const { return &node_->value; }
    iterator& operator++() {
      node_ = node_->next;
      return *this;
    }
    bool operator!=(const iterator& other) const {
      return node_ != other.node_;
    }
    bool operator==(const iterator& other) const {
      return node_ == other.node_;
    }

   private:
    Node* node_;
  };

  class const_iterator {
   public:
    explicit const_iterator(const Node* node = nullptr) : node_(node) {}
    const T& operator*() const { return node_->value; }
    const T* operator->() const { return &node_->value; }
    const_iterator& operator++() {
      node_ = node_->next;
      return *this;
    }
    bool operator!=(const const_iterator& other) const {
      return node_ != other.node_;
    }
    bool operator==(const const_iterator& other) const {
      return node_ == other.node_;
    }

   private:
    const Node* node_;
  };

  iterator begin() { return iterator(head_); }
  iterator end() { return iterator(nullptr); }
  const_iterator begin() const { return const_iterator(head_); }
  const_iterator end() const { return const_iterator(nullptr); }

  bool empty() const { return head_ == nullptr; }

  size_t size() const {
    size_t count = 0;
    for (const Node* node = head_; node != nullptr; node = node->next) {
      ++count;
    }
    return count;
  }

  T& operator[](size_t index) {
    Node* node = head_;
    while (node != nullptr && index > 0) {
      node = node->next;
      --index;
    }
    return node->value;
  }

  const T& operator[](size_t index) const {
    const Node* node = head_;
    while (node != nullptr && index > 0) {
      node = node->next;
      --index;
    }
    return node->value;
  }

  template <typename... Args>
  bool emplace_back(Args&&... args) {
    Node* node = new (std::nothrow) Node(std::forward<Args>(args)...);
    if (node == nullptr) {
      return false;
    }
    if (tail_ != nullptr) {
      tail_->next = node;
    } else {
      head_ = node;
    }
    tail_ = node;
    return true;
  }

  bool push_back(const T& value) { return emplace_back(value); }
  bool push_back(T&& value) { return emplace_back(std::move(value)); }

  void clear() {
    Node* node = head_;
    while (node != nullptr) {
      Node* next = node->next;
      delete node;
      node = next;
    }
    head_ = nullptr;
    tail_ = nullptr;
  }

 private:
  Node* head_ = nullptr;
  Node* tail_ = nullptr;
};

// minimal json value tree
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
  JsonList<JsonValue*> items;
  JsonList<std::pair<String, JsonValue*>> members;

  bool isObject() const { return type == kObject; }
  bool isArray() const { return type == kArray; }
  bool isString() const { return type == kString; }
  bool isNumber() const { return type == kNumber; }

  
  // object member lookup
  const JsonValue* get(const char* key) const;

  // array element lookup
  const JsonValue* at(size_t index) const;

  // string value with a fallback
  String asString(const String& fallback = String()) const;
};

// parsed json document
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


// typed accessors with fallbacks
String jsonString(const JsonValue* node, const String& fallback = String());
long jsonLong(const JsonValue* node, long fallback = 0, bool* ok = nullptr);

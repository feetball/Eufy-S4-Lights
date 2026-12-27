// A small JSON writer that appends to a std::string. Large replies are sent in
// pieces: write some, hand `out` to the network, clear it, carry on.
#pragma once

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

class JsonOut {
 public:
  explicit JsonOut(std::string& out) : out_(out) {}

  JsonOut& beginObject() { open('{'); return *this; }
  JsonOut& endObject() { close('}'); return *this; }
  JsonOut& beginArray() { open('['); return *this; }
  JsonOut& endArray() { close(']'); return *this; }

  JsonOut& key(const char* name) {
    separate();
    quote(name);
    out_ += ':';
    afterKey_ = true;
    return *this;
  }
  JsonOut& key(const std::string& name) { return key(name.c_str()); }

  JsonOut& value(const std::string& text) { separate(); quote(text.c_str(), text.size()); return *this; }
  JsonOut& value(const char* text) {
    separate();
    if (text) quote(text);
    else out_ += "null";
    return *this;
  }
  JsonOut& value(bool flag) { separate(); out_ += flag ? "true" : "false"; return *this; }
  JsonOut& value(int number) { return value(static_cast<long long>(number)); }
  JsonOut& value(long number) { return value(static_cast<long long>(number)); }
  JsonOut& value(unsigned number) { return value(static_cast<long long>(number)); }
  JsonOut& value(long long number) {
    separate();
    char buffer[24];
    snprintf(buffer, sizeof(buffer), "%lld", number);
    out_ += buffer;
    return *this;
  }
  // Shortest form that reads back as the same double, like Python's repr.
  JsonOut& value(double number) {
    separate();
    if (!std::isfinite(number)) {
      out_ += "null";
      return *this;
    }
    char buffer[32];
    for (int precision = 1; precision <= 17; precision++) {
      snprintf(buffer, sizeof(buffer), "%.*g", precision, number);
      if (strtod(buffer, nullptr) == number) break;
    }
    out_ += buffer;
    if (number == std::floor(number) && std::fabs(number) < 1e16 && !strpbrk(buffer, ".e")) out_ += ".0";
    return *this;
  }
  JsonOut& null() { separate(); out_ += "null"; return *this; }
  // An already-encoded JSON value.
  JsonOut& raw(const std::string& json) { separate(); out_ += json; return *this; }

  template <typename T>
  JsonOut& field(const char* name, const T& v) { key(name); return value(v); }

  std::string& buffer() { return out_; }

 private:
  void open(char c) {
    separate();
    out_ += c;
    first_.push_back(true);
  }
  void close(char c) {
    out_ += c;
    if (!first_.empty()) first_.pop_back();
  }
  void separate() {
    if (afterKey_) {
      afterKey_ = false;
      return;
    }
    if (!first_.empty()) {
      if (!first_.back()) out_ += ',';
      first_.back() = false;
    }
  }
  void quote(const char* text, size_t length = std::string::npos) {
    if (length == std::string::npos) length = strlen(text);
    out_ += '"';
    for (size_t i = 0; i < length; i++) {
      const unsigned char c = static_cast<unsigned char>(text[i]);
      switch (c) {
        case '"': out_ += "\\\""; break;
        case '\\': out_ += "\\\\"; break;
        case '\n': out_ += "\\n"; break;
        case '\r': out_ += "\\r"; break;
        case '\t': out_ += "\\t"; break;
        default:
          if (c < 0x20) {
            char escape[8];
            snprintf(escape, sizeof(escape), "\\u%04x", c);
            out_ += escape;
          } else {
            out_ += static_cast<char>(c);
          }
      }
    }
    out_ += '"';
  }

  std::string& out_;
  std::vector<bool> first_;
  bool afterKey_ = false;
};

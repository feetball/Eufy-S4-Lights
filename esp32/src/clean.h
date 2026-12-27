// Checks and tidies request bodies, like clean_* in s4bridge/server.py, with
// Python's int()/str()/truthiness rules so both bridges accept the same input.
#pragma once

#include <ArduinoJson.h>

#include <stdexcept>
#include <string>
#include <vector>

#include "protocol.h"
#include "store.h"

namespace api {

// Answered with 400 and the message as it is.
class BadRequest : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

// A JSON number as a double. ArduinoJson keeps short decimals such as 30.72
// in single precision; this gives back the decimal that was written.
double jsonDouble(JsonVariantConst value);
// The number written after "key": in raw JSON text, read in full precision.
// For latitude and longitude, where single precision would show as 30.719999.
bool rawNumber(const std::string& json, const char* key, double& out);

// str.strip() and s[:count] (count in characters, not bytes).
std::string strip(const std::string& s);
std::string firstChars(const std::string& s, size_t count);

// Python-like conversions. pyInt and pyFloat throw BadRequest("Bad request: ...").
long long pyInt(JsonVariantConst value);
double pyFloat(JsonVariantConst value);
bool truthy(JsonVariantConst value);
std::string pyStr(JsonVariantConst value);
// body.get(key): unbound when the key is absent, null when it is null.
inline JsonVariantConst get(JsonObjectConst body, const char* key) { return body[key]; }
inline bool has(JsonObjectConst body, const char* key) { return !body[key].isUnbound(); }
// body[key], or BadRequest("Bad request: 'key'") as Python's KeyError reads.
JsonVariantConst need(JsonObjectConst body, const char* key);

std::vector<proto::Color> cleanLights(JsonVariantConst value);
Scene cleanScene(JsonObjectConst body);
TimeSpec cleanTime(JsonVariantConst spec, bool required);
std::string cleanDay(JsonVariantConst value);
Schedule cleanSchedule(JsonObjectConst body, Store& store);

}  // namespace api

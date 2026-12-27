#include "clean.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <set>

#include "civil.h"
#include "json_out.h"
#include "motion.h"
#include "web_assets.h"

namespace api {

namespace {

const char* typeName(JsonVariantConst v) {
  if (v.isNull()) return "NoneType";
  if (v.is<JsonArrayConst>()) return "list";
  if (v.is<JsonObjectConst>()) return "dict";
  return "object";
}

}  // namespace

std::string strip(const std::string& s) {
  size_t a = 0, b = s.size();
  while (a < b && (isspace(static_cast<unsigned char>(s[a])) || (s[a] >= 0x1c && s[a] <= 0x1f))) a++;
  while (b > a && (isspace(static_cast<unsigned char>(s[b - 1])) || (s[b - 1] >= 0x1c && s[b - 1] <= 0x1f))) b--;
  return s.substr(a, b - a);
}

// The first `count` characters (not bytes) of UTF-8 text, like Python's s[:count].
std::string firstChars(const std::string& s, size_t count) {
  size_t i = 0, chars = 0;
  while (i < s.size() && chars < count) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    i += c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
    chars++;
  }
  return s.substr(0, std::min(i, s.size()));
}

namespace {

// int(text) for a str: whitespace around, a sign, digits with single underscores.
bool parseIntText(const std::string& raw, long long& out) {
  const std::string s = strip(raw);
  size_t i = 0;
  bool negative = false;
  if (i < s.size() && (s[i] == '+' || s[i] == '-')) negative = s[i++] == '-';
  if (i >= s.size() || !isdigit(static_cast<unsigned char>(s[i]))) return false;
  long long value = 0;
  for (; i < s.size(); i++) {
    if (s[i] == '_') {
      if (i + 1 >= s.size() || !isdigit(static_cast<unsigned char>(s[i + 1]))) return false;
      continue;
    }
    if (!isdigit(static_cast<unsigned char>(s[i]))) return false;
    if (value > (9223372036854775807LL - 9) / 10) return false;  // far beyond anything sensible
    value = value * 10 + (s[i] - '0');
  }
  out = negative ? -value : value;
  return true;
}

std::vector<std::string> split(const std::string& s, char sep) {
  std::vector<std::string> parts;
  size_t start = 0;
  for (size_t i = 0; i <= s.size(); i++) {
    if (i == s.size() || s[i] == sep) {
      parts.push_back(s.substr(start, i - start));
      start = i + 1;
    }
  }
  return parts;
}

// str(body.get(key) or "").strip()[:60]
std::string shortName(JsonVariantConst v) { return firstChars(strip(truthy(v) ? pyStr(v) : ""), 60); }

long clampInt(long long v, long low, long high) { return static_cast<long>(std::max<long long>(low, std::min<long long>(high, v))); }

}  // namespace

double jsonDouble(JsonVariantConst v) {
  const double d = v.as<double>();
  const float f = static_cast<float>(d);
  if (static_cast<double>(f) != d || !std::isfinite(d)) return d;
  char text[32];
  for (int precision = 1; precision <= 9; precision++) {
    snprintf(text, sizeof(text), "%.*g", precision, static_cast<double>(f));
    if (strtof(text, nullptr) == f) return strtod(text, nullptr);
  }
  return d;
}

bool rawNumber(const std::string& json, const char* key, double& out) {
  // A quote cannot appear unescaped inside a JSON string, so "key" followed by
  // a colon only matches the key itself.
  const std::string quoted = std::string("\"") + key + "\"";
  for (size_t at = json.find(quoted); at != std::string::npos; at = json.find(quoted, at + 1)) {
    size_t i = at + quoted.size();
    while (i < json.size() && isspace(static_cast<unsigned char>(json[i]))) i++;
    if (i >= json.size() || json[i] != ':') continue;
    i++;
    while (i < json.size() && isspace(static_cast<unsigned char>(json[i]))) i++;
    if (i >= json.size() || !(json[i] == '-' || isdigit(static_cast<unsigned char>(json[i])))) return false;
    char* end = nullptr;
    out = strtod(json.c_str() + i, &end);
    return end != json.c_str() + i;
  }
  return false;
}

double pyFloat(JsonVariantConst v) {
  if (v.is<bool>()) return v.as<bool>() ? 1.0 : 0.0;
  if (v.is<long long>()) return static_cast<double>(v.as<long long>());
  if (v.is<double>()) return jsonDouble(v);
  if (v.is<const char*>()) {
    const std::string s = strip(v.as<const char*>());
    char* end = nullptr;
    const double d = s.empty() ? 0 : strtod(s.c_str(), &end);
    if (s.empty() || *end != '\0' || s.find_first_of("xX") != std::string::npos) {
      throw BadRequest("Bad request: could not convert string to float: '" + std::string(v.as<const char*>()) + "'");
    }
    return d;
  }
  throw BadRequest(std::string("Bad request: float() argument must be a string or a real number, not '") +
                   typeName(v) + "'");
}

long long pyInt(JsonVariantConst v) {
  if (v.is<bool>()) return v.as<bool>() ? 1 : 0;
  if (v.is<long long>()) return v.as<long long>();
  if (v.is<double>()) {
    const double d = v.as<double>();
    if (!std::isfinite(d) || std::fabs(d) > 9.2e18) throw BadRequest("Bad request: cannot convert float to integer");
    return static_cast<long long>(std::trunc(d));
  }
  if (v.is<const char*>()) {
    long long out;
    const std::string s = v.as<const char*>();
    if (!parseIntText(s, out)) throw BadRequest("Bad request: invalid literal for int() with base 10: '" + s + "'");
    return out;
  }
  throw BadRequest(std::string("Bad request: int() argument must be a string, a bytes-like object or a real number, not '") +
                   typeName(v) + "'");
}

bool truthy(JsonVariantConst v) {
  if (v.isNull()) return false;
  if (v.is<bool>()) return v.as<bool>();
  if (v.is<long long>()) return v.as<long long>() != 0;
  if (v.is<double>()) return v.as<double>() != 0.0;
  if (v.is<const char*>()) return v.as<const char*>()[0] != '\0';
  if (v.is<JsonArrayConst>()) return v.as<JsonArrayConst>().size() > 0;
  if (v.is<JsonObjectConst>()) return v.as<JsonObjectConst>().size() > 0;
  return true;
}

std::string pyStr(JsonVariantConst v) {
  if (v.isNull()) return "None";
  if (v.is<bool>()) return v.as<bool>() ? "True" : "False";
  if (v.is<const char*>()) return v.as<const char*>();
  if (v.is<long long>()) return std::to_string(v.as<long long>());
  std::string out;
  JsonOut json(out);
  if (v.is<double>()) json.value(jsonDouble(v));
  else serializeJson(v, out);
  return out;
}

JsonVariantConst need(JsonObjectConst body, const char* key) {
  if (!has(body, key)) throw BadRequest(std::string("Bad request: '") + key + "'");
  return body[key];
}

std::vector<proto::Color> cleanLights(JsonVariantConst value) {
  JsonArrayConst list = value.as<JsonArrayConst>();
  if (!value.is<JsonArrayConst>() || list.size() == 0 || list.size() > 200) {
    throw BadRequest("lights must be a list of 1 to 200 colours");
  }
  std::vector<proto::Color> out;
  for (JsonVariantConst color : list) {
    JsonArrayConst channels = color.as<JsonArrayConst>();
    if (!color.is<JsonArrayConst>() || channels.size() != 5) {
      throw BadRequest("each light is [red, green, blue, warm, cool]");
    }
    long long numbers[5];
    for (size_t i = 0; i < 5; i++) {
      try {
        numbers[i] = pyInt(channels[i]);
      } catch (const BadRequest&) {
        throw BadRequest("colour channels must be numbers");
      }
    }
    proto::Color c;
    for (size_t i = 0; i < 5; i++) {
      if (numbers[i] < 0 || numbers[i] > 255) throw BadRequest("colour channels must be 0 to 255");
      c[i] = static_cast<uint8_t>(numbers[i]);
    }
    out.push_back(c);
  }
  return out;
}

Scene cleanScene(JsonObjectConst body) {
  Scene scene;
  scene.name = shortName(get(body, "name"));
  if (scene.name.empty()) throw BadRequest("the scene needs a name");
  JsonVariantConst brightness = get(body, "brightness");
  if (!brightness.isNull()) scene.brightness = clampInt(pyInt(brightness), 1, 100);
  JsonVariantConst kind = get(body, "kind");
  if (kind.is<const char*>() && std::string(kind.as<const char*>()) == "preset") {
    uint16_t opcode;
    const uint8_t* tail;
    size_t length;
    JsonVariantConst preset = get(body, "preset");
    if (!preset.is<const char*>() || !assets::findPreset(preset.as<const char*>(), opcode, tail, length)) {
      throw BadRequest("unknown preset");
    }
    scene.preset = true;
    scene.presetName = preset.as<const char*>();
    return scene;
  }
  JsonVariantConst effect = get(body, "effect");
  scene.effect = !has(body, "effect") ? "static" : effect.is<const char*>() ? effect.as<const char*>() : "";
  if (!motion::known(scene.effect)) throw BadRequest("unknown effect");
  scene.lights = cleanLights(get(body, "lights"));
  scene.speed = has(body, "speed") ? clampInt(pyInt(get(body, "speed")), 1, proto::MAX_SPEED) : 5;
  return scene;
}

TimeSpec cleanTime(JsonVariantConst spec, bool required) {
  TimeSpec out;
  const bool empty = spec.isNull() || (spec.is<const char*>() && spec.as<const char*>()[0] == '\0') ||
                     (spec.is<JsonObjectConst>() && spec.as<JsonObjectConst>().size() == 0);
  if (empty) {
    if (required) throw BadRequest("the schedule needs a start time");
    return out;
  }
  if (!spec.is<JsonObjectConst>()) throw BadRequest("times are clock, sunset or sunrise");
  JsonObjectConst o = spec.as<JsonObjectConst>();
  JsonVariantConst kind = get(o, "type");
  const std::string type = kind.is<const char*>() ? kind.as<const char*>() : "";
  if (type == "clock") {
    const auto parts = split(pyStr(get(o, "time")), ':');
    long long hour, minute;
    if (parts.size() < 2 || !parseIntText(parts[0], hour) || !parseIntText(parts[1], minute) || hour < 0 ||
        hour >= 24 || minute < 0 || minute >= 60) {
      throw BadRequest("clock times look like 18:30");
    }
    out.type = TimeSpec::CLOCK;
    out.hour = static_cast<int>(hour);
    out.minute = static_cast<int>(minute);
    return out;
  }
  if (type == "sunset" || type == "sunrise") {
    out.type = type == "sunset" ? TimeSpec::SUNSET : TimeSpec::SUNRISE;
    JsonVariantConst offset = get(o, "offset");
    out.offset = truthy(offset) ? clampInt(pyInt(offset), -720, 720) : 0;
    return out;
  }
  throw BadRequest("times are clock, sunset or sunrise");
}

std::string cleanDay(JsonVariantConst value) {
  if (!truthy(value)) return "";
  const auto parts = split(pyStr(value), '-');
  long long month, day;
  if (parts.size() != 2 || !parseIntText(parts[0], month) || !parseIntText(parts[1], day) ||
      !civil::validDate(2024, static_cast<int>(month), static_cast<int>(day))) {
    throw BadRequest("dates look like 12-25 (month-day)");
  }
  char out[24];
  snprintf(out, sizeof(out), "%02d-%02d", static_cast<int>(month), static_cast<int>(day));
  return out;
}

Schedule cleanSchedule(JsonObjectConst body, Store& store) {
  Schedule s;
  s.name = shortName(get(body, "name"));
  if (s.name.empty()) throw BadRequest("the schedule needs a name");
  s.sceneId = pyStr(get(body, "scene_id"));
  {
    std::lock_guard<std::recursive_mutex> lock(store.mutex);
    if (!store.scene(s.sceneId)) throw BadRequest("pick a saved scene for the schedule");
  }
  JsonVariantConst brightness = get(body, "brightness");
  s.enabled = has(body, "enabled") ? truthy(get(body, "enabled")) : true;
  s.start = cleanTime(get(body, "start"), true);
  s.end = cleanTime(get(body, "end"), false);
  JsonVariantConst days = get(body, "days");
  if (truthy(days)) {
    if (!days.is<JsonArrayConst>()) throw BadRequest("Bad request: days must be a list");
    std::set<int> picked;
    for (JsonVariantConst d : days.as<JsonArrayConst>()) {
      const long long day = pyInt(d);
      if (day >= 0 && day <= 6) picked.insert(static_cast<int>(day));
    }
    s.days.assign(picked.begin(), picked.end());
  }
  s.from = cleanDay(get(body, "from"));
  s.to = cleanDay(get(body, "to"));
  if (truthy(brightness)) s.brightness = clampInt(pyInt(brightness), 1, 100);
  return s;
}

}  // namespace api

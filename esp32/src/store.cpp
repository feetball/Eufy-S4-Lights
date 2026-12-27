#include "store.h"

#include <ArduinoJson.h>

#include <cctype>
#include <cstdio>
#include <stdexcept>

#ifdef ARDUINO
#include <esp_random.h>
#else
#include <random>
#endif

#include "clean.h"
#include "log.h"
#include "motion.h"

namespace {

// ArduinoJson reads one value at a time from this, so scenes are parsed one by
// one instead of holding the whole file (which can be hundreds of KB) in RAM.
class FileReader {
 public:
  explicit FileReader(FILE* file) : file_(file) {}
  int read() { return fgetc(file_); }
  size_t readBytes(char* buffer, size_t length) { return fread(buffer, 1, length, file_); }
  int peek() {
    const int c = fgetc(file_);
    if (c != EOF) ungetc(c, file_);
    return c;
  }
  int nextNonSpace() {
    int c;
    do c = read();
    while (c != EOF && isspace(c));
    return c;
  }
  void skipSpace() {
    while (isspace(peek())) read();
  }

 private:
  FILE* file_;
};

// Reads past one JSON value, keeping its text in `raw` when given.
bool skipValue(FileReader& in, std::string* raw = nullptr) {
  in.skipSpace();
  auto take = [&]() {
    const int c = in.read();
    if (raw && c != EOF) raw->push_back(static_cast<char>(c));
    return c;
  };
  auto string = [&]() {  // after the opening quote
    for (int c = take(); c != EOF; c = take()) {
      if (c == '\\') take();
      else if (c == '"') return true;
    }
    return false;
  };
  int c = in.peek();
  if (c == '"') {
    take();
    return string();
  }
  if (c == '{' || c == '[') {
    int depth = 0;
    do {
      c = take();
      if (c == '"' && !string()) return false;
      if (c == '{' || c == '[') depth++;
      if (c == '}' || c == ']') depth--;
    } while (depth > 0 && c != EOF);
    return c != EOF;
  }
  while ((c = in.peek()) != EOF && c != ',' && c != '}' && c != ']' && !isspace(c)) take();
  return true;
}

bool parseColor(JsonVariantConst v, proto::Color& out) {
  JsonArrayConst a = v.as<JsonArrayConst>();
  if (a.isNull() || a.size() != 5) return false;
  for (size_t i = 0; i < 5; i++) {
    if (!a[i].is<long>() || a[i].as<long>() < 0 || a[i].as<long>() > 255) return false;
    out[i] = static_cast<uint8_t>(a[i].as<long>());
  }
  return true;
}

std::optional<int> optionalInt(JsonVariantConst v) {
  if (v.is<long>()) return static_cast<int>(v.as<long>());
  return std::nullopt;
}

std::string text(JsonVariantConst v) { return v.is<const char*>() ? v.as<const char*>() : ""; }

bool parseTimeSpec(JsonVariantConst v, TimeSpec& out) {
  out = TimeSpec();
  if (v.isNull()) return true;
  const std::string type = text(v["type"]);
  if (type == "clock") {
    int hour, minute;
    if (sscanf(text(v["time"]).c_str(), "%d:%d", &hour, &minute) != 2) return false;
    if (hour < 0 || hour > 23 || minute < 0 || minute > 59) return false;
    out.type = TimeSpec::CLOCK;
    out.hour = hour;
    out.minute = minute;
    return true;
  }
  if (type == "sunset" || type == "sunrise") {
    out.type = type == "sunset" ? TimeSpec::SUNSET : TimeSpec::SUNRISE;
    out.offset = static_cast<int>(v["offset"].as<long>());
    return true;
  }
  return false;
}

bool parseScene(JsonObjectConst o, Scene& s) {
  s.id = text(o["id"]);
  s.name = text(o["name"]);
  s.brightness = optionalInt(o["brightness"]);
  if (s.id.empty() || s.name.empty()) return false;
  if (text(o["kind"]) == "preset") {
    s.preset = true;
    s.presetName = text(o["preset"]);
    return !s.presetName.empty();
  }
  JsonArrayConst lights = o["lights"].as<JsonArrayConst>();
  if (lights.isNull() || lights.size() == 0 || lights.size() > 200) return false;
  for (JsonVariantConst light : lights) {
    proto::Color color;
    if (!parseColor(light, color)) return false;
    s.lights.push_back(color);
  }
  s.effect = o["effect"].is<const char*>() ? text(o["effect"]) : "static";
  if (!motion::known(s.effect)) return false;
  s.speed = o["speed"].is<long>() ? static_cast<int>(o["speed"].as<long>()) : 5;
  return true;
}

bool parseSchedule(JsonObjectConst o, Schedule& s) {
  s.id = text(o["id"]);
  s.name = text(o["name"]);
  s.enabled = o["enabled"].is<bool>() ? o["enabled"].as<bool>() : true;
  s.sceneId = text(o["scene_id"]);
  s.from = text(o["from"]);
  s.to = text(o["to"]);
  s.brightness = optionalInt(o["brightness"]);
  for (JsonVariantConst day : o["days"].as<JsonArrayConst>()) {
    if (day.is<long>() && day.as<long>() >= 0 && day.as<long>() <= 6) s.days.push_back(static_cast<int>(day.as<long>()));
  }
  return !s.id.empty() && parseTimeSpec(o["start"], s.start) && s.start.type != TimeSpec::NONE &&
         parseTimeSpec(o["end"], s.end);
}

void parseSettings(JsonObjectConst o, const std::string& raw, Settings& s) {
  auto coordinate = [&raw](JsonVariantConst v, const char* key) -> std::optional<double> {
    double exact;
    if (!v.is<double>()) return std::nullopt;
    return api::rawNumber(raw, key, exact) ? exact : api::jsonDouble(v);
  };
  if (!o["latitude"].isUnbound()) s.latitude = coordinate(o["latitude"], "latitude");
  if (!o["longitude"].isUnbound()) s.longitude = coordinate(o["longitude"], "longitude");
  if (o["palette_limit"].is<long>()) s.paletteLimit = static_cast<int>(o["palette_limit"].as<long>());
  if (!o["target"].isUnbound()) {
    s.target.reset();
    JsonObjectConst t = o["target"].as<JsonObjectConst>();
    if (!t.isNull()) {
      Target target;
      if (t["name"].is<const char*>()) target.name = text(t["name"]);
      if (t["address"].is<const char*>()) target.address = text(t["address"]);
      if (target.name || target.address) s.target = target;
    }
  }
  if (o["timezone"].is<const char*>()) s.timezone = text(o["timezone"]);
}

void flushTo(FILE* file, std::string& buffer) {
  if (!buffer.empty() && fwrite(buffer.data(), 1, buffer.size(), file) != buffer.size()) {
    throw std::runtime_error("could not write the data file (is the flash full?)");
  }
  buffer.clear();
}

}  // namespace

bool Store::load(std::string* error) {
  // A save that was cut short leaves only the temporary file behind.
  FILE* probe = fopen(path_.c_str(), "r");
  if (probe) {
    fclose(probe);
    return loadFrom(path_, error);
  }
  return loadFrom(path_ + ".tmp", error);
}

bool Store::loadFrom(const std::string& path, std::string* error) {
  FILE* file = fopen(path.c_str(), "r");
  if (!file) {
    if (error) *error = "no data file yet";
    return false;
  }
  FileReader in(file);
  std::vector<Scene> newScenes;
  std::vector<Schedule> newSchedules;
  Settings newSettings;
  std::string problem;
  JsonDocument doc;
  if (in.nextNonSpace() != '{') problem = "not a JSON object";
  while (problem.empty()) {
    int c = in.nextNonSpace();
    if (c == '}') break;
    if (c == ',') c = in.nextNonSpace();
    if (c != '"') {
      problem = "expected a key";
      break;
    }
    std::string key;
    for (c = in.read(); c != '"' && c != EOF; c = in.read()) key += static_cast<char>(c);
    if (in.nextNonSpace() != ':') {
      problem = "expected ':'";
      break;
    }
    if (key == "scenes" || key == "schedules") {
      if (in.nextNonSpace() != '[') {
        problem = key + " is not a list";
        break;
      }
      in.skipSpace();
      if (in.peek() == ']') {
        in.read();
        continue;
      }
      while (problem.empty()) {
        const DeserializationError err = deserializeJson(doc, in);
        if (err) {
          problem = std::string(key) + ": " + err.c_str();
          break;
        }
        if (key == "scenes") {
          Scene scene;
          if (parseScene(doc.as<JsonObjectConst>(), scene)) newScenes.push_back(std::move(scene));
          else LOGW("skipped a scene in %s that does not make sense", path.c_str());
        } else {
          Schedule schedule;
          if (parseSchedule(doc.as<JsonObjectConst>(), schedule)) newSchedules.push_back(std::move(schedule));
          else LOGW("skipped a schedule in %s that does not make sense", path.c_str());
        }
        c = in.nextNonSpace();
        if (c == ']') break;
        if (c != ',') problem = key + ": expected ',' or ']'";
      }
    } else if (key == "settings") {
      std::string raw;  // small; kept to read the coordinates in full precision
      const DeserializationError err = skipValue(in, &raw) ? deserializeJson(doc, raw) : DeserializationError::IncompleteInput;
      if (err) problem = std::string("settings: ") + err.c_str();
      else parseSettings(doc.as<JsonObjectConst>(), raw, newSettings);
    } else if (!skipValue(in)) {
      problem = "unreadable value for " + key;
    }
  }
  fclose(file);
  if (!problem.empty()) {
    if (error) *error = problem;
    return false;
  }
  scenes = std::move(newScenes);
  schedules = std::move(newSchedules);
  settings = newSettings;
  return true;
}

void Store::save() { saveTo(path_); }

void Store::saveTo(const std::string& path) const {
  const std::string temporary = path + ".tmp";
  FILE* file = fopen(temporary.c_str(), "w");
  if (!file) throw std::runtime_error("could not open the data file for writing");
  std::string buffer;
  JsonOut out(buffer);
  try {
    out.beginObject().key("scenes").beginArray();
    for (const Scene& s : scenes) {
      buffer += '\n';
      writeScene(out, s);
      flushTo(file, buffer);
    }
    out.endArray().key("schedules").beginArray();
    for (const Schedule& s : schedules) {
      buffer += '\n';
      writeSchedule(out, s);
      flushTo(file, buffer);
    }
    out.endArray();
    buffer += '\n';
    out.key("settings");
    writeSettings(out, settings, true);
    out.endObject();
    buffer += '\n';
    flushTo(file, buffer);
  } catch (...) {
    fclose(file);
    remove(temporary.c_str());
    throw;
  }
  if (fclose(file) != 0) {
    remove(temporary.c_str());
    throw std::runtime_error("could not finish writing the data file");
  }
  if (rename(temporary.c_str(), path.c_str()) != 0) {
    remove(path.c_str());  // for file systems that will not rename over a file
    if (rename(temporary.c_str(), path.c_str()) != 0) throw std::runtime_error("could not replace the data file");
  }
}

Scene* Store::scene(const std::string& id) {
  for (Scene& s : scenes) {
    if (s.id == id) return &s;
  }
  return nullptr;
}

Schedule* Store::schedule(const std::string& id) {
  for (Schedule& s : schedules) {
    if (s.id == id) return &s;
  }
  return nullptr;
}

std::string Store::newId() {
  static const char digits[] = "0123456789abcdef";
  std::string id;
#ifdef ARDUINO
  for (int i = 0; i < 10; i++) id += digits[esp_random() & 15];
#else
  static std::random_device device;
  for (int i = 0; i < 10; i++) id += digits[device() & 15];
#endif
  return id;
}

void Store::writeTimeSpec(JsonOut& out, const TimeSpec& spec) {
  if (spec.type == TimeSpec::NONE) {
    out.null();
  } else if (spec.type == TimeSpec::CLOCK) {
    char time[8];
    snprintf(time, sizeof(time), "%02d:%02d", spec.hour, spec.minute);
    out.beginObject().field("type", "clock").field("time", time).endObject();
  } else {
    out.beginObject().field("type", spec.type == TimeSpec::SUNSET ? "sunset" : "sunrise").field("offset", spec.offset).endObject();
  }
}

void Store::writeScene(JsonOut& out, const Scene& s) {
  out.beginObject().field("name", s.name);
  if (s.preset) {
    out.field("kind", "preset").field("preset", s.presetName);
  } else {
    out.field("kind", "paint").key("lights").beginArray();
    for (const proto::Color& c : s.lights) out.beginArray().value(c[0]).value(c[1]).value(c[2]).value(c[3]).value(c[4]).endArray();
    out.endArray().field("effect", s.effect).field("speed", s.speed);
  }
  out.key("brightness");
  if (s.brightness) out.value(*s.brightness);
  else out.null();
  out.field("id", s.id).endObject();
}

void Store::writeSchedule(JsonOut& out, const Schedule& s, bool closeObject) {
  out.beginObject().field("name", s.name).field("enabled", s.enabled).field("scene_id", s.sceneId);
  out.key("start");
  writeTimeSpec(out, s.start);
  out.key("end");
  writeTimeSpec(out, s.end);
  out.key("days").beginArray();
  for (int day : s.days) out.value(day);
  out.endArray();
  out.key("from");
  if (s.from.empty()) out.null();
  else out.value(s.from);
  out.key("to");
  if (s.to.empty()) out.null();
  else out.value(s.to);
  out.key("brightness");
  if (s.brightness) out.value(*s.brightness);
  else out.null();
  out.field("id", s.id);
  if (closeObject) out.endObject();
}

void Store::writeSettings(JsonOut& out, const Settings& s, bool withTimezone) {
  out.beginObject().key("latitude");
  if (s.latitude) out.value(*s.latitude);
  else out.null();
  out.key("longitude");
  if (s.longitude) out.value(*s.longitude);
  else out.null();
  out.field("palette_limit", s.paletteLimit).key("target");
  if (s.target) {
    out.beginObject().key("name");
    if (s.target->name) out.value(*s.target->name);
    else out.null();
    out.key("address");
    if (s.target->address) out.value(*s.target->address);
    else out.null();
    out.endObject();
  } else {
    out.null();
  }
  if (withTimezone) out.field("timezone", s.timezone);
  out.endObject();
}

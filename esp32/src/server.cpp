#include "server.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <esp_heap_caps.h>
#include <esp_http_server.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <memory>
#include <new>

#include "civil.h"
#include "clean.h"
#include "config.h"
#include "json_out.h"
#include "log.h"
#include "motion.h"
#include "protocol.h"
#include "web_assets.h"
#include "wled.h"

namespace server {

namespace {

const size_t MAX_BODY = 48 * 1024;           // a scene of 200 lights is about 4 KB
const size_t MAX_BACKUP = 512 * 1024;        // PUT /api/backup
const size_t CHUNK = 2048;                   // streamed replies go out in pieces this big
const int WORKERS = 3;                       // requests that wait on the light, at once
const int QUEUE = 8;                         // and waiting their turn
const char* const BACKUP_FILE = "/littlefs/backup.json";
const char* const RESTORE_FILE = "/littlefs/restore.json";

Light* light = nullptr;
Store* store = nullptr;
schedule::Runner* runner = nullptr;
httpd_handle_t httpd = nullptr;
QueueHandle_t jobs = nullptr;
// Bumped whenever a socket number is handed to a new connection, so a late
// answer never goes to a browser that did not ask for it.
std::array<uint32_t, CONFIG_LWIP_MAX_SOCKETS + 64> generations{};

struct Reply {
  int status = 200;
  std::string body;
  const char* type = "application/json";
  bool sent = false;  // the handler streamed it itself
};

struct Request {
  httpd_method_t method;
  std::string path, id, body;
  httpd_req_t* req = nullptr;  // only while running on the server task
};

using Handler = Reply (*)(Request&);

struct Route {
  httpd_method_t method;
  const char* pattern;  // "*" matches one path segment, the id
  Handler handler;
  bool slow;  // talks to the light: run on a worker
};

struct Job {
  int fd;
  uint32_t generation;
  Handler handler;
  Request request;
};

struct Done {
  int fd;
  uint32_t generation;
  Reply reply;
};

const char* statusLine(int status) {
  switch (status) {
    case 200: return "200 OK";
    case 400: return "400 Bad Request";
    case 404: return "404 Not Found";
    case 405: return "405 Method Not Allowed";
    case 413: return "413 Payload Too Large";
    case 502: return "502 Bad Gateway";
    case 503: return "503 Service Unavailable";
    default: return "500 Internal Server Error";
  }
}

Reply errorReply(int status, const std::string& message) {
  Reply r;
  r.status = status;
  JsonOut(r.body).beginObject().field("error", message).endObject();
  return r;
}

// ------------------------------------------------------------------ helpers

JsonObjectConst parseObject(const std::string& text, JsonDocument& doc, bool emptyIsObject = false) {
  if (text.empty() && emptyIsObject) {
    doc.to<JsonObject>();
    return doc.as<JsonObjectConst>();
  }
  const DeserializationError error = deserializeJson(doc, text);
  if (error == DeserializationError::NoMemory) throw std::bad_alloc();
  if (error == DeserializationError::EmptyInput) throw api::BadRequest("Bad request: Expecting value: line 1 column 1 (char 0)");
  if (error) throw api::BadRequest(std::string("Bad request: the body is not valid JSON (") + error.c_str() + ")");
  if (!doc.is<JsonObjectConst>()) throw api::BadRequest("Bad request: the body must be a JSON object");
  return doc.as<JsonObjectConst>();
}

// Keeping more scenes or schedules needs memory; refuse before running out.
void needMemory() {
  if (heap_caps_get_free_size(MALLOC_CAP_8BIT) < 48 * 1024 || heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < 16 * 1024) {
    throw api::BadRequest("The bridge is short of memory, so it cannot keep more. Delete some scenes or schedules first.");
  }
}

void saveOrThrow() {
  try {
    store->save();
  } catch (const std::exception& exc) {
    throw std::runtime_error(std::string("Could not save the bridge's data (") + exc.what() + ").");
  }
}

std::string upper(std::string text) {
  for (char& c : text) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
  return text;
}

bool isAddress(const std::string& a) {  // [0-9A-F]{2}(:[0-9A-F]{2}){5}
  if (a.size() != 17) return false;
  for (size_t i = 0; i < a.size(); i++) {
    if (i % 3 == 2) {
      if (a[i] != ':') return false;
    } else if (!(isdigit(static_cast<unsigned char>(a[i])) || (a[i] >= 'A' && a[i] <= 'F'))) {
      return false;
    }
  }
  return true;
}

bool validTimezone(const std::string& tz) {
  if (tz.size() < 3 || tz.size() > 63) return false;
  if (!(isalpha(static_cast<unsigned char>(tz[0])) || tz[0] == '<')) return false;
  for (char c : tz) {
    if (!(isalnum(static_cast<unsigned char>(c)) || strchr("<>+-,.:/", c))) return false;
  }
  return true;
}

std::string effectiveTimezone(const Settings& s) { return s.timezone.empty() ? S4_TZ : s.timezone; }

// The state payload's members, into an open object.
void writeState(JsonOut& out, std::optional<bool> saved = std::nullopt) {
  light->writeSnapshot(out, saved);
  out.field("version", assets::packageVersion()).key("effects").beginArray();
  for (size_t i = 0; i < proto::EFFECT_COUNT; i++) out.value(proto::EFFECTS[i].name);
  for (size_t i = 0; i < motion::STREAMED_COUNT; i++) out.value(motion::STREAMED[i]);
  out.endArray().key("schedule_log");
  runner->writeLog(out);
  out.field("platform", "esp32");
}

Reply stateReply() {
  Reply r;
  JsonOut out(r.body);
  out.beginObject();
  writeState(out);
  out.endObject();
  return r;
}

void writeTarget(JsonOut& out) {
  bool saved;
  {
    std::lock_guard<std::recursive_mutex> lock(store->mutex);
    saved = store->settings.target.has_value();
  }
  const auto name = light->wantName(), address = light->wantAddress();
  out.key("target").beginObject().key("name");
  if (name) out.value(*name);
  else out.null();
  out.key("address");
  if (address) out.value(*address);
  else out.null();
  out.field("saved", saved).endObject();
}

// A reply sent in pieces as it is written (lists that can grow large).
class Stream {
 public:
  explicit Stream(httpd_req_t* req, const char* type = "application/json") : req_(req), out_(buffer_) {
    httpd_resp_set_type(req_, type);
    httpd_resp_set_hdr(req_, "Cache-Control", "no-store");
  }
  JsonOut& out() { return out_; }
  void flushIfFull() {
    if (buffer_.size() >= CHUNK) flush();
  }
  void flush() {
    if (!buffer_.empty() && ok_) ok_ = httpd_resp_send_chunk(req_, buffer_.data(), buffer_.size()) == ESP_OK;
    buffer_.clear();
  }
  void finish() {
    flush();
    if (ok_) httpd_resp_send_chunk(req_, nullptr, 0);
  }

 private:
  httpd_req_t* req_;
  std::string buffer_;
  JsonOut out_;
  bool ok_ = true;
};

Reply streamed() {
  Reply r;
  r.sent = true;
  return r;
}

// ------------------------------------------------------------------ the light

Reply postRefresh(Request&) {
  light->refresh();
  return stateReply();
}

Reply postPower(Request& r) {
  JsonDocument doc;
  const JsonObjectConst body = parseObject(r.body, doc);
  light->setPower(api::truthy(api::need(body, "on")));
  return stateReply();
}

Reply postBrightness(Request& r) {
  JsonDocument doc;
  const JsonObjectConst body = parseObject(r.body, doc);
  const long long value = api::pyInt(api::need(body, "value"));
  light->setBrightness(static_cast<long>(std::max(-1000LL, std::min(1000LL, value))));
  return stateReply();
}

Reply postPaint(Request& r) {
  JsonDocument doc;
  const JsonObjectConst body = parseObject(r.body, doc);
  std::string effect = "static";
  if (api::has(body, "effect")) {
    JsonVariantConst e = body["effect"];
    if (!e.is<const char*>()) throw api::BadRequest("unknown effect");
    effect = e.as<const char*>();
  }
  if (!motion::known(effect)) throw api::BadRequest("unknown effect");
  std::vector<proto::Color> lights = api::cleanLights(api::get(body, "lights"));
  const long long speed = api::has(body, "speed") ? api::pyInt(body["speed"]) : 5;
  long limit;
  {
    std::lock_guard<std::recursive_mutex> lock(store->mutex);
    limit = store->settings.paletteLimit;
  }
  doc.clear();
  light->paint(std::move(lights), effect, static_cast<long>(std::max(-1000LL, std::min(1000LL, speed))), limit,
               std::nullopt);
  return stateReply();
}

Reply postPresetApply(Request& r) {
  JsonDocument doc;
  const JsonObjectConst body = parseObject(r.body, doc);
  JsonVariantConst name = api::get(body, "name");
  uint16_t opcode;
  const uint8_t* tail;
  size_t length;
  if (!name.is<const char*>() || !assets::findPreset(name.as<const char*>(), opcode, tail, length)) {
    throw api::BadRequest("unknown preset");
  }
  light->raw(opcode, proto::Bytes(tail, tail + length), std::nullopt);
  return stateReply();
}

// ------------------------------------------------------------------ effects

Reply getWled(Request&) {
  Reply r;
  JsonOut out(r.body);
  wled::catalog(out);
  return r;
}

// wled._color: five channels, each int() and clamped, or the fallback.
proto::Color pickColor(JsonVariantConst value, const proto::Color& fallback) {
  std::vector<long long> channels;
  try {
    if (value.is<JsonArrayConst>()) {
      for (JsonVariantConst v : value.as<JsonArrayConst>()) channels.push_back(api::pyInt(v));
    } else if (value.is<const char*>()) {  // a str is iterated character by character
      for (const char* c = value.as<const char*>(); *c; c++) {
        if (!isdigit(static_cast<unsigned char>(*c))) return fallback;
        channels.push_back(*c - '0');
      }
    } else {
      return fallback;
    }
  } catch (const api::BadRequest&) {
    return fallback;
  }
  if (channels.size() != 5) return fallback;
  proto::Color out;
  for (size_t i = 0; i < 5; i++) out[i] = static_cast<uint8_t>(std::max(0LL, std::min(255LL, channels[i])));
  return out;
}

const char* pythonType(JsonVariantConst v) {
  if (v.is<bool>()) return "bool";
  if (v.is<long long>()) return "int";
  return "float";
}

Reply postWledRender(Request& r) {
  // Lays the effect out for this strip. Nothing is sent to the lights: the
  // page shows the result and paints it like any other layout.
  JsonDocument doc;
  const JsonObjectConst body = parseObject(r.body, doc);
  wled::Result result;
  try {
    // In the order Python meets them: the arguments (size, seed), then the
    // effect and strip length, then the colours, then the palette.
    const std::string effect = api::pyStr(api::get(body, "effect"));
    const long n = static_cast<long>(light->segments().value_or(0)) ?: 144;
    std::optional<long> size;
    JsonVariantConst sizeValue = api::get(body, "size");
    if (!sizeValue.isNull()) size = static_cast<long>(std::max(-100000LL, std::min(100000LL, api::pyInt(sizeValue))));
    JsonVariantConst seedValue = api::get(body, "seed");
    const long long seed = api::truthy(seedValue) ? api::pyInt(seedValue) : 0;
    long limit;
    {
      std::lock_guard<std::recursive_mutex> lock(store->mutex);
      limit = store->settings.paletteLimit;
    }
    proto::Color colors[3] = {wled::DEFAULT_COLORS[0], wled::DEFAULT_COLORS[1], wled::DEFAULT_COLORS[2]};
    if (!wled::known(effect) || n < 1 || n > 200) wled::render(effect, n, colors, "", size, seed, limit);  // throws
    JsonVariantConst given = api::get(body, "colors");
    if (api::truthy(given)) {
      if (given.is<JsonArrayConst>()) {
        size_t i = 0;
        for (JsonVariantConst c : given.as<JsonArrayConst>()) {
          if (i >= 3) break;
          colors[i] = pickColor(c, wled::DEFAULT_COLORS[i]);
          i++;
        }
      } else if (!given.is<const char*>() && !given.is<JsonObjectConst>()) {
        throw std::invalid_argument(std::string("'") + pythonType(given) + "' object is not iterable");
      }
    }
    JsonVariantConst palette = api::get(body, "palette");
    if (api::truthy(palette) && (palette.is<JsonArrayConst>() || palette.is<JsonObjectConst>())) {
      throw std::invalid_argument(std::string("unhashable type: '") + (palette.is<JsonArrayConst>() ? "list" : "dict") + "'");
    }
    const std::string paletteName = palette.is<const char*>() ? palette.as<const char*>() : "";
    result = wled::render(effect, n, colors, paletteName, size, seed, limit);
  } catch (const std::invalid_argument& exc) {
    throw api::BadRequest(exc.what());
  } catch (const api::BadRequest& exc) {
    // int() failing inside the render reads as a plain ValueError message.
    std::string message = exc.what();
    if (message.rfind("Bad request: ", 0) == 0) message.erase(0, 13);
    throw api::BadRequest(message);
  }
  Reply reply;
  JsonOut out(reply.body);
  out.beginObject().field("name", result.name).key("lights").beginArray();
  for (const proto::Color& c : result.lights) out.beginArray().value(c[0]).value(c[1]).value(c[2]).value(c[3]).value(c[4]).endArray();
  out.endArray().field("effect", result.effect).field("speed", result.speed).endObject();
  return reply;
}

Reply getPresets(Request&) {
  Reply r;
  JsonOut out(r.body);
  out.beginArray();
  for (size_t i = 0; i < assets::presetCount(); i++) out.value(assets::presetName(i));
  out.endArray();
  return r;
}

// ------------------------------------------------------------------ scenes

Reply getScenes(Request& r) {
  Stream stream(r.req);
  JsonOut& out = stream.out();
  std::lock_guard<std::recursive_mutex> lock(store->mutex);
  out.beginArray();
  for (const Scene& s : store->scenes) {
    Store::writeScene(out, s);
    stream.flushIfFull();
  }
  out.endArray();
  stream.finish();
  return streamed();
}

Reply sceneReply(const Scene& s) {
  Reply r;
  JsonOut out(r.body);
  Store::writeScene(out, s);
  return r;
}

Reply postScene(Request& r) {
  needMemory();
  JsonDocument doc;
  Scene scene = api::cleanScene(parseObject(r.body, doc));
  std::lock_guard<std::recursive_mutex> lock(store->mutex);
  scene.id = Store::newId();
  store->scenes.push_back(scene);
  try {
    saveOrThrow();
  } catch (...) {
    store->scenes.pop_back();
    throw;
  }
  return sceneReply(scene);
}

Reply putScene(Request& r) {
  JsonDocument doc;
  Scene scene = api::cleanScene(parseObject(r.body, doc));
  std::lock_guard<std::recursive_mutex> lock(store->mutex);
  Scene* existing = store->scene(r.id);
  if (!existing) return errorReply(404, "Not Found");
  scene.id = r.id;
  Scene before = *existing;
  *existing = scene;
  try {
    saveOrThrow();
  } catch (...) {
    if (Scene* again = store->scene(r.id)) *again = before;
    throw;
  }
  return sceneReply(scene);
}

Reply ok() {
  Reply r;
  r.body = "{\"ok\":true}";
  return r;
}

Reply deleteScene(Request& r) {
  std::lock_guard<std::recursive_mutex> lock(store->mutex);
  for (const Schedule& s : store->schedules) {
    if (s.sceneId == r.id) {
      throw api::BadRequest("Used by schedule \xE2\x80\x9C" + s.name +
                            "\xE2\x80\x9D. Delete or change that schedule first.");
    }
  }
  const auto before = store->scenes;
  store->scenes.erase(std::remove_if(store->scenes.begin(), store->scenes.end(),
                                     [&](const Scene& s) { return s.id == r.id; }),
                      store->scenes.end());
  try {
    saveOrThrow();
  } catch (...) {
    store->scenes = before;
    throw;
  }
  return ok();
}

Reply postSceneApply(Request& r) {
  applyScene(*light, *store, r.id, std::nullopt);
  return stateReply();
}

// ------------------------------------------------------------------ schedules

void writeWithNext(JsonOut& out, const Schedule& s, long long now) {
  Store::writeSchedule(out, s, false);
  out.key("next");
  schedule::writeNext(out, s, store->settings, now);
  out.endObject();
}

Reply getSchedules(Request& r) {
  Stream stream(r.req);
  JsonOut& out = stream.out();
  const long long now = civil::now();
  std::lock_guard<std::recursive_mutex> lock(store->mutex);
  out.beginArray();
  for (const Schedule& s : store->schedules) {
    writeWithNext(out, s, now);
    stream.flushIfFull();
  }
  out.endArray();
  stream.finish();
  return streamed();
}

Reply scheduleReply(const Schedule& s) {
  Reply r;
  JsonOut out(r.body);
  std::lock_guard<std::recursive_mutex> lock(store->mutex);
  writeWithNext(out, s, civil::now());
  return r;
}

Reply postSchedule(Request& r) {
  needMemory();
  JsonDocument doc;
  const JsonObjectConst body = parseObject(r.body, doc);
  std::lock_guard<std::recursive_mutex> lock(store->mutex);
  Schedule s = api::cleanSchedule(body, *store);
  s.id = Store::newId();
  store->schedules.push_back(s);
  try {
    saveOrThrow();
  } catch (...) {
    store->schedules.pop_back();
    throw;
  }
  return scheduleReply(s);
}

Reply putSchedule(Request& r) {
  JsonDocument doc;
  const JsonObjectConst body = parseObject(r.body, doc);
  std::lock_guard<std::recursive_mutex> lock(store->mutex);
  Schedule s = api::cleanSchedule(body, *store);
  Schedule* existing = store->schedule(r.id);
  if (!existing) return errorReply(404, "Not Found");
  s.id = r.id;
  Schedule before = *existing;
  *existing = s;
  try {
    saveOrThrow();
  } catch (...) {
    if (Schedule* again = store->schedule(r.id)) *again = before;
    throw;
  }
  return scheduleReply(s);
}

Reply deleteSchedule(Request& r) {
  std::lock_guard<std::recursive_mutex> lock(store->mutex);
  const auto before = store->schedules;
  store->schedules.erase(std::remove_if(store->schedules.begin(), store->schedules.end(),
                                        [&](const Schedule& s) { return s.id == r.id; }),
                         store->schedules.end());
  try {
    saveOrThrow();
  } catch (...) {
    store->schedules = before;
    throw;
  }
  return ok();
}

// ------------------------------------------------------------------ bluetooth

Reply getBluetooth(Request&) {
  Reply r;
  JsonOut out(r.body);
  out.beginObject();
  light->writeAdapters(out);
  writeTarget(out);
  out.endObject();
  return r;
}

Reply postScan(Request& r) {
  JsonDocument doc;
  const JsonObjectConst body = parseObject(r.body, doc, true);
  double seconds = 15;
  if (api::has(body, "seconds")) {
    try {
      seconds = api::pyFloat(body["seconds"]);
    } catch (const api::BadRequest&) {
      seconds = 15;
    }
  }
  seconds = std::isnan(seconds) ? 60 : std::max(3.0, std::min(60.0, seconds));
  doc.clear();
  Reply reply;
  JsonOut out(reply.body);
  out.beginObject();
  light->scan(seconds, out);
  writeTarget(out);
  out.endObject();
  return reply;
}

Reply postConnect(Request&) {
  light->reconnect();
  return stateReply();
}

Reply postDisconnect(Request&) {
  light->disconnect();
  return stateReply();
}

Reply postForget(Request&) {
  const bool removed = light->forget();
  Reply r;
  JsonOut out(r.body);
  out.beginObject();
  writeState(out);
  out.field("removed", removed).endObject();
  return r;
}

Reply postResetAdapter(Request&) {
  light->resetAdapter();
  Reply r;
  JsonOut out(r.body);
  out.beginObject();
  writeState(out);
  light->writeAdapters(out);
  out.endObject();
  return r;
}

Reply putTarget(Request& r) {
  JsonDocument doc;
  const JsonObjectConst body = parseObject(r.body, doc);
  std::optional<std::string> name, address;
  bool saved;
  {
    std::lock_guard<std::recursive_mutex> lock(store->mutex);
    const std::optional<Target> before = store->settings.target;
    if (api::truthy(api::get(body, "default"))) {
      store->settings.target.reset();
      std::tie(name, address) = light->defaultTarget();
    } else {
      JsonVariantConst n = api::get(body, "name"), a = api::get(body, "address");
      const std::string nameText = api::firstChars(api::strip(api::truthy(n) ? api::pyStr(n) : ""), 40);
      const std::string addressText = upper(api::strip(api::truthy(a) ? api::pyStr(a) : ""));
      if (!nameText.empty()) name = nameText;
      if (!addressText.empty()) address = addressText;
      if (address && !isAddress(*address)) throw api::BadRequest("addresses look like F4:9D:8A:F9:D8:2F");
      if (!name && !address) throw api::BadRequest("give a controller name or address");
      store->settings.target = Target{name, address};
    }
    try {
      saveOrThrow();
    } catch (...) {
      store->settings.target = before;
      throw;
    }
    saved = store->settings.target.has_value();
  }
  light->setTarget(name, address);
  Reply reply;
  JsonOut out(reply.body);
  out.beginObject();
  writeState(out, saved);
  out.endObject();
  return reply;
}

// ------------------------------------------------------------------ settings

void writeSettings(JsonOut& out, Settings settings) {
  settings.timezone = effectiveTimezone(settings);
  Store::writeSettings(out, settings, true);
}

Reply getSettings(Request&) {
  Reply r;
  JsonOut out(r.body);
  std::lock_guard<std::recursive_mutex> lock(store->mutex);
  writeSettings(out, store->settings);
  return r;
}

// latitude or longitude: None for null or "", else float(value), read from the
// raw text when it is a JSON number so 30.72 stays 30.72.
std::optional<double> coordinate(JsonVariantConst v, const std::string& text, const char* key) {
  if (v.isNull() || (v.is<const char*>() && !*v.as<const char*>())) return std::nullopt;
  if (!v.is<bool>() && (v.is<long long>() || v.is<double>())) {
    const double approximate = api::jsonDouble(v);
    double exact;
    // The raw text, unless it is some other "latitude" deeper in the body
    // (ArduinoJson's own value can be a float step off, so not ==).
    if (api::rawNumber(text, key, exact) && std::fabs(exact - approximate) <= 1e-5 * std::max(1.0, std::fabs(exact))) {
      return exact;
    }
    return approximate;
  }
  return api::pyFloat(v);
}

Reply putSettings(Request& r) {
  JsonDocument doc;
  const JsonObjectConst body = parseObject(r.body, doc);
  std::lock_guard<std::recursive_mutex> lock(store->mutex);
  Settings next = store->settings;
  if (api::has(body, "latitude")) next.latitude = coordinate(body["latitude"], r.body, "latitude");
  if (api::has(body, "longitude")) next.longitude = coordinate(body["longitude"], r.body, "longitude");
  if (next.latitude && !(*next.latitude >= -90 && *next.latitude <= 90)) {
    throw api::BadRequest("latitude is between -90 and 90");
  }
  if (next.longitude && !(*next.longitude >= -180 && *next.longitude <= 180)) {
    throw api::BadRequest("longitude is between -180 and 180");
  }
  if (api::has(body, "palette_limit")) {
    next.paletteLimit = static_cast<int>(std::max(1LL, std::min<long long>(proto::MAX_PALETTE, api::pyInt(body["palette_limit"]))));
  }
  if (api::has(body, "timezone")) {
    JsonVariantConst tz = body["timezone"];
    const std::string rules = tz.isNull() ? "" : api::strip(api::pyStr(tz));
    if (!rules.empty() && !validTimezone(rules)) {
      throw api::BadRequest("time zones are POSIX TZ rules, like CST6CDT,M3.2.0,M11.1.0");
    }
    next.timezone = rules;
  }
  const Settings before = store->settings;
  store->settings = next;
  try {
    saveOrThrow();
  } catch (...) {
    store->settings = before;
    throw;
  }
  if (effectiveTimezone(before) != effectiveTimezone(next)) {
    applyTimezone(next.timezone);
    LOGI("time zone set to %s", effectiveTimezone(next).c_str());
  }
  Reply reply;
  JsonOut out(reply.body);
  writeSettings(out, next);
  return reply;
}

// ------------------------------------------------------------------ ESP32 extras

Reply getLog(Request&) {
  Reply r;
  r.type = "text/plain; charset=utf-8";
  r.body = recentLog();
  return r;
}

// GET /api/backup: data.json, the same file the Raspberry Pi bridge keeps.
Reply getBackup(Request& r) {
  {
    std::lock_guard<std::recursive_mutex> lock(store->mutex);
    store->saveTo(BACKUP_FILE);
  }
  FILE* file = fopen(BACKUP_FILE, "r");
  if (!file) throw std::runtime_error("Could not read the backup back.");
  httpd_resp_set_type(r.req, "application/json");
  httpd_resp_set_hdr(r.req, "Content-Disposition", "attachment; filename=\"data.json\"");
  httpd_resp_set_hdr(r.req, "Cache-Control", "no-store");
  std::unique_ptr<char[]> chunk(new char[CHUNK]);
  size_t n;
  bool sending = true;
  while (sending && (n = fread(chunk.get(), 1, CHUNK, file)) > 0) sending = httpd_resp_send_chunk(r.req, chunk.get(), n) == ESP_OK;
  fclose(file);
  remove(BACKUP_FILE);
  if (sending) httpd_resp_send_chunk(r.req, nullptr, 0);
  return streamed();
}

// PUT /api/backup: replace everything with an uploaded data.json (already
// written to RESTORE_FILE by the server task).
Reply putBackup(Request&) {
  Store incoming(RESTORE_FILE);
  std::string why;
  const bool loaded = incoming.loadFrom(RESTORE_FILE, &why);
  remove(RESTORE_FILE);
  if (!loaded) throw api::BadRequest("That is not a bridge data file (" + why + ").");
  std::optional<Target> target;
  bool timezoneChanged = false;
  {
    std::lock_guard<std::recursive_mutex> lock(store->mutex);
    const auto scenes = store->scenes;
    const auto schedules = store->schedules;
    const Settings settings = store->settings;
    store->scenes = std::move(incoming.scenes);
    store->schedules = std::move(incoming.schedules);
    store->settings = incoming.settings;
    if (store->settings.timezone.empty()) store->settings.timezone = settings.timezone;  // files from the Pi have none
    try {
      saveOrThrow();
    } catch (...) {
      store->scenes = scenes;
      store->schedules = schedules;
      store->settings = settings;
      throw;
    }
    target = store->settings.target;
    timezoneChanged = effectiveTimezone(settings) != effectiveTimezone(store->settings);
    if (timezoneChanged) applyTimezone(store->settings.timezone);
    LOGI("restored %u scenes and %u schedules from a backup", static_cast<unsigned>(store->scenes.size()),
         static_cast<unsigned>(store->schedules.size()));
  }
  if (target) light->setTarget(target->name, target->address);
  else {
    const auto fallback = light->defaultTarget();
    light->setTarget(fallback.first, fallback.second);
  }
  Reply reply;
  std::lock_guard<std::recursive_mutex> lock(store->mutex);
  JsonOut(reply.body)
      .beginObject()
      .field("ok", true)
      .field("scenes", static_cast<long>(store->scenes.size()))
      .field("schedules", static_cast<long>(store->schedules.size()))
      .endObject();
  return reply;
}

// ------------------------------------------------------------------ routing

const Route ROUTES[] = {
    {HTTP_GET, "/api/state", [](Request&) { return stateReply(); }, false},
    {HTTP_POST, "/api/refresh", postRefresh, true},
    {HTTP_POST, "/api/power", postPower, true},
    {HTTP_POST, "/api/brightness", postBrightness, true},
    {HTTP_POST, "/api/paint", postPaint, true},
    {HTTP_GET, "/api/wled", getWled, false},
    {HTTP_POST, "/api/wled/render", postWledRender, false},
    {HTTP_GET, "/api/presets", getPresets, false},
    {HTTP_POST, "/api/presets/apply", postPresetApply, true},
    {HTTP_GET, "/api/scenes", getScenes, false},
    {HTTP_POST, "/api/scenes", postScene, false},
    {HTTP_PUT, "/api/scenes/*", putScene, false},
    {HTTP_DELETE, "/api/scenes/*", deleteScene, false},
    {HTTP_POST, "/api/scenes/*/apply", postSceneApply, true},
    {HTTP_GET, "/api/schedules", getSchedules, false},
    {HTTP_POST, "/api/schedules", postSchedule, false},
    {HTTP_PUT, "/api/schedules/*", putSchedule, false},
    {HTTP_DELETE, "/api/schedules/*", deleteSchedule, false},
    {HTTP_GET, "/api/bluetooth", getBluetooth, false},
    {HTTP_POST, "/api/scan", postScan, true},
    {HTTP_POST, "/api/bluetooth/connect", postConnect, true},
    {HTTP_POST, "/api/bluetooth/disconnect", postDisconnect, true},
    {HTTP_POST, "/api/bluetooth/forget", postForget, true},
    {HTTP_POST, "/api/bluetooth/reset-adapter", postResetAdapter, true},
    {HTTP_PUT, "/api/bluetooth/target", putTarget, true},
    {HTTP_GET, "/api/settings", getSettings, false},
    {HTTP_PUT, "/api/settings", putSettings, false},
    {HTTP_GET, "/api/log", getLog, false},
    {HTTP_GET, "/api/backup", getBackup, false},
    {HTTP_PUT, "/api/backup", putBackup, true},
};

// Matches `path` against a pattern; a "*" segment matches any one segment.
bool matches(const char* pattern, const std::string& path, std::string& id) {
  size_t p = 0, q = 0;
  const size_t plen = strlen(pattern);
  while (p < plen && q <= path.size()) {
    if (pattern[p] == '*') {
      const size_t end = path.find('/', q);
      const size_t stop = end == std::string::npos ? path.size() : end;
      if (stop == q) return false;
      id = path.substr(q, stop - q);
      q = stop;
      p++;
      continue;
    }
    if (q >= path.size() || pattern[p] != path[q]) return false;
    p++;
    q++;
  }
  return p == plen && q == path.size();
}

Reply run(Handler handler, Request& request) {
  try {
    return handler(request);
  } catch (const api::BadRequest& exc) {
    return errorReply(400, exc.what());
  } catch (const proto::ProtocolError& exc) {
    return errorReply(400, std::string("Bad request: ") + exc.what());
  } catch (const LightError& exc) {
    return errorReply(502, exc.what());
  } catch (const std::bad_alloc&) {
    LOGE("out of memory answering %s", request.path.c_str());
    return errorReply(503, "The bridge ran out of memory for that. Try something smaller.");
  } catch (const std::exception& exc) {
    LOGE("%s failed: %s", request.path.c_str(), exc.what());
    return errorReply(500, exc.what());
  }
}

void sendReply(httpd_req_t* req, const Reply& reply) {
  httpd_resp_set_status(req, statusLine(reply.status));
  httpd_resp_set_type(req, reply.type);
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  httpd_resp_send(req, reply.body.data(), reply.body.size());
}

bool sendAll(int fd, const char* data, size_t length) {
  int timeouts = 0;
  while (length > 0) {
    const int n = httpd_socket_send(httpd, fd, data, length, 0);
    if (n == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 3) continue;
    if (n <= 0 || static_cast<size_t>(n) > length) return false;
    data += n;
    length -= static_cast<size_t>(n);
  }
  return true;
}

// On the server task: answer a request a worker has finished.
void sendDone(void* arg) {
  std::unique_ptr<Done> done(static_cast<Done*>(arg));
  if (done->fd < 0 || static_cast<size_t>(done->fd) >= generations.size()) return;
  if (generations[done->fd] != done->generation) return;  // that browser has gone
  char head[200];
  const int length = snprintf(head, sizeof(head),
                              "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %u\r\nCache-Control: no-store\r\n\r\n",
                              statusLine(done->reply.status), done->reply.type,
                              static_cast<unsigned>(done->reply.body.size()));
  if (!sendAll(done->fd, head, static_cast<size_t>(length)) ||
      !sendAll(done->fd, done->reply.body.data(), done->reply.body.size())) {
    httpd_sess_trigger_close(httpd, done->fd);
  }
}

void worker(void*) {
  for (;;) {
    Job* job = nullptr;
    if (xQueueReceive(jobs, &job, portMAX_DELAY) != pdTRUE || !job) continue;
    Done* done = new (std::nothrow) Done{job->fd, job->generation, run(job->handler, job->request)};
    delete job;
    if (done && httpd_queue_work(httpd, sendDone, done) != ESP_OK) delete done;
  }
}

esp_err_t onOpen(httpd_handle_t, int fd) {
  if (fd >= 0 && static_cast<size_t>(fd) < generations.size()) generations[fd]++;
  return ESP_OK;
}

// Reads the request body: into memory, or for a restore into a file.
bool readBody(httpd_req_t* req, std::string* into, FILE* file) {
  size_t remaining = req->content_len;
  std::unique_ptr<char[]> chunk(new char[1024]);
  if (into) into->reserve(remaining);
  int timeouts = 0;
  while (remaining > 0) {
    const int n = httpd_req_recv(req, chunk.get(), std::min<size_t>(remaining, 1024));
    if (n == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 3) continue;
    if (n <= 0) return false;
    if (into) into->append(chunk.get(), static_cast<size_t>(n));
    if (file && fwrite(chunk.get(), 1, static_cast<size_t>(n), file) != static_cast<size_t>(n)) return false;
    remaining -= static_cast<size_t>(n);
  }
  return true;
}

esp_err_t serveIndex(httpd_req_t* req) {
  size_t length;
  const uint8_t* page = assets::indexHtmlGz(length);
  httpd_resp_set_type(req, "text/html; charset=utf-8");
  httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
  httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
  return httpd_resp_send(req, reinterpret_cast<const char*>(page), length);
}

esp_err_t handle(httpd_req_t* req) {
  std::string path = req->uri;
  const size_t query = path.find('?');
  if (query != std::string::npos) path.erase(query);
  if (req->method == HTTP_GET && (path == "/" || path == "/index.html")) return serveIndex(req);

  const Route* route = nullptr;
  bool pathKnown = false;
  std::string id;
  for (const Route& r : ROUTES) {
    std::string candidate;
    if (!matches(r.pattern, path, candidate)) continue;
    pathKnown = true;
    if (r.method == req->method) {
      route = &r;
      id = candidate;
      break;
    }
  }
  if (!route) {
    sendReply(req, pathKnown ? errorReply(405, "Method Not Allowed") : errorReply(404, "Not Found"));
    return ESP_OK;
  }

  Request request;
  request.method = static_cast<httpd_method_t>(req->method);
  request.path = path;
  request.id = id;
  const bool restore = route->handler == putBackup;
  if (req->content_len > (restore ? MAX_BACKUP : MAX_BODY)) {
    sendReply(req, errorReply(413, "The request is too large for the bridge."));
    return ESP_FAIL;  // close the connection rather than read it all
  }
  try {
    if (restore) {
      FILE* file = fopen(RESTORE_FILE, "w");
      if (!file) {
        sendReply(req, errorReply(500, "Could not store the upload."));
        return ESP_OK;
      }
      const bool read = readBody(req, nullptr, file);
      const bool closed = fclose(file) == 0;
      if (!read || !closed) {
        remove(RESTORE_FILE);
        sendReply(req, errorReply(400, "The upload did not arrive in full."));
        return ESP_FAIL;
      }
    } else if (!readBody(req, &request.body, nullptr)) {
      return ESP_FAIL;
    }
  } catch (const std::bad_alloc&) {
    sendReply(req, errorReply(503, "The bridge ran out of memory reading that request."));
    return ESP_FAIL;
  }

  if (!route->slow) {
    request.req = req;
    const Reply reply = run(route->handler, request);
    if (!reply.sent) sendReply(req, reply);
    return ESP_OK;
  }

  // Answered later by a worker (see sendDone). Returning without a reply
  // keeps the connection open.
  const int fd = httpd_req_to_sockfd(req);
  if (fd < 0 || static_cast<size_t>(fd) >= generations.size()) {
    sendReply(req, errorReply(500, "Unexpected connection."));
    return ESP_OK;
  }
  Job* job = new (std::nothrow) Job{fd, generations[fd], route->handler, std::move(request)};
  if (!job || xQueueSend(jobs, &job, 0) != pdTRUE) {
    delete job;
    sendReply(req, errorReply(503, "The bridge is busy with other requests. Try again in a moment."));
  }
  return ESP_OK;
}

}  // namespace

// ------------------------------------------------------------------ public

void applyScene(Light& target, Store& data, const std::string& sceneId, std::optional<int> brightness) {
  Scene scene;
  long limit;
  {
    std::lock_guard<std::recursive_mutex> lock(data.mutex);
    const Scene* found = data.scene(sceneId);
    if (!found) throw LightError("That scene no longer exists.");
    scene = *found;
    limit = data.settings.paletteLimit;
  }
  const std::optional<int> level = brightness && *brightness ? brightness : scene.brightness;
  if (scene.preset) {
    uint16_t opcode;
    const uint8_t* tail;
    size_t length;
    if (!assets::findPreset(scene.presetName, opcode, tail, length)) throw api::BadRequest("unknown preset");
    target.raw(opcode, proto::Bytes(tail, tail + length), level);
  } else {
    target.paint(scene.lights, scene.effect, scene.speed, limit, level);
  }
}

void applyTimezone(const std::string& rules) {
  setenv("TZ", rules.empty() ? S4_TZ : rules.c_str(), 1);
  tzset();
}

bool start(Light& l, Store& s, schedule::Runner& r, uint16_t port) {
  light = &l;
  store = &s;
  runner = &r;
  jobs = xQueueCreate(QUEUE, sizeof(Job*));
  for (int i = 0; i < WORKERS; i++) {
    char name[16];
    snprintf(name, sizeof(name), "http-work%d", i);
    xTaskCreatePinnedToCore(worker, name, 12288, nullptr, 3, nullptr, 1);
  }

  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.server_port = port;
  config.stack_size = 12288;
  config.max_open_sockets = 10;  // of CONFIG_LWIP_MAX_SOCKETS; mDNS, OTA and NTP need the rest
  config.max_uri_handlers = 4;
  config.lru_purge_enable = true;
  config.uri_match_fn = httpd_uri_match_wildcard;
  config.open_fn = onOpen;
  config.core_id = 1;
  if (httpd_start(&httpd, &config) != ESP_OK) {
    LOGE("could not start the web server on port %u", port);
    return false;
  }
  for (httpd_method_t method : {HTTP_GET, HTTP_POST, HTTP_PUT, HTTP_DELETE}) {
    httpd_uri_t uri = {};
    uri.uri = "/*";
    uri.method = method;
    uri.handler = handle;
    httpd_register_uri_handler(httpd, &uri);
  }
  LOGI("web page on port %u", port);
  return true;
}

}  // namespace server

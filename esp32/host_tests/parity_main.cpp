// Host build of the firmware's portable parts. Reads one JSON command per line
// on stdin and answers with one JSON line on stdout; parity.py sends the same
// cases to the Python bridge's modules and compares.
#include <ArduinoJson.h>

#include <cstdlib>
#include <iostream>
#include <string>

#include "civil.h"
#include "clean.h"
#include "json_out.h"
#include "motion.h"
#include "protocol.h"
#include "schedule.h"
#include "store.h"
#include "sun.h"
#include "wled.h"

using proto::Bytes;

namespace {

long long parseIso(const std::string& s) {  // "YYYY-MM-DDTHH:MM[:SS]"
  int y, mo, d, h = 0, mi = 0, sec = 0;
  sscanf(s.c_str(), "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &sec);
  return civil::moment(civil::dayNumber(y, mo, d), h, mi, sec);
}

long long parseDate(const std::string& s) {
  int y, mo, d;
  sscanf(s.c_str(), "%d-%d-%d", &y, &mo, &d);
  return civil::dayNumber(y, mo, d);
}

std::vector<proto::Color> colors(JsonArrayConst list) {
  std::vector<proto::Color> out;
  for (JsonArrayConst c : list) out.push_back({(uint8_t)c[0].as<int>(), (uint8_t)c[1].as<int>(), (uint8_t)c[2].as<int>(),
                                               (uint8_t)c[3].as<int>(), (uint8_t)c[4].as<int>()});
  return out;
}

void writeColors(JsonOut& out, const std::vector<proto::Color>& list) {
  out.beginArray();
  for (const auto& c : list) out.beginArray().value(c[0]).value(c[1]).value(c[2]).value(c[3]).value(c[4]).endArray();
  out.endArray();
}

Settings settingsFrom(JsonObjectConst o) {
  Settings s;
  if (o["latitude"].is<double>()) s.latitude = api::jsonDouble(o["latitude"]);
  if (o["longitude"].is<double>()) s.longitude = api::jsonDouble(o["longitude"]);
  return s;
}

// A schedule as the Python side holds it, through cleanSchedule as the API would.
Schedule scheduleFrom(JsonObjectConst o, Store& store) {
  store.scenes.clear();
  Scene scene;
  scene.id = o["scene_id"].as<const char*>();
  scene.name = "x";
  store.scenes.push_back(scene);
  Schedule s = api::cleanSchedule(o, store);
  s.id = o["id"] | "";
  return s;
}

void run(JsonObjectConst cmd, JsonOut& out) {
  const std::string op = cmd["op"].as<const char*>();
  Store store("/nonexistent");
  try {
    if (op == "frames") {
      auto parts = proto::frames(cmd["seq"], cmd["type"], cmd["opcode"], proto::fromHex(cmd["payload"].as<const char*>()),
                                 cmd["limit"] | proto::SINGLE_FRAME_LIMIT);
      out.beginObject().key("frames").beginArray();
      for (const Bytes& p : parts) out.value(proto::toHex(p));
      out.endArray().endObject();
    } else if (op == "encrypt" || op == "decrypt") {
      const Bytes key = proto::fromHex(cmd["key"].as<const char*>()), iv = proto::fromHex(cmd["iv"].as<const char*>());
      const Bytes data = proto::fromHex(cmd["data"].as<const char*>());
      const Bytes result = op == "encrypt" ? proto::encrypt(key.data(), iv.data(), data) : proto::decrypt(key.data(), iv.data(), data);
      out.beginObject().field("out", proto::toHex(result)).endObject();
    } else if (op == "envelope") {
      out.beginObject().field("out", proto::toHex(proto::envelope(cmd["user"].as<const char*>(), cmd["time"].as<uint32_t>()))).endObject();
    } else if (op == "color_tail") {
      Bytes tail = proto::colorTail(colors(cmd["lights"]), cmd["effect"].as<const char*>(), cmd["speed"], cmd["limit"]);
      out.beginObject().field("tail", proto::toHex(tail)).endObject();
    } else if (op == "reduce") {
      out.beginObject().key("lights");
      writeColors(out, proto::reducePalette(colors(cmd["lights"]), cmd["limit"]));
      out.endObject();
    } else if (op == "parse_state") {
      Bytes body = proto::fromHex(cmd["body"].as<const char*>());
      auto s = proto::parseState(body.data(), body.size());
      out.beginObject();
      if (s.power >= 0) out.field("power", s.power == 1);
      if (s.brightness >= 0) out.field("brightness", s.brightness);
      if (s.segments >= 0) out.field("segments", s.segments);
      if (s.cloudId >= 0) out.field("cloud_id", s.cloudId);
      out.endObject();
    } else if (op == "wled") {
      proto::Color picked[3] = {wled::DEFAULT_COLORS[0], wled::DEFAULT_COLORS[1], wled::DEFAULT_COLORS[2]};
      auto given = colors(cmd["colors"]);
      for (size_t i = 0; i < 3 && i < given.size(); i++) picked[i] = given[i];
      std::optional<long> size;
      if (!cmd["size"].isNull()) size = cmd["size"].as<long>();
      auto r = wled::render(cmd["effect"].as<const char*>(), cmd["n"], picked, cmd["palette"] | "", size,
                            cmd["seed"].as<long long>(), cmd["limit"]);
      out.beginObject().field("name", r.name).key("lights");
      writeColors(out, r.lights);
      out.field("effect", r.effect).field("speed", r.speed).endObject();
    } else if (op == "bloom") {
      const auto lights = colors(cmd["lights"]);
      out.beginObject().field("ms", (long)motion::stepMs(cmd["speed"])).field("steps", motion::bloomSteps(lights)).key("lights");
      writeColors(out, motion::bloomFrame(lights, cmd["step"]));
      out.endObject();
    } else if (op == "catalog") {
      wled::catalog(out);
    } else if (op == "sun") {
      auto at = sun::event(std::string(cmd["kind"].as<const char*>()) == "sunset", parseDate(cmd["date"]),
                           api::jsonDouble(cmd["lat"]), api::jsonDouble(cmd["lon"]));
      out.beginObject().key("at");
      if (at) out.value(civil::iso(*at, true));
      else out.null();
      out.endObject();
    } else if (op == "events") {
      Settings settings = settingsFrom(cmd["settings"]);
      Schedule s = scheduleFrom(cmd["schedule"], store);
      out.beginArray();
      for (auto& e : schedule::events(s, parseDate(cmd["date"]), settings)) {
        out.beginArray().value(civil::iso(e.at, true)).value(e.start ? "start" : "end").endArray();
      }
      out.endArray();
    } else if (op == "next") {
      Settings settings = settingsFrom(cmd["settings"]);
      Schedule s = scheduleFrom(cmd["schedule"], store);
      schedule::writeNext(out, s, settings, parseIso(cmd["now"]));
    } else if (op == "running") {
      Settings settings = settingsFrom(cmd["settings"]);
      Schedule s = scheduleFrom(cmd["schedule"], store);
      auto end = schedule::running(s, settings, parseIso(cmd["now"]));
      if (end) out.value(civil::iso(*end, true));
      else out.null();
    } else if (op == "due") {
      Settings settings = settingsFrom(cmd["settings"]);
      std::vector<Schedule> list;
      for (JsonObjectConst o : cmd["schedules"].as<JsonArrayConst>()) list.push_back(scheduleFrom(o, store));
      out.beginArray();
      for (auto& h : schedule::due(list, settings, parseIso(cmd["after"]), parseIso(cmd["until"]))) {
        out.beginArray().value(civil::iso(h.at, true)).value(h.schedule.id).value(h.start ? "start" : "end").endArray();
      }
      out.endArray();
    } else if (op == "clean_scene") {
      Scene s = api::cleanScene(cmd["body"]);
      s.id = "x";
      Store::writeScene(out, s);
    } else if (op == "clean_schedule") {
      for (JsonVariantConst id : cmd["scenes"].as<JsonArrayConst>()) {
        Scene scene;
        scene.id = id.as<const char*>();
        store.scenes.push_back(scene);
      }
      Schedule s = api::cleanSchedule(cmd["body"], store);
      s.id = "x";
      Store::writeSchedule(out, s);
    } else if (op == "store") {
      Store copy(cmd["in"].as<const char*>());
      std::string error;
      if (!copy.load(&error)) throw std::runtime_error("load failed: " + error);
      copy.saveTo(cmd["out"].as<const char*>());
      out.beginObject().field("scenes", (long)copy.scenes.size()).field("schedules", (long)copy.schedules.size()).endObject();
    } else {
      out.beginObject().field("error", "unknown op " + op).endObject();
    }
  } catch (const api::BadRequest& e) {
    out.beginObject().field("error", e.what()).endObject();
  } catch (const std::exception& e) {
    out.beginObject().field("error", e.what()).endObject();
  }
}

}  // namespace

int main() {
  std::string line;
  JsonDocument doc;
  while (std::getline(std::cin, line)) {
    std::string reply;
    JsonOut out(reply);
    if (deserializeJson(doc, line)) {
      out.beginObject().field("error", "bad command").endObject();
    } else {
      run(doc.as<JsonObjectConst>(), out);
    }
    std::cout << reply << '\n';
  }
  return 0;
}

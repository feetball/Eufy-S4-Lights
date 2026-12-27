// Scenes, schedules and settings, kept in one JSON file in the same layout as
// the Python bridge's data.json, so the file can be copied between the two.
#pragma once

#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "json_out.h"
#include "protocol.h"

struct TimeSpec {
  enum Type { NONE, CLOCK, SUNSET, SUNRISE } type = NONE;
  int hour = 0, minute = 0;  // CLOCK
  int offset = 0;            // SUNSET / SUNRISE, in minutes
};

struct Scene {
  std::string id, name;
  bool preset = false;  // kind "preset" (a captured frame) or "paint"
  std::string presetName;
  std::vector<proto::Color> lights;
  std::string effect = "static";
  int speed = 5;
  std::optional<int> brightness;
};

struct Schedule {
  std::string id, name;
  bool enabled = true;
  std::string sceneId;
  TimeSpec start, end;     // end.type NONE: leave the lights on
  std::vector<int> days;   // Monday = 0; empty = every day
  std::string from, to;    // yearly window "MM-DD", may wrap New Year; empty = all year
  std::optional<int> brightness;
};

struct Target {
  std::optional<std::string> name, address;
};

struct Settings {
  std::optional<double> latitude, longitude;
  int paletteLimit = 50;
  std::optional<Target> target;  // controller picked on the Bluetooth tab
  std::string timezone;          // POSIX TZ string (ESP32 only)
};

class Store {
 public:
  explicit Store(std::string path) : path_(std::move(path)) {}

  // Reads the file; keeps the defaults for anything missing. False (with a
  // reason) when the file is absent or cannot be parsed.
  bool load(std::string* error = nullptr);
  bool loadFrom(const std::string& path, std::string* error = nullptr);
  // Writes the file (through a temporary file). Throws std::runtime_error.
  void save();
  void saveTo(const std::string& path) const;
  const std::string& path() const { return path_; }

  // Lock this around any use of the data below.
  std::recursive_mutex mutex;
  std::vector<Scene> scenes;
  std::vector<Schedule> schedules;
  Settings settings;

  Scene* scene(const std::string& id);
  Schedule* schedule(const std::string& id);
  static std::string newId();

  static void writeScene(JsonOut& out, const Scene& scene);
  static void writeSchedule(JsonOut& out, const Schedule& schedule, bool closeObject = true);
  static void writeTimeSpec(JsonOut& out, const TimeSpec& spec);
  static void writeSettings(JsonOut& out, const Settings& settings, bool withTimezone);

 private:
  std::string path_;
};

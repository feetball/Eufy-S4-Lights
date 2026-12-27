// Runs schedules on the bridge: a scene on at one time, lights off at another.
// A port of s4bridge/scheduler.py; times are local moments (see civil.h).
#pragma once

#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "json_out.h"
#include "store.h"

namespace schedule {

constexpr int TICK_SECONDS = 20;
constexpr int RETRY_MINUTES = 15;  // how long to keep retrying a failed start that has no end time

std::optional<long long> resolve(const TimeSpec& spec, long long day, const Settings& settings);
bool inWindow(long long day, const std::string& from, const std::string& to);

struct Event {
  long long at;
  bool start;  // or end
};
// Start/end moments of the run that begins on `day`.
std::vector<Event> events(const Schedule& s, long long day, const Settings& settings);

struct Hit {
  long long at;
  Schedule schedule;  // a copy: firing can take a minute and the store may change meanwhile
  bool start;
};
// Everything in (after, until], oldest first.
std::vector<Hit> due(const std::vector<Schedule>& schedules, const Settings& settings, long long after,
                     long long until);
// If `now` is inside one of the schedule's runs, the moment that run ends.
std::optional<long long> running(const Schedule& s, const Settings& settings, long long now);
// {"start": "2026-12-13T17:21", "end": ...} for the next week.
void writeNext(JsonOut& out, const Schedule& s, const Settings& settings, long long now);

class Runner {
 public:
  // Both may throw; the message goes into the log shown on the page.
  using Apply = std::function<void(const std::string& sceneId, std::optional<int> brightness)>;
  using TurnOff = std::function<void()>;

  Runner(Store& store, Apply apply, TurnOff turnOff);

  // Call once the clock is right, then tick() every TICK_SECONDS.
  void begin(long long now);
  void tick(long long now);
  bool started() const { return started_; }
  void writeLog(JsonOut& out);

 private:
  void catchUp(long long now);
  void settle(long long now);
  void fire(const Schedule& s, bool start, long long now, bool late = false);
  void owe(const std::string& id, long long until);

  Store& store_;
  Apply apply_;
  TurnOff turnOff_;
  bool started_ = false;
  long long last_ = 0;
  // Starts still owed: schedule id -> when to give up, in the order they
  // became owed. Filled at startup (the bridge came up partway through a run)
  // and when a start fails (lights out of reach).
  std::vector<std::pair<std::string, long long>> owed_;
  struct Entry {
    std::string at, schedule, error;
    bool start, ok, late;
  };
  std::deque<Entry> log_;
  std::mutex logMutex_;
};

}  // namespace schedule

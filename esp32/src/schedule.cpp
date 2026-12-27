#include "schedule.h"

#include <algorithm>
#include <cstdlib>

#include "civil.h"
#include "log.h"
#include "sun.h"

namespace schedule {

std::optional<long long> resolve(const TimeSpec& spec, long long day, const Settings& settings) {
  switch (spec.type) {
    case TimeSpec::CLOCK:
      return civil::moment(day, spec.hour, spec.minute);
    case TimeSpec::SUNSET:
    case TimeSpec::SUNRISE: {
      if (!settings.latitude || !settings.longitude) return std::nullopt;
      auto base = sun::event(spec.type == TimeSpec::SUNSET, day, *settings.latitude, *settings.longitude);
      if (!base) return std::nullopt;
      return *base + spec.offset * 60LL;
    }
    default:
      return std::nullopt;
  }
}

static int monthDay(const std::string& text) {  // "MM-DD" -> MM * 100 + DD, ordered like Python's tuples
  return std::atoi(text.c_str()) * 100 + std::atoi(text.c_str() + text.find('-') + 1);
}

bool inWindow(long long day, const std::string& from, const std::string& to) {
  if (from.empty() || to.empty()) return true;
  const civil::Date date = civil::fromDayNumber(day);
  const int key = date.month * 100 + date.day, a = monthDay(from), b = monthDay(to);
  return a <= b ? (a <= key && key <= b) : (key >= a || key <= b);
}

std::vector<Event> events(const Schedule& s, long long day, const Settings& settings) {
  if (!s.days.empty() && std::find(s.days.begin(), s.days.end(), civil::weekday(day)) == s.days.end()) return {};
  if (!inWindow(day, s.from, s.to)) return {};
  const auto start = resolve(s.start, day, settings);
  if (!start) return {};
  std::vector<Event> out = {{*start, true}};
  auto end = resolve(s.end, day, settings);
  if (end) {
    if (*end <= *start) {
      const auto next = resolve(s.end, day + 1, settings);
      end = next ? *next : *end + 86400;
    }
    out.push_back({*end, false});
  }
  return out;
}

std::vector<Hit> due(const std::vector<Schedule>& schedules, const Settings& settings, long long after,
                     long long until) {
  std::vector<Hit> hits;
  for (const Schedule& s : schedules) {
    if (!s.enabled) continue;
    for (int offset : {1, 0}) {
      for (const Event& e : events(s, civil::dayOf(until) - offset, settings)) {
        if (after < e.at && e.at <= until) hits.push_back({e.at, s, e.start});
      }
    }
  }
  std::stable_sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) { return a.at < b.at; });
  return hits;
}

std::optional<long long> running(const Schedule& s, const Settings& settings, long long now) {
  if (!s.enabled) return std::nullopt;
  for (int offset : {1, 0}) {
    std::optional<long long> start, end;
    for (const Event& e : events(s, civil::dayOf(now) - offset, settings)) (e.start ? start : end) = e.at;
    if (start && end && *start <= now && now < *end) return end;
  }
  return std::nullopt;
}

void writeNext(JsonOut& out, const Schedule& s, const Settings& settings, long long now) {
  out.beginObject();
  bool haveStart = false, haveEnd = false;
  for (int offset = -1; offset < 8; offset++) {
    for (const Event& e : events(s, civil::dayOf(now) + offset, settings)) {
      bool& have = e.start ? haveStart : haveEnd;
      if (e.at > now && !have) {
        have = true;
        out.field(e.start ? "start" : "end", civil::iso(e.at, false));
      }
    }
  }
  out.endObject();
}

// ------------------------------------------------------------------ runner

Runner::Runner(Store& store, Apply apply, TurnOff turnOff)
    : store_(store), apply_(std::move(apply)), turnOff_(std::move(turnOff)) {}

void Runner::begin(long long now) {
  last_ = now;
  catchUp(now);
  started_ = true;
}

void Runner::tick(long long now) {
  if (!started_) return;
  settle(now);
  // After a long gap (clock reset, bridge stalled) do not replay a whole day.
  const long long windowStart = std::max(last_, now - 10 * 60);
  std::vector<Hit> hits;
  {
    std::lock_guard<std::recursive_mutex> lock(store_.mutex);
    hits = due(store_.schedules, store_.settings, windowStart, now);
  }
  for (const Hit& hit : hits) fire(hit.schedule, hit.start, now);
  last_ = now;
}

void Runner::owe(const std::string& id, long long until) {
  for (auto& entry : owed_) {
    if (entry.first == id) {
      entry.second = until;
      return;
    }
  }
  owed_.emplace_back(id, until);
}

void Runner::catchUp(long long now) {
  // Note every schedule whose run is under way, so its scene gets shown.
  std::lock_guard<std::recursive_mutex> lock(store_.mutex);
  for (const Schedule& s : store_.schedules) {
    if (auto end = running(s, store_.settings, now)) {
      owe(s.id, *end);
      LOGI("schedule %s is under way; showing its scene", s.name.c_str());
    }
  }
}

void Runner::settle(long long now) {
  // Try again to show the scenes that are still owed.
  const auto owed = owed_;
  for (const auto& entry : owed) {
    std::optional<Schedule> s;
    bool gone;
    {
      std::lock_guard<std::recursive_mutex> lock(store_.mutex);
      if (const Schedule* found = store_.schedule(entry.first)) s = *found;
      gone = !s || !s->enabled || now >= entry.second;
      // Edited since, so no longer a run in progress:
      if (!gone && s->end.type != TimeSpec::NONE && !running(*s, store_.settings, now)) gone = true;
    }
    if (gone) {
      owed_.erase(std::remove_if(owed_.begin(), owed_.end(), [&](const std::pair<std::string, long long>& e) {
                    return e.first == entry.first;
                  }),
                  owed_.end());
    } else {
      fire(*s, true, now, true);
    }
  }
}

void Runner::fire(const Schedule& s, bool start, long long now, bool late) {
  Entry entry{civil::iso(now, true), s.name, "", start, true, late};
  try {
    if (start) apply_(s.sceneId, s.brightness);
    else turnOff_();
    owed_.erase(std::remove_if(owed_.begin(), owed_.end(),
                               [&](const std::pair<std::string, long long>& e) { return e.first == s.id; }),
                owed_.end());
  } catch (const std::exception& exc) {
    if (start && !s.id.empty()) {
      if (late) return;  // already reported once; keep trying quietly
      std::optional<long long> until;
      {
        std::lock_guard<std::recursive_mutex> lock(store_.mutex);
        until = running(s, store_.settings, now);
      }
      owe(s.id, until.value_or(now + RETRY_MINUTES * 60));
    }
    entry.ok = false;
    entry.error = exc.what();
    LOGW("schedule %s %s failed: %s", s.name.c_str(), start ? "start" : "end", exc.what());
  }
  std::lock_guard<std::mutex> lock(logMutex_);
  log_.push_back(entry);
  while (log_.size() > 30) log_.pop_front();
}

void Runner::writeLog(JsonOut& out) {
  std::lock_guard<std::mutex> lock(logMutex_);
  out.beginArray();
  for (const Entry& e : log_) {
    out.beginObject().field("at", e.at).field("schedule", e.schedule).field("kind", e.start ? "start" : "end").field("ok", e.ok);
    if (e.late) out.field("late", true);
    if (!e.ok) out.field("error", e.error);
    out.endObject();
  }
  out.endArray();
}

}  // namespace schedule

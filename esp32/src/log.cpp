#ifdef ARDUINO

#include "log.h"

#include <Arduino.h>

#include <cstdarg>
#include <ctime>
#include <deque>
#include <mutex>

namespace {
std::mutex mutex;
std::deque<std::string> lines;
const size_t KEEP = 120;
}  // namespace

void logLine(char level, const char* format, ...) {
  char message[256];
  va_list args;
  va_start(args, format);
  vsnprintf(message, sizeof(message), format, args);
  va_end(args);

  char stamp[32];
  const time_t now = time(nullptr);
  if (now > 1700000000) {  // the clock has been set
    struct tm parts;
    localtime_r(&now, &parts);
    strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &parts);
  } else {
    snprintf(stamp, sizeof(stamp), "+%lu.%03lus", millis() / 1000, millis() % 1000);
  }
  std::string line = std::string(stamp) + " " + level + " " + message;
  Serial.println(line.c_str());
  std::lock_guard<std::mutex> lock(mutex);
  lines.push_back(std::move(line));
  while (lines.size() > KEEP) lines.pop_front();
}

std::string recentLog() {
  std::lock_guard<std::mutex> lock(mutex);
  std::string out;
  for (const std::string& line : lines) out += line + "\n";
  return out;
}

#endif  // ARDUINO

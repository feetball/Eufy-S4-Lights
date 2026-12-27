// Calendar arithmetic for schedules. A "moment" is a local wall-clock time
// counted in seconds from 1970-01-01 00:00 with no time zone attached, like
// the naive datetimes the Python bridge uses. A "day" is a day number on the
// same scale (moment / 86400).
#pragma once

#include <cstdio>
#include <ctime>
#include <string>

namespace civil {

struct Date {
  int year;
  int month;  // 1-12
  int day;    // 1-31
};

// Howard Hinnant's days_from_civil / civil_from_days.
inline long long dayNumber(int y, int m, int d) {
  y -= m <= 2;
  const long long era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + static_cast<long long>(doe) - 719468;
}

inline Date fromDayNumber(long long z) {
  z += 719468;
  const long long era = (z >= 0 ? z : z - 146096) / 146097;
  const unsigned doe = static_cast<unsigned>(z - era * 146097);
  const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  const int y = static_cast<int>(yoe) + static_cast<int>(era * 400);
  const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const unsigned mp = (5 * doy + 2) / 153;
  const int d = static_cast<int>(doy - (153 * mp + 2) / 5 + 1);
  const int m = static_cast<int>(mp < 10 ? mp + 3 : mp - 9);
  return {y + (m <= 2), m, d};
}

inline bool validDate(int y, int m, int d) {
  if (m < 1 || m > 12 || d < 1) return false;
  static const int lengths[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  const bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
  return d <= lengths[m - 1] + (m == 2 && leap);
}

inline long long floorDiv(long long a, long long b) { return a / b - ((a % b != 0) && ((a < 0) != (b < 0))); }

inline long long dayOf(long long moment) { return floorDiv(moment, 86400); }

// Monday = 0, like Python's date.weekday(). 1970-01-01 was a Thursday.
inline int weekday(long long day) { return static_cast<int>(((day + 3) % 7 + 7) % 7); }

inline long long moment(long long day, int hour, int minute, int second = 0) {
  return day * 86400 + hour * 3600 + minute * 60 + second;
}

// Python's isoformat(timespec="minutes") / ("seconds").
inline std::string iso(long long m, bool seconds) {
  const Date d = fromDayNumber(dayOf(m));
  const long long rest = m - dayOf(m) * 86400;
  char buffer[32];
  if (seconds) {
    snprintf(buffer, sizeof(buffer), "%04d-%02d-%02dT%02d:%02d:%02d", d.year, d.month, d.day,
             static_cast<int>(rest / 3600), static_cast<int>(rest / 60 % 60), static_cast<int>(rest % 60));
  } else {
    snprintf(buffer, sizeof(buffer), "%04d-%02d-%02dT%02d:%02d", d.year, d.month, d.day,
             static_cast<int>(rest / 3600), static_cast<int>(rest / 60 % 60));
  }
  return buffer;
}

// Local wall-clock moment of a Unix time, by the TZ rules in force.
inline long long localMoment(time_t unixTime) {
  struct tm parts;
  localtime_r(&unixTime, &parts);
  return moment(dayNumber(parts.tm_year + 1900, parts.tm_mon + 1, parts.tm_mday), parts.tm_hour, parts.tm_min,
                parts.tm_sec);
}

inline long long now() { return localMoment(time(nullptr)); }

}  // namespace civil

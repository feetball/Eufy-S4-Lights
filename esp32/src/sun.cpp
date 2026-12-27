#include "sun.h"

#include <cmath>

#include "civil.h"

namespace sun {

namespace {

const double PI = 3.141592653589793;
// As CPython computes them: one multiplication by a precomputed factor.
double radians(double d) { return d * (PI / 180.0); }
double degrees(double r) { return r * (180.0 / PI); }
double pyfmod(double a, double b) {  // Python's %
  double m = std::fmod(a, b);
  if (m != 0.0 && ((b < 0) != (m < 0))) m += b;
  return m;
}

double julianDay(int year, int month, int day) {
  if (month <= 2) {
    year -= 1;
    month += 12;
  }
  const int a = static_cast<int>(year / 100.0);
  const int b = 2 - a + static_cast<int>(a / 4.0);
  return static_cast<int>(365.25 * (year + 4716)) + static_cast<int>(30.6001 * (month + 1)) + day + 0 + b - 1524.5;
}

double julianCentury(double jd) { return (jd - 2451545.0) / 36525.0; }

double geomMeanLongSun(double jc) { return pyfmod(280.46646 + jc * (36000.76983 + 0.0003032 * jc), 360.0); }
double geomMeanAnomalySun(double jc) { return 357.52911 + jc * (35999.05029 - 0.0001537 * jc); }
double eccentricLocationEarthOrbit(double jc) { return 0.016708634 - jc * (0.000042037 + 0.0000001267 * jc); }

double sunEqOfCenter(double jc) {
  const double mrad = radians(geomMeanAnomalySun(jc));
  const double sinm = std::sin(mrad), sin2m = std::sin(mrad + mrad), sin3m = std::sin(mrad + mrad + mrad);
  return sinm * (1.914602 - jc * (0.004817 + 0.000014 * jc)) + sin2m * (0.019993 - 0.000101 * jc) + sin3m * 0.000289;
}

double sunTrueLong(double jc) { return geomMeanLongSun(jc) + sunEqOfCenter(jc); }

double sunApparentLong(double jc) {
  const double omega = 125.04 - 1934.136 * jc;
  return sunTrueLong(jc) - 0.00569 - 0.00478 * std::sin(radians(omega));
}

double meanObliquityOfEcliptic(double jc) {
  const double seconds = 21.448 - jc * (46.815 + jc * (0.00059 - jc * (0.001813)));
  return 23.0 + (26.0 + (seconds / 60.0)) / 60.0;
}

double obliquityCorrection(double jc) {
  const double omega = 125.04 - 1934.136 * jc;
  return meanObliquityOfEcliptic(jc) + 0.00256 * std::cos(radians(omega));
}

double sunDeclination(double jc) {
  const double e = obliquityCorrection(jc), lambd = sunApparentLong(jc);
  return degrees(std::asin(std::sin(radians(e)) * std::sin(radians(lambd))));
}

double varY(double jc) {
  const double y = std::tan(radians(obliquityCorrection(jc)) / 2.0);
  return y * y;
}

double eqOfTime(double jc) {
  const double l0 = geomMeanLongSun(jc), e = eccentricLocationEarthOrbit(jc), m = geomMeanAnomalySun(jc);
  const double y = varY(jc);
  const double sin2l0 = std::sin(2.0 * radians(l0)), sinm = std::sin(radians(m)), cos2l0 = std::cos(2.0 * radians(l0));
  const double sin4l0 = std::sin(4.0 * radians(l0)), sin2m = std::sin(2.0 * radians(m));
  const double etime = y * sin2l0 - 2.0 * e * sinm + 4.0 * e * y * sinm * cos2l0 - 0.5 * y * y * sin4l0 -
                       1.25 * e * e * sin2m;
  return degrees(etime) * 4.0;
}

double refractionAtZenith(double zenith) {
  const double elevation = 90 - zenith;
  if (elevation >= 85.0) return 0;
  double correction = 0.0;
  const double te = std::tan(radians(elevation));
  if (elevation > 5.0) {
    correction = 58.1 / te - 0.07 / (te * te * te) + 0.000086 / (te * te * te * te * te);
  } else if (elevation > -0.575) {
    const double step1 = -12.79 + elevation * 0.711;
    const double step2 = 103.4 + elevation * step1;
    const double step3 = -518.2 + elevation * step2;
    correction = 1735.0 + elevation * step3;
  } else {
    correction = -20.774 / te;
  }
  return correction / 3600.0;
}

// astral.sun.time_of_transit for the sun's upper limb at the horizon: Unix
// time of the event on UTC date `day`, or nothing if it does not happen.
std::optional<long long> transit(long long day, double latitude, double longitude, bool setting) {
  const double SUN_APPARENT_RADIUS = 32.0 / (60.0 * 2.0);
  const double zenith = 90.0 + SUN_APPARENT_RADIUS;
  latitude = std::max(-89.8, std::min(89.8, latitude));
  const double refraction = refractionAtZenith(zenith);
  const civil::Date date = civil::fromDayNumber(day);
  const double jd = julianDay(date.year, date.month, date.day);
  double adjustment = 0.0, timeUtc = 0.0;
  for (int pass = 0; pass < 2; pass++) {
    const double jc = julianCentury(jd + adjustment);
    const double declination = sunDeclination(jc);
    const double h = (std::cos(radians(zenith + refraction)) - std::sin(radians(latitude)) * std::sin(radians(declination))) /
                     (std::cos(radians(latitude)) * std::cos(radians(declination)));
    if (h < -1.0 || h > 1.0) return std::nullopt;  // the sun stays up or down all day
    double hourAngle = std::acos(h);
    if (setting) hourAngle = -hourAngle;
    const double delta = -longitude - degrees(hourAngle);
    double offset = delta * 4.0 - eqOfTime(jc);
    if (offset < -720.0) offset += 1440;
    timeUtc = 720.0 + offset;
    adjustment = timeUtc / 1440.0;
  }
  // minutes_to_timedelta, to whole seconds
  const long long days = static_cast<long long>(timeUtc / 1440);
  const double minutes = (timeUtc - days * 1440) * 60;
  return (day + days) * 86400 + static_cast<long long>(minutes);
}

}  // namespace

std::optional<long long> event(bool sunset, long long day, double latitude, double longitude) {
  // Like astral.sun.sunrise/sunset: if the event lands on another local date,
  // try the neighbouring UTC date once.
  auto utc = transit(day, latitude, longitude, sunset);
  if (!utc) return std::nullopt;
  long long local = civil::localMoment(static_cast<time_t>(*utc));
  const long long localDay = civil::dayOf(local);
  if (localDay == day) return local;
  utc = transit(day + (localDay < day ? 1 : -1), latitude, longitude, sunset);
  if (!utc) return std::nullopt;
  local = civil::localMoment(static_cast<time_t>(*utc));
  if (civil::dayOf(local) == day) return local;
  return std::nullopt;
}

}  // namespace sun

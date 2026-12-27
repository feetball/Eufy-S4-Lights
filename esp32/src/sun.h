// Sunrise and sunset, by the same method as the astral package the Python
// bridge uses (NOAA solar equations, standard refraction, sea level).
#pragma once

#include <optional>

namespace sun {

// Local moment (see civil.h) of sunrise or sunset on local day `day`, or
// nothing when the sun does not cross the horizon that day.
std::optional<long long> event(bool sunset, long long day, double latitude, double longitude);

}  // namespace sun

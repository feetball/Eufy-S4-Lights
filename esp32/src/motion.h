// Motions the bridge drives itself, one still layout after another.
// A port of s4bridge/motion.py (see there for the idea); keep the two in step.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "protocol.h"

namespace motion {

extern const char* const STREAMED[];
extern const size_t STREAMED_COUNT;

bool streamed(const std::string& effect);
bool known(const std::string& effect);  // built into the controller, or streamed
uint32_t stepMs(long speed);

long bloomSteps(const std::vector<proto::Color>& lights);
std::vector<proto::Color> bloomFrame(const std::vector<proto::Color>& lights, long step);

}  // namespace motion

// Effects in the style of WLED, built from what the S4 controller can do.
// A port of s4bridge/wled.py (see there for the idea); keep the two in step.
#pragma once

#include <optional>
#include <string>
#include <vector>

#include "json_out.h"
#include "protocol.h"

namespace wled {

using proto::Color;

struct Result {
  std::string name;
  std::vector<Color> lights;
  std::string effect;  // the controller's motion
  long speed;
};

// Colours used when the request gives fewer than three.
extern const Color DEFAULT_COLORS[3];

bool known(const std::string& effect);
// Throws std::invalid_argument with the Python message for an unknown effect
// or a strip outside 1-200 lights. No `size` means the effect's default.
Result render(const std::string& effect, long n, const Color colors[3], const std::string& palette,
              std::optional<long> size,
              long long seed, long limit = proto::MAX_PALETTE);
void catalog(JsonOut& out);

}  // namespace wled

#include "motion.h"

#include <algorithm>
#include <utility>

namespace motion {

using proto::Color;
using Lights = std::vector<Color>;

const char* const STREAMED[] = {"bloom"};
const size_t STREAMED_COUNT = sizeof(STREAMED) / sizeof(STREAMED[0]);

namespace {

const Color OFF = {0, 0, 0, 0, 0};
// Per step for speeds 1-10; 8 is the pace of the lights bloom was modelled on.
const uint32_t STEP_MS[proto::MAX_SPEED] = {860, 661, 509, 391, 301, 232, 178, 137, 105, 81};

// Stretches of equal colour as (start, end).
std::vector<std::pair<long, long>> runsOf(const Lights& lights) {
  std::vector<std::pair<long, long>> out;
  const long n = static_cast<long>(lights.size());
  long start = 0;
  for (long i = 1; i <= n; i++) {
    if (i == n || lights[i] != lights[start]) {
      out.push_back({start, i});
      start = i;
    }
  }
  return out;
}

// How many steps bloom can close and open from the painted layout.
std::pair<long, long> reachOf(const std::vector<std::pair<long, long>>& runs) {
  long reach[2] = {0, 0};
  for (size_t k = 0; k < runs.size(); k++) reach[k % 2] = std::max(reach[k % 2], (runs[k].second - runs[k].first + 1) / 2);
  return {reach[0], reach[1]};
}

}  // namespace

bool streamed(const std::string& effect) {
  for (size_t i = 0; i < STREAMED_COUNT; i++) {
    if (effect == STREAMED[i]) return true;
  }
  return false;
}

bool known(const std::string& effect) { return proto::effectCode(effect) >= 0 || streamed(effect); }

uint32_t stepMs(long speed) { return STEP_MS[std::max(1L, std::min(static_cast<long>(proto::MAX_SPEED), speed)) - 1]; }

long bloomSteps(const Lights& lights) {
  const auto reach = reachOf(runsOf(lights));
  return std::max(1L, 2 * (reach.first + reach.second));
}

Lights bloomFrame(const Lights& lights, long step) {
  // Every other run, beginning with the first, opens from its middle over the
  // runs beside it until they meet, then closes to nothing and starts again.
  const auto runs = runsOf(lights);
  const auto reach = reachOf(runs);
  const long close = reach.first, half = reach.first + reach.second;
  Lights out = lights;
  if (!half) return out;
  const long at = (step + close) % (2 * half);
  const long offset = (at <= half ? at : 2 * half - at) - close;
  const long n = static_cast<long>(lights.size());
  auto fill = [&out](long from, long count, const Color& color) {
    std::fill(out.begin() + from, out.begin() + from + count, color);
  };
  for (size_t k = 0; k < runs.size(); k += 2) {
    const long start = runs[k].first, end = runs[k].second;
    const Color color = lights[start];
    if (offset > 0) {
      if (k > 0) {  // its half of the gap on the left
        const long count = std::min(offset, (start - runs[k - 1].first) / 2);
        fill(start - count, count, color);
      }
      if (k + 1 < runs.size()) {
        const long gap = runs[k + 1].second - end;
        fill(end, std::min(offset, (gap + 1) / 2), color);
        if (k + 2 == runs.size()) {  // the strip ends here: open from its end too
          const long count = std::min(offset, gap / 2);
          fill(n - count, count, color);
        }
      }
    } else if (offset < 0) {
      const Color before = k > 0 ? lights[start - 1] : end < n ? lights[end] : OFF;
      const Color after = end < n ? lights[end] : before;
      const long right = std::min(-offset, (end - start) / 2);
      fill(start, std::min(-offset, (end - start + 1) / 2), before);
      fill(end - right, right, after);
    }
  }
  return out;
}

}  // namespace motion

// HTTP API and web page: the routes of s4bridge/server.py, on the ESP-IDF
// web server. Requests that talk to the light can take a minute (finding and
// connecting to the controller), so they run on worker tasks and answer when
// done, while the page's state polling is answered at once.
#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "light.h"
#include "schedule.h"
#include "store.h"

namespace server {

// Shows a saved scene. Used by the page and by the schedules. Throws.
void applyScene(Light& light, Store& store, const std::string& sceneId, std::optional<int> brightness);

// Local time rules: a POSIX TZ string, or empty for the build default.
void applyTimezone(const std::string& rules);

// Starts the web server and its workers. False if it could not start.
bool start(Light& light, Store& store, schedule::Runner& runner, uint16_t port);

}  // namespace server

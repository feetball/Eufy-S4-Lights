// Logging: to the serial port and a ring of recent lines (GET /api/log) on the
// ESP32, to stderr in the host tests.
#pragma once

#include <string>

void logLine(char level, const char* format, ...) __attribute__((format(printf, 2, 3)));
#define LOGI(...) logLine('I', __VA_ARGS__)
#define LOGW(...) logLine('W', __VA_ARGS__)
#define LOGE(...) logLine('E', __VA_ARGS__)

// Recent lines, oldest first (ESP32 only).
std::string recentLog();

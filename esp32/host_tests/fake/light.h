// Host build stand-in for the light, behaving like MockLight in
// s4bridge/light.py, so the server's replies can be compared with the Python
// bridge running on MockLight. Same interface as ../../src/light.h.
#pragma once

#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "json_out.h"
#include "protocol.h"

class LightError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

class Light {
 public:
  Light();
  void setPower(bool on);
  void setBrightness(long percent);
  void paint(std::vector<proto::Color> lights, const std::string& effect, long speed, long paletteLimit,
             std::optional<int> brightness);
  void raw(uint16_t opcode, const proto::Bytes& tail, std::optional<int> brightness);
  void refresh() {}
  void reconnect();
  void disconnect();
  bool forget() { return true; }
  void resetAdapter() {}
  void setTarget(std::optional<std::string> name, std::optional<std::string> address);
  void scan(double seconds, JsonOut& out);
  void writeSnapshot(JsonOut& out, std::optional<bool> saved = std::nullopt);
  void writeAdapters(JsonOut& out);
  std::optional<std::string> wantName();
  std::optional<std::string> wantAddress();
  std::optional<long> segments();
  std::pair<std::optional<std::string>, std::optional<std::string>> defaultTarget() const { return defaultTarget_; }

 private:
  void command(const std::string& label);

  std::mutex mutex_;
  bool connected_ = true, paused_ = false;
  std::optional<bool> power_ = true;
  std::optional<long> brightness_ = 80, segments_ = 144;
  std::optional<long long> cloudId_ = 0;
  std::optional<std::string> name_ = std::string("T8L04_MOCK"), serial_ = std::string("T8L04MOCK0000001"),
                              firmware_ = std::string("mock"), address_ = std::string("AA:BB:CC:00:00:01"), lastError_;
  bool haveCommand_ = false;
  std::string commandLabel_;
  std::optional<std::vector<proto::Color>> lights_;
  std::optional<std::string> wantName_ = std::string("T8L04_MOCK"), wantAddress_;
  std::pair<std::optional<std::string>, std::optional<std::string>> defaultTarget_{std::string("T8L04_MOCK"),
                                                                                  std::nullopt};
};

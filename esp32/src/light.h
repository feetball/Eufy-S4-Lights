// Connection to one light controller over Bluetooth. A port of BleLight in
// s4bridge/light.py: same handshake, retries, reconnect-after-hang-up and
// messages, on NimBLE and FreeRTOS instead of bleak and asyncio.
#pragma once

#include <NimBLEDevice.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include <array>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "json_out.h"
#include "protocol.h"

// Something went wrong talking to the light; the message is for the page.
class LightError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

class Light : private NimBLEClientCallbacks {
 public:
  Light(std::optional<std::string> name, std::optional<std::string> address, std::string userId);

  // Call after NimBLEDevice::init(). Starts the task that polls the light and
  // reconnects when the link drops.
  void begin();

  // User actions. They block (up to a minute when the bridge has to find the
  // controller first) and throw LightError.
  void setPower(bool on);
  void setBrightness(long percent);
  void paint(std::vector<proto::Color> lights, const std::string& effect, long speed, long paletteLimit,
             std::optional<int> brightness);
  void raw(uint16_t opcode, const proto::Bytes& tail, std::optional<int> brightness);
  void refresh();
  void reconnect();
  void disconnect();
  bool forget();
  void resetAdapter();
  void setTarget(std::optional<std::string> name, std::optional<std::string> address);
  // Listens for `seconds` and writes {"adapters", "error", "seconds", "devices"}
  // members into an open JSON object.
  void scan(double seconds, JsonOut& out);

  // The state members of GET /api/state, into an open JSON object. With
  // `saved`, the target also says whether it was picked on the page.
  void writeSnapshot(JsonOut& out, std::optional<bool> saved = std::nullopt);
  // "adapters" and "error" members, into an open JSON object.
  void writeAdapters(JsonOut& out);
  std::optional<std::string> wantName();
  std::optional<std::string> wantAddress();
  std::optional<long> segments();
  std::pair<std::optional<std::string>, std::optional<std::string>> defaultTarget() const { return defaultTarget_; }

 private:
  struct State {
    bool connected = false;
    std::optional<bool> power;
    std::optional<long> brightness, segments;
    std::optional<long long> cloudId;
    std::optional<std::string> name, serial, firmware, lastError, address;
    std::optional<int> rssi;
    bool haveCommand = false;
    std::string commandLabel, commandDetail;
    bool commandOk = false;
    double commandAt = 0;
    bool paused = false;  // disconnected on purpose: no automatic reconnects
    std::optional<double> lastAttempt;
  };
  struct Found {
    NimBLEAddress address;
    std::string name;
    int rssi;
  };

  // NimBLE callbacks (Bluetooth task)
  void onConnect(NimBLEClient* client) override;
  void onDisconnect(NimBLEClient* client, int reason) override;
  bool onConnParamsUpdateRequest(NimBLEClient* client, const ble_gap_upd_params* params) override;
  void onNotify(const uint8_t* data, size_t length);

  void makeClient();
  static void pollTask(void* self);
  void poll();

  // A motion the bridge sends step by step (see motion.h).
  struct Show {
    std::vector<proto::Color> lights;
    uint32_t stepMs;
    long steps;
  };
  using ShowPtr = std::shared_ptr<const Show>;
  static void playTask(void* self);
  void play();
  void setShow(ShowPtr show);
  ShowPtr currentShow();
  bool playing(const ShowPtr& show);  // still wanted, and the lights are on and ours

  bool paused();
  bool powerOn();
  void noteCommand(const std::string& label, bool ok, const std::string& detail);

  // These run with opLock_ held.
  bool ready();
  Found find();
  void connect();
  void dropLink();
  void send(uint16_t opcode, const proto::Bytes& tail, uint8_t type, bool encrypted);
  proto::Bytes request(uint16_t opcode, const proto::Bytes& tail, uint8_t type, bool encrypted,
                       uint32_t timeoutMs = 5000);
  // `step` marks a step of a running show: it is dropped if something newer
  // has replaced the show by the time the link is free.
  void command(uint16_t opcode, const proto::Bytes& tail, const std::string& label, const ShowPtr& step = nullptr);
  void forgetIdentity();  // stateMutex_ held

  class OpLock {
   public:
    explicit OpLock(SemaphoreHandle_t m) : m_(m) { xSemaphoreTake(m_, portMAX_DELAY); }
    ~OpLock() { xSemaphoreGive(m_); }

   private:
    SemaphoreHandle_t m_;
  };

  const std::string userId_;
  uint8_t initialKey_[16];
  std::pair<std::optional<std::string>, std::optional<std::string>> defaultTarget_;

  SemaphoreHandle_t opLock_;  // one thing at a time on the link, like the Python lock
  SemaphoreHandle_t wake_;    // given when the link drops, to reconnect without waiting
  std::mutex stateMutex_;     // state_, lights_, show_ and the wanted controller
  State state_;
  std::optional<std::vector<proto::Color>> lights_;  // last layout sent
  std::optional<std::string> wantName_, wantAddress_;
  ShowPtr show_;                                     // the motion being sent, if any
  bool showHeld_ = false;                            // the lights are being switched off
  SemaphoreHandle_t showStarted_;

  NimBLEClient* client_ = nullptr;
  NimBLERemoteCharacteristic* writeChar_ = nullptr;
  uint16_t seq_ = 1;
  size_t singleLimit_ = proto::SINGLE_FRAME_LIMIT;
  unsigned long connectedAt_ = 0;
  volatile bool linkUp_ = false;

  // Shared with the notification callback.
  std::mutex wireMutex_;
  std::optional<std::array<uint8_t, 16>> sessionKey_;
  std::optional<std::array<uint8_t, 16>> serial_;
  std::map<std::pair<uint16_t, uint16_t>, std::map<int, proto::Bytes>> fragments_;
  int waitOpcode_ = -1;
  bool waitFailed_ = false;
  proto::Bytes waitResult_;
  SemaphoreHandle_t waitDone_;
};

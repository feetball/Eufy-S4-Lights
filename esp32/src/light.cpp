#include "light.h"

#include <Arduino.h>
#include <sys/time.h>

#include <algorithm>
#include <cctype>
#include <cstdarg>
#include <cstring>

#include "config.h"
#include "log.h"
#include "motion.h"
#include "scan.h"

namespace {

const uint32_t STEP_DELAY_MS = 150;
const uint32_t POLL_MS = 30000;
const uint32_t TARGET_SCAN_MS = 45000;  // some controllers go ~20 s between adverts
const uint32_t COLLECT_MS = 20000;
const uint16_t MIN_MTU = proto::FRAGMENT_BYTES + 1 + proto::FRAME_OVERHEAD + 3;  // one split frame per packet

const char* const PAUSED =
    "The bridge is disconnected on purpose. Press Connect on the Bluetooth tab.";

double wallClock() {
  struct timeval now;
  gettimeofday(&now, nullptr);
  return now.tv_sec + now.tv_usec / 1e6;
}

std::string lower(std::string text) {
  for (char& c : text) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
  return text;
}

std::string upper(std::string text) {
  for (char& c : text) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
  return text;
}

// bytes.decode("ascii", "replace")
std::string asciiText(const proto::Bytes& bytes) {
  std::string out;
  for (uint8_t c : bytes) {
    if (c < 0x80) out += static_cast<char>(c);
    else out += "\xEF\xBF\xBD";
  }
  return out;
}

std::string format(const char* pattern, ...) __attribute__((format(printf, 1, 2)));
std::string format(const char* pattern, ...) {
  char buffer[200];
  va_list args;
  va_start(args, pattern);
  vsnprintf(buffer, sizeof(buffer), pattern, args);
  va_end(args);
  return buffer;
}

std::string bleError(int rc) {
  const char* text = NimBLEUtils::returnCodeToString(rc);
  if (text && *text) return format("%s, code %d", text, rc);
  return format("code %d", rc);
}

void sleepMs(uint32_t ms) { vTaskDelay(pdMS_TO_TICKS(ms)); }

// Listening on the shared scan for as long as this object lives.
class Subscription {
 public:
  explicit Subscription(ScanHub::Listener* listener) : listener_(listener) { scanHub.subscribe(listener_); }
  ~Subscription() { scanHub.unsubscribe(listener_); }

 private:
  ScanHub::Listener* listener_;
};

// The named controller: done at the first advert that matches.
class Watch : public ScanHub::Listener {
 public:
  Watch(const std::optional<std::string>& name, const std::optional<std::string>& address)
      : name_(name.value_or("")), address_(lower(address.value_or(""))), done_(xSemaphoreCreateBinary()) {}
  ~Watch() override { vSemaphoreDelete(done_); }

  void onAdvert(const NimBLEAdvertisedDevice* d) override {
    const std::string local = d->getName();
    const bool match = (!address_.empty() && lower(d->getAddress().toString()) == address_) ||
                       (!name_.empty() && local == name_);
    if (!match) return;
    std::lock_guard<std::mutex> lock(mutex_);
    if (hit_) return;
    hit_ = true;
    address = d->getAddress();
    heardName = local;
    rssi = d->getRSSI();
    xSemaphoreGive(done_);
  }

  bool wait(uint32_t ms) { return xSemaphoreTake(done_, pdMS_TO_TICKS(ms)) == pdTRUE; }

  NimBLEAddress address;
  std::string heardName;
  int rssi = 0;

 private:
  std::string name_, address_;
  SemaphoreHandle_t done_;
  std::mutex mutex_;
  bool hit_ = false;
};

// Everything heard for a while, latest advert per device.
class Collect : public ScanHub::Listener {
 public:
  struct Entry {
    NimBLEAddress address;
    std::string name;
    int rssi;
  };

  void onAdvert(const NimBLEAdvertisedDevice* d) override {
    const std::string key = d->getAddress().toString();
    std::lock_guard<std::mutex> lock(mutex);
    auto it = std::find_if(heard.begin(), heard.end(), [&](const Entry& e) { return e.address.toString() == key; });
    if (it == heard.end()) {
      if (heard.size() >= 250) return;
      heard.push_back({d->getAddress(), "", d->getRSSI()});
      it = heard.end() - 1;
    }
    // BlueZ merges the name from earlier adverts; so does this.
    if (d->haveName() && !d->getName().empty()) it->name = d->getName();
    it->rssi = d->getRSSI();
  }

  std::mutex mutex;
  std::vector<Entry> heard;
};

}  // namespace

Light::Light(std::optional<std::string> name, std::optional<std::string> address, std::string userId)
    : userId_(std::move(userId)),
      defaultTarget_(name, address),
      opLock_(xSemaphoreCreateMutex()),
      wake_(xSemaphoreCreateBinary()),
      wantName_(std::move(name)),
      wantAddress_(std::move(address)),
      showStarted_(xSemaphoreCreateBinary()),
      waitDone_(xSemaphoreCreateBinary()) {
  memcpy(initialKey_, userId_.data(), sizeof(initialKey_));
}

void Light::begin() {
  makeClient();
  xTaskCreatePinnedToCore(pollTask, "light-poll", 8192, this, 2, nullptr, 1);
  xTaskCreatePinnedToCore(playTask, "light-play", 8192, this, 2, nullptr, 1);
}

void Light::makeClient() {
  client_ = NimBLEDevice::createClient();
  client_->setClientCallbacks(this, false);
  // 30-50 ms interval and a 6 s supervision timeout: a short timeout drops
  // the link at the first few missed packets, and the controller is often at
  // the edge of range.
  client_->setConnectionParams(24, 40, 0, 600);
  client_->setConnectTimeout(30000);
}

// ------------------------------------------------------------------ state

bool Light::paused() {
  std::lock_guard<std::mutex> lock(stateMutex_);
  return state_.paused;
}

bool Light::powerOn() {
  std::lock_guard<std::mutex> lock(stateMutex_);
  return state_.power.value_or(false);
}

std::optional<std::string> Light::wantName() {
  std::lock_guard<std::mutex> lock(stateMutex_);
  return wantName_;
}

std::optional<std::string> Light::wantAddress() {
  std::lock_guard<std::mutex> lock(stateMutex_);
  return wantAddress_;
}

std::optional<long> Light::segments() {
  std::lock_guard<std::mutex> lock(stateMutex_);
  return state_.segments;
}

void Light::noteCommand(const std::string& label, bool ok, const std::string& detail) {
  std::lock_guard<std::mutex> lock(stateMutex_);
  state_.haveCommand = true;
  state_.commandLabel = label;
  state_.commandOk = ok;
  state_.commandDetail = detail;
  state_.commandAt = wallClock();
  if (ok) state_.lastError.reset();
}

void Light::forgetIdentity() {
  // stateMutex_ held
  state_.name.reset();
  state_.serial.reset();
  state_.firmware.reset();
  state_.rssi.reset();
  state_.segments.reset();
  state_.power.reset();
  state_.brightness.reset();
  state_.cloudId.reset();
  state_.address.reset();
  state_.lastError.reset();
}

void Light::writeSnapshot(JsonOut& out, std::optional<bool> saved) {
  std::lock_guard<std::mutex> lock(stateMutex_);
  const State& s = state_;
  auto text = [&out](const std::optional<std::string>& v) {
    if (v) out.value(*v);
    else out.null();
  };
  auto number = [&out](const auto& v) {
    if (v) out.value(*v);
    else out.null();
  };
  out.field("connected", s.connected).key("power");
  number(s.power);
  out.key("brightness");
  number(s.brightness);
  out.key("segments");
  number(s.segments);
  out.key("cloud_id");
  number(s.cloudId);
  out.key("name");
  text(s.name);
  out.key("serial");
  text(s.serial);
  out.key("firmware");
  text(s.firmware);
  out.key("rssi");
  number(s.rssi);
  out.key("last_error");
  text(s.lastError);
  out.key("last_command");
  if (s.haveCommand) {
    out.beginObject().field("label", s.commandLabel).field("ok", s.commandOk).field("at", s.commandAt);
    if (!s.commandOk) out.field("detail", s.commandDetail);
    out.endObject();
  } else {
    out.null();
  }
  out.key("address");
  text(s.address);
  out.field("paused", s.paused).key("last_attempt");
  number(s.lastAttempt);
  out.field("mock", false).key("lights");
  if (lights_) {
    out.beginArray();
    for (const proto::Color& c : *lights_) out.beginArray().value(c[0]).value(c[1]).value(c[2]).value(c[3]).value(c[4]).endArray();
    out.endArray();
  } else {
    out.null();
  }
  out.key("target").beginObject().key("name");
  text(wantName_);
  out.key("address");
  text(wantAddress_);
  if (saved) out.field("saved", *saved);
  out.endObject().key("default_target").beginObject().key("name");
  text(defaultTarget_.first);
  out.key("address");
  text(defaultTarget_.second);
  out.endObject();
}

void Light::writeAdapters(JsonOut& out) {
  const bool up = NimBLEDevice::isInitialized();
  out.key("adapters").beginArray().beginObject().field("id", "esp32-s3").key("address");
  if (up) out.value(upperAddress(NimBLEDevice::getAddress()));
  else out.null();
  out.field("name", S4_HOSTNAME)
      .field("powered", up)
      .field("discovering", up && scanHub.scanning())
      .field("manufacturer", "Espressif")
      .field("product", "ESP32-S3 built-in Bluetooth")
      .endObject()
      .endArray();
  out.key("error");
  if (up) out.null();
  else out.value("The Bluetooth radio is off. Press Reset adapter, or restart the bridge.");
}

// ------------------------------------------------------------------ polling

void Light::pollTask(void* self) {
  static_cast<Light*>(self)->poll();
  vTaskDelete(nullptr);
}

void Light::poll() {
  // Commands carry the time; give the network clock a moment to arrive first.
  for (int i = 0; i < 40 && time(nullptr) < 1700000000; i++) sleepMs(500);
  for (;;) {
    if (paused()) {
      sleepMs(1000);
      continue;
    }
    try {
      refresh();
    } catch (const LightError& exc) {
      LOGW("status poll failed: %s", exc.what());
    } catch (const std::exception& exc) {
      LOGE("status poll crashed: %s", exc.what());
    }
    // Sleep until the next poll, or until the link drops. The S4 hangs up
    // about 45 s after every connect, so reconnect straight away.
    xSemaphoreTake(wake_, 0);
    if (xSemaphoreTake(wake_, pdMS_TO_TICKS(POLL_MS)) == pdTRUE) sleepMs(1000);
  }
}

// ------------------------------------------------- motions the bridge sends

void Light::playTask(void* self) {
  static_cast<Light*>(self)->play();
  vTaskDelete(nullptr);
}

void Light::setShow(ShowPtr show) {
  {
    std::lock_guard<std::mutex> lock(stateMutex_);
    show_ = std::move(show);
  }
  xSemaphoreGive(showStarted_);
}

Light::ShowPtr Light::currentShow() {
  std::lock_guard<std::mutex> lock(stateMutex_);
  return show_;
}

bool Light::playing(const ShowPtr& show) {
  std::lock_guard<std::mutex> lock(stateMutex_);
  return show && show_ == show && !showHeld_ && state_.power.value_or(true) && !state_.paused;
}

void Light::play() {
  ShowPtr show;
  long step = 0;
  uint32_t due = 0, wait = 0;
  for (;;) {
    const ShowPtr now = currentShow();
    if (now != show) {
      show = now;
      step = 0;
      wait = 0;
      if (show) due = millis() + show->stepMs;
    }
    if (!show) {
      xSemaphoreTake(showStarted_, portMAX_DELAY);
      continue;
    }
    if (!playing(show)) {  // switched off or disconnected: carry on afterwards
      sleepMs(500);
      due = millis();
      continue;
    }
    if (!linkUp_) sleepMs(1000);
    const int32_t early = static_cast<int32_t>(due - millis());
    sleepMs(early > 10 ? early : 10);
    const long following = (step + 1) % show->steps;
    try {
      command(proto::OP_COLOR, proto::colorTail(motion::bloomFrame(show->lights, following)), "paint", show);
    } catch (const std::exception& exc) {
      wait = wait ? std::min<uint32_t>(30000, wait * 2) : 2000;
      LOGW("motion step failed, trying again in %u s: %s", static_cast<unsigned>(wait / 1000), exc.what());
      xSemaphoreTake(showStarted_, 0);
      xSemaphoreTake(showStarted_, pdMS_TO_TICKS(wait));  // or until something else is shown
      due = millis();
      continue;
    }
    // A slow link stretches the motion instead of skipping steps.
    step = following;
    wait = 0;
    due += show->stepMs;
    if (static_cast<int32_t>(due - millis()) < 0) due = millis();
  }
}

// ------------------------------------------------------------------ actions

void Light::setPower(bool on) {
  // Hold a running motion first, so no step follows the switch-off.
  auto hold = [this](bool held) {
    std::lock_guard<std::mutex> lock(stateMutex_);
    showHeld_ = held;
  };
  if (!on) hold(true);
  try {
    command(proto::OP_POWER_SETTINGS, proto::powerTail(on), "power");
  } catch (...) {
    hold(false);
    throw;
  }
  std::lock_guard<std::mutex> lock(stateMutex_);
  state_.power = on;
  showHeld_ = false;
}

void Light::setBrightness(long percent) {
  command(proto::OP_POWER_SETTINGS, proto::brightnessTail(percent), "brightness");
  std::lock_guard<std::mutex> lock(stateMutex_);
  state_.brightness = std::max(0L, std::min(100L, percent));
}

void Light::paint(std::vector<proto::Color> lights, const std::string& effect, long speed, long paletteLimit,
                  std::optional<int> brightness) {
  const std::optional<long> count = segments();
  if (count && *count > 0) lights.resize(static_cast<size_t>(*count), proto::Color{0, 0, 0, 0, 0});
  ShowPtr show;
  if (motion::streamed(effect)) {
    if (lights.empty()) throw proto::ProtocolError("no lights given");
    const long limit = std::max(1L, std::min(paletteLimit, static_cast<long>(proto::MAX_PALETTE) - 1));  // room for unlit
    auto next = std::make_shared<Show>();
    next->lights = proto::reducePalette(lights, static_cast<int>(limit));
    next->stepMs = motion::stepMs(speed);
    next->steps = motion::bloomSteps(next->lights);
    show = next;
  }
  const proto::Bytes tail =
      show ? proto::colorTail(show->lights) : proto::colorTail(lights, effect, speed, paletteLimit);
  setShow(nullptr);
  if (!powerOn()) {
    setPower(true);
    sleepMs(500);
  }
  if (brightness) setBrightness(*brightness);
  command(proto::OP_COLOR, tail, "paint");
  {
    std::lock_guard<std::mutex> lock(stateMutex_);
    lights_ = std::move(lights);
  }
  setShow(show);
}

void Light::raw(uint16_t opcode, const proto::Bytes& tail, std::optional<int> brightness) {
  setShow(nullptr);
  if (!powerOn()) {
    setPower(true);
    sleepMs(500);
  }
  if (brightness) setBrightness(*brightness);
  command(opcode, tail, format("preset 0x%04x", opcode));
  {
    std::lock_guard<std::mutex> lock(stateMutex_);
    lights_.reset();
  }
  setShow(nullptr);  // in case a paint finished while this one waited
}

void Light::command(uint16_t opcode, const proto::Bytes& tail, const std::string& label, const ShowPtr& step) {
  OpLock lock(opLock_);
  if (step && !playing(step)) return;
  if (paused()) throw LightError(PAUSED);
  std::string last;
  for (int attempt = 0; attempt < 2; attempt++) {
    try {
      if (!ready()) connect();
      const proto::Bytes reply = request(opcode, tail, 2, true);
      if (reply.empty() || reply[0] != 0x00) {
        const std::string hex = proto::toHex(reply);
        noteCommand(label, false, hex);
        throw LightError("The light rejected the " + label + " command (reply " + hex + ").");
      }
      if (!step) {  // the steps of a motion are not worth reporting
        noteCommand(label, true, "");
      } else {
        std::lock_guard<std::mutex> state(stateMutex_);
        state_.lastError.reset();
      }
      return;
    } catch (const LightError& exc) {
      last = exc.what();
      if (last.find("rejected") != std::string::npos) break;
      dropLink();
    }
  }
  {
    std::lock_guard<std::mutex> state(stateMutex_);
    state_.lastError = last;
  }
  throw LightError(last);
}

void Light::refresh() {
  OpLock lock(opLock_);
  if (paused()) throw LightError(PAUSED);
  try {
    if (!ready()) connect();
    const proto::Bytes reply = request(proto::OP_STATUS, proto::statusTail(), 2, true);
    std::lock_guard<std::mutex> state(stateMutex_);
    if (!reply.empty() && reply[0] == 0x00) {
      const proto::StateFields f = proto::parseState(reply.data() + 1, reply.size() - 1);
      if (f.power >= 0) state_.power = f.power != 0;
      if (f.brightness >= 0) state_.brightness = f.brightness;
      if (f.segments >= 0) state_.segments = f.segments;
      if (f.cloudId >= 0) state_.cloudId = f.cloudId;
    }
    state_.lastError.reset();
  } catch (const LightError& exc) {
    {
      std::lock_guard<std::mutex> state(stateMutex_);
      state_.lastError = exc.what();
    }
    dropLink();
    throw;
  }
}

void Light::reconnect() {
  OpLock lock(opLock_);
  {
    std::lock_guard<std::mutex> state(stateMutex_);
    state_.paused = false;
  }
  dropLink();
  try {
    connect();
  } catch (const LightError& exc) {
    std::lock_guard<std::mutex> state(stateMutex_);
    state_.lastError = exc.what();
    throw;
  }
}

void Light::disconnect() {
  {
    OpLock lock(opLock_);
    {
      std::lock_guard<std::mutex> state(stateMutex_);
      state_.paused = true;
    }
    dropLink();
    std::lock_guard<std::mutex> state(stateMutex_);
    state_.lastError.reset();
  }
  LOGI("disconnected on request; automatic reconnects paused");
}

bool Light::forget() {
  std::string address;
  bool removed = false;
  {
    OpLock lock(opLock_);
    {
      std::lock_guard<std::mutex> state(stateMutex_);
      if (state_.address && !state_.address->empty()) address = *state_.address;
      else if (wantAddress_ && !wantAddress_->empty()) address = *wantAddress_;
    }
    if (address.empty()) {
      throw LightError(
          "The bridge has not found the controller yet, so there is nothing to forget. Run a scan first.");
    }
    dropLink();
    // The bond, if any, is stored under the address and its type; try both.
    for (uint8_t type : {BLE_ADDR_PUBLIC, BLE_ADDR_RANDOM}) {
      const NimBLEAddress peer(address, type);
      if (!peer.isNull() && NimBLEDevice::isBonded(peer)) removed |= NimBLEDevice::deleteBond(peer);
    }
  }
  LOGI("forgot %s (removed=%s)", address.c_str(), removed ? "true" : "false");
  return removed;
}

void Light::resetAdapter() {
  {
    OpLock lock(opLock_);
    dropLink();
    scanHub.pause();
    // A fresh client afterwards: the old one's timers belong to the stopped stack.
    if (client_) NimBLEDevice::deleteClient(client_);
    client_ = nullptr;
    const bool stopped = NimBLEDevice::deinit(false);
    linkUp_ = false;
    sleepMs(1500);
    if (!NimBLEDevice::isInitialized() && !NimBLEDevice::init(S4_HOSTNAME)) {
      throw LightError("Could not restart the Bluetooth radio. Restart the bridge (unplug it for a moment).");
    }
    NimBLEDevice::setPower(S4_TX_POWER);
    makeClient();
    sleepMs(500);
    scanHub.resume();
    if (!stopped) throw LightError("The Bluetooth radio would not stop, so it was not reset. Restart the bridge.");
  }
  LOGI("Bluetooth radio restarted on request");
}

void Light::setTarget(std::optional<std::string> name, std::optional<std::string> address) {
  {
    OpLock lock(opLock_);
    dropLink();
    std::lock_guard<std::mutex> state(stateMutex_);
    wantName_ = std::move(name);
    wantAddress_ = std::move(address);
    show_.reset();
    forgetIdentity();
    state_.paused = false;
  }
  const auto n = wantName(), a = wantAddress();
  LOGI("controller set to %s", n ? n->c_str() : a ? a->c_str() : "strongest T8L light");
}

void Light::scan(double seconds, JsonOut& out) {
  // No lock: the scan shares the radio's one scan with the bridge's own
  // search (see ScanHub), so it never waits for a connection attempt.
  Sightings seen;
  {
    Subscription subscription(&seen);
    sleepMs(static_cast<uint32_t>(seconds * 1000));
  }
  std::optional<std::string> connected, name, wantedName, wantedAddress;
  std::optional<int> rssi;
  {
    std::lock_guard<std::mutex> state(stateMutex_);
    if (state_.connected && linkUp_) connected = state_.address;
    name = state_.name;
    rssi = state_.rssi;
    wantedName = wantName_;
    wantedAddress = wantAddress_;
  }
  writeAdapters(out);
  out.field("seconds", seconds).key("devices");
  seen.writeRows(out, wantedName, wantedAddress, connected, name, rssi);
}

// ------------------------------------------------------------------ connection

bool Light::ready() {
  if (!client_ || !linkUp_ || !client_->isConnected()) return false;
  std::lock_guard<std::mutex> wire(wireMutex_);
  return sessionKey_.has_value();
}

Light::Found Light::find() {
  std::optional<std::string> name, address;
  {
    std::lock_guard<std::mutex> state(stateMutex_);
    name = wantName_;
    address = wantAddress_;
  }
  if ((name && !name->empty()) || (address && !address->empty())) {
    // A named controller: stop as soon as it is heard.
    Watch watch(name, address);
    bool heard;
    {
      Subscription subscription(&watch);
      heard = watch.wait(TARGET_SCAN_MS);
    }
    if (!heard) {
      throw LightError(format("Could not find %s over Bluetooth in %u s. Close the eufy app, or check the Bluetooth "
                              "tab to see whether the adapter can hear it.",
                              (name && !name->empty() ? *name : *address).c_str(), TARGET_SCAN_MS / 1000));
    }
    std::lock_guard<std::mutex> state(stateMutex_);
    state_.name = !watch.heardName.empty() ? watch.heardName : name;
    state_.rssi = watch.rssi;
    state_.address = upperAddress(watch.address);
    return {watch.address, state_.name.value_or(""), watch.rssi};
  }

  Collect collect;
  {
    Subscription subscription(&collect);
    sleepMs(COLLECT_MS);
  }
  const Collect::Entry* best = nullptr;
  std::lock_guard<std::mutex> lock(collect.mutex);
  for (const Collect::Entry& e : collect.heard) {
    if (upper(e.name).rfind("T8L", 0) != 0) continue;
    if (!best || e.rssi > best->rssi) best = &e;
  }
  if (!best) {
    throw LightError(
        "Could not find a T8L light over Bluetooth. Close the eufy app, or move the bridge closer to the "
        "controller.");
  }
  std::lock_guard<std::mutex> state(stateMutex_);
  state_.name = best->name;
  state_.rssi = best->rssi;
  state_.address = upperAddress(best->address);
  return {best->address, best->name, best->rssi};
}

void Light::connect() {
  dropLink();
  if (!client_) throw LightError("The Bluetooth radio is off after a failed reset. Restart the bridge.");
  {
    std::lock_guard<std::mutex> state(stateMutex_);
    state_.lastAttempt = wallClock();
  }
  const Found device = find();
  seq_ = 1;
  {
    std::lock_guard<std::mutex> wire(wireMutex_);
    sessionKey_.reset();
    serial_.reset();
    fragments_.clear();
  }
  try {
    const bool ok = client_->connect(device.address, true, false, true);
    scanHub.resume();  // connecting stops any scan in progress
    if (!ok) throw std::runtime_error(bleError(client_->getLastError()));

    NimBLERemoteService* service = client_->getService(proto::SERVICE_UUID);
    if (!service) throw std::runtime_error("the controller does not offer the eufy light service");
    NimBLERemoteCharacteristic* notify = service->getCharacteristic(proto::CHAR_NOTIFY);
    writeChar_ = service->getCharacteristic(proto::CHAR_WRITE);
    if (!notify || !writeChar_) throw std::runtime_error("the eufy light service is incomplete");
    if (!notify->subscribe(true, [this](NimBLERemoteCharacteristic*, uint8_t* data, size_t length,
                                        bool) { onNotify(data, length); })) {
      throw std::runtime_error("could not subscribe to the light's replies");
    }

    // The packet size is agreed just after connecting; wait for it.
    for (int i = 0; i < 100 && client_->getMTU() <= 23 && client_->isConnected(); i++) sleepMs(20);
    const uint16_t mtu = client_->getMTU();
    if (mtu < MIN_MTU) throw std::runtime_error(format("the link carries only %u-byte packets", mtu - 3));
    singleLimit_ = std::min<size_t>(proto::SINGLE_FRAME_LIMIT, mtu - 3 - proto::FRAME_OVERHEAD);

    send(0x0001, {}, 1, false);
    sleepMs(STEP_DELAY_MS);
    const proto::Bytes info = request(0x0029, {}, 1, false);
    const auto fields = info.empty() ? std::map<uint8_t, proto::Bytes>{} : proto::tlvs(info.data() + 1, info.size() - 1);
    const auto serial = fields.find(0xA4);
    if (info.empty() || info[0] != 0x00 || serial == fields.end() || serial->second.size() != 16) {
      throw LightError("The light did not report its serial number.");
    }
    {
      std::lock_guard<std::mutex> wire(wireMutex_);
      serial_.emplace();
      std::copy(serial->second.begin(), serial->second.end(), serial_->begin());
    }
    {
      std::lock_guard<std::mutex> state(stateMutex_);
      state_.serial = asciiText(serial->second);
      const auto firmware = fields.find(0xA3);
      if (firmware != fields.end() && !firmware->second.empty()) state_.firmware = asciiText(firmware->second);
      else state_.firmware.reset();
    }

    const proto::Bytes capabilities = proto::fromHex("a30120a4029600");
    for (uint16_t opcode : {0x0003, 0x0005}) {
      send(opcode, capabilities, 1, false);
      sleepMs(STEP_DELAY_MS);
    }
    const proto::Bytes reply = request(0x0022, proto::fromHex("a304e0e3ffff"), 1, true, 6000);
    size_t marker = std::string::npos;
    for (size_t i = 0; i + 1 < reply.size(); i++) {
      if (reply[i] == 0xA1 && reply[i + 1] == 0x10) {
        marker = i;
        break;
      }
    }
    if (marker == std::string::npos || reply.size() < marker + 18) {
      throw LightError("The light did not hand out a session key.");
    }
    {
      std::lock_guard<std::mutex> wire(wireMutex_);
      sessionKey_.emplace();
      std::copy(reply.begin() + marker + 2, reply.begin() + marker + 18, sessionKey_->begin());
    }
    connectedAt_ = millis();
    std::string name, serialText;
    {
      std::lock_guard<std::mutex> state(stateMutex_);
      state_.connected = true;
      state_.lastError.reset();
      name = state_.name.value_or("");
      serialText = state_.serial.value_or("");
    }
    LOGI("connected to %s (%s), %u-byte packets", name.c_str(), serialText.c_str(), mtu - 3);
  } catch (const LightError&) {
    scanHub.resume();
    dropLink();
    throw;
  } catch (const std::exception& exc) {
    scanHub.resume();
    dropLink();
    throw LightError(std::string("Bluetooth connection failed (") + exc.what() +
                     "). The eufy app may be holding the connection, or the signal is weaker than -80 dBm (see the "
                     "Bluetooth tab).");
  }
}

void Light::dropLink() {
  {
    std::lock_guard<std::mutex> state(stateMutex_);
    state_.connected = false;
  }
  {
    std::lock_guard<std::mutex> wire(wireMutex_);
    sessionKey_.reset();
  }
  writeChar_ = nullptr;
  if (!client_) return;
  if (linkUp_ || client_->isConnected()) {
    client_->disconnect();
    // The link is gone when the controller confirms, or after the
    // supervision timeout (6 s) if it has stopped answering.
    for (int i = 0; i < 400 && linkUp_; i++) sleepMs(20);
    sleepMs(100);  // NimBLE frees the client just after the callback
  }
}

void Light::onConnect(NimBLEClient*) { linkUp_ = true; }

void Light::onDisconnect(NimBLEClient*, int reason) {
  linkUp_ = false;
  bool wake = false, report = false;
  double lasted = 0;
  std::string name;
  {
    std::lock_guard<std::mutex> state(stateMutex_);
    if (state_.connected) {  // still marked connected: we did not ask for this
      report = true;
      lasted = (millis() - connectedAt_) / 1000.0;
      name = state_.name.value_or("?");
      // A link that dies at once points at a real fault; leave that to the
      // ordinary poll so the bridge does not hammer the controller.
      wake = lasted >= 10 && !state_.paused;
    }
    state_.connected = false;
  }
  {
    std::lock_guard<std::mutex> wire(wireMutex_);
    sessionKey_.reset();
    if (waitOpcode_ >= 0) {  // nobody will answer now
      waitOpcode_ = -1;
      waitFailed_ = true;
      xSemaphoreGive(waitDone_);
    }
  }
  if (report) {
    const int hci = reason >= 0x200 && reason < 0x300 ? reason - 0x200 : reason;
    LOGW("Bluetooth link to %s dropped after %.0f s (reason 0x%02x)", name.c_str(), lasted, hci);
  }
  if (wake) xSemaphoreGive(wake_);
}

bool Light::onConnParamsUpdateRequest(NimBLEClient*, const ble_gap_upd_params* params) {
  // Keep a supervision timeout of at least 4 s (see begin()).
  return params->supervision_timeout >= 400;
}

// ------------------------------------------------------------------ wire

void Light::send(uint16_t opcode, const proto::Bytes& tail, uint8_t type, bool encrypted) {
  if (!client_ || !writeChar_ || !client_->isConnected()) throw LightError("Bluetooth is not connected.");
  proto::Bytes payload = proto::envelope(userId_, static_cast<uint32_t>(time(nullptr)));
  payload.insert(payload.end(), tail.begin(), tail.end());
  if (encrypted) {
    std::array<uint8_t, 16> key, iv;
    {
      std::lock_guard<std::mutex> wire(wireMutex_);
      if (!serial_) throw LightError("Bluetooth is not connected.");
      if (sessionKey_) key = *sessionKey_;
      else std::copy(initialKey_, initialKey_ + 16, key.begin());
      iv = *serial_;
    }
    payload = proto::encrypt(key.data(), iv.data(), payload);
    opcode |= proto::FLAG_ENCRYPTED;
  }
  const uint16_t seq = seq_;
  seq_ = seq_ >= 0xFFFF ? 1 : seq_ + 1;
  for (const proto::Bytes& packet : proto::frames(seq, type, opcode, payload, singleLimit_)) {
    bool written = false;
    for (int attempt = 0; attempt < 5 && !written; attempt++) {
      if (!writeChar_ || !client_->isConnected()) break;
      written = writeChar_->writeValue(packet.data(), packet.size(), false);
      if (!written) sleepMs(20);  // out of buffers: let the radio catch up
    }
    if (!written) throw LightError("Bluetooth is not connected.");
    sleepMs(30);
  }
}

proto::Bytes Light::request(uint16_t opcode, const proto::Bytes& tail, uint8_t type, bool encrypted,
                            uint32_t timeoutMs) {
  {
    std::lock_guard<std::mutex> wire(wireMutex_);
    waitOpcode_ = opcode | proto::ACK_BIT;
    waitFailed_ = false;
    waitResult_.clear();
    xSemaphoreTake(waitDone_, 0);
  }
  struct Clear {
    Light* light;
    ~Clear() {
      std::lock_guard<std::mutex> wire(light->wireMutex_);
      light->waitOpcode_ = -1;
    }
  } clear{this};
  send(opcode, tail, type, encrypted);
  if (xSemaphoreTake(waitDone_, pdMS_TO_TICKS(timeoutMs)) != pdTRUE) {
    throw LightError(format("The light did not answer command 0x%04x.", opcode));
  }
  std::lock_guard<std::mutex> wire(wireMutex_);
  if (waitFailed_) {
    throw LightError(format("The Bluetooth link dropped before the light answered command 0x%04x.", opcode));
  }
  return std::move(waitResult_);
}

void Light::onNotify(const uint8_t* raw, size_t length) {
  // Runs on the Bluetooth task: nothing may escape from here.
  try {
    if (length < 10 || raw[0] != 0xFF || raw[1] != 0x09) return;
    const uint16_t seq = raw[4] | raw[5] << 8;
    uint16_t opcode = raw[7] << 8 | raw[8];
    proto::Bytes body(raw + 9, raw + length - 1);
    std::lock_guard<std::mutex> wire(wireMutex_);
    if (opcode & proto::FLAG_SPLIT) {
      if (body.empty()) return;
      const size_t number = body[0] >> 4, total = body[0] & 0x0F;
      if (fragments_.size() > 8) fragments_.clear();  // leftovers of replies that never completed
      auto& parts = fragments_[{seq, opcode}];
      parts[static_cast<int>(number)] = proto::Bytes(body.begin() + 1, body.end());
      if (parts.size() < total) return;
      proto::Bytes joined;
      for (const auto& part : parts) joined.insert(joined.end(), part.second.begin(), part.second.end());
      fragments_.erase({seq, opcode});
      body = std::move(joined);
      opcode &= ~proto::FLAG_SPLIT;
    }
    if (opcode & proto::FLAG_ENCRYPTED) {
      opcode &= ~proto::FLAG_ENCRYPTED;
      bool decrypted = false;
      for (int k = 0; k < 2 && !decrypted && serial_; k++) {
        const uint8_t* key = k == 0 ? (sessionKey_ ? sessionKey_->data() : nullptr) : initialKey_;
        if (!key) continue;
        try {
          body = proto::decrypt(key, serial_->data(), body);
          decrypted = true;
        } catch (const proto::ProtocolError&) {
        }
      }
      if (!decrypted) return;
    }
    if (opcode == 0x0204) {  // pushed after any change, whoever made it
      const proto::StateFields f = proto::parseState(body.data(), body.size());
      std::lock_guard<std::mutex> state(stateMutex_);
      if (f.power >= 0) state_.power = f.power != 0;
      if (f.brightness >= 0) state_.brightness = f.brightness;
      if (f.segments >= 0) state_.segments = f.segments;
      if (f.cloudId >= 0) state_.cloudId = f.cloudId;
      return;
    }
    if (waitOpcode_ >= 0 && opcode == waitOpcode_) {
      waitResult_ = std::move(body);
      waitOpcode_ = -1;
      xSemaphoreGive(waitDone_);
    }
  } catch (...) {
  }
}

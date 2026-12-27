#include <algorithm>

#include "light.h"
#include "motion.h"

Light::Light() {}

void Light::command(const std::string& label) {
  std::lock_guard<std::mutex> lock(mutex_);
  haveCommand_ = true;
  commandLabel_ = label;
}

void Light::setPower(bool on) {
  command("power");
  std::lock_guard<std::mutex> lock(mutex_);
  power_ = on;
}

void Light::setBrightness(long percent) {
  command("brightness");
  std::lock_guard<std::mutex> lock(mutex_);
  brightness_ = std::max(0L, std::min(100L, percent));
}

void Light::paint(std::vector<proto::Color> lights, const std::string& effect, long speed, long paletteLimit,
                  std::optional<int> brightness) {
  const auto count = segments();
  if (count && *count > 0) lights.resize(static_cast<size_t>(*count), proto::Color{0, 0, 0, 0, 0});
  proto::colorTail(lights, motion::streamed(effect) ? "static" : effect, speed, paletteLimit);
  bool on;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    on = power_.value_or(false);
  }
  if (!on) setPower(true);
  if (brightness) setBrightness(*brightness);
  command("paint");
  std::lock_guard<std::mutex> lock(mutex_);
  lights_ = lights;
}

void Light::raw(uint16_t opcode, const proto::Bytes&, std::optional<int> brightness) {
  bool on;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    on = power_.value_or(false);
  }
  if (!on) setPower(true);
  if (brightness) setBrightness(*brightness);
  char label[32];
  snprintf(label, sizeof(label), "preset 0x%04x", opcode);
  command(label);
  std::lock_guard<std::mutex> lock(mutex_);
  lights_.reset();
}

void Light::reconnect() {
  std::lock_guard<std::mutex> lock(mutex_);
  paused_ = false;
  connected_ = true;
  lastError_.reset();
}

void Light::disconnect() {
  std::lock_guard<std::mutex> lock(mutex_);
  connected_ = false;
  paused_ = true;
}

void Light::setTarget(std::optional<std::string> name, std::optional<std::string> address) {
  std::lock_guard<std::mutex> lock(mutex_);
  wantName_ = std::move(name);
  wantAddress_ = std::move(address);
  name_.reset();
  serial_.reset();
  firmware_.reset();
  segments_.reset();
  power_.reset();
  brightness_.reset();
  cloudId_.reset();
  address_.reset();
  lastError_.reset();
  paused_ = false;
}

void Light::scan(double seconds, JsonOut& out) {
  writeAdapters(out);
  out.field("seconds", seconds).key("devices").beginArray().endArray();
}

void Light::writeAdapters(JsonOut& out) { out.key("adapters").beginArray().endArray().key("error").null(); }

std::optional<std::string> Light::wantName() {
  std::lock_guard<std::mutex> lock(mutex_);
  return wantName_;
}

std::optional<std::string> Light::wantAddress() {
  std::lock_guard<std::mutex> lock(mutex_);
  return wantAddress_;
}

std::optional<long> Light::segments() {
  std::lock_guard<std::mutex> lock(mutex_);
  return segments_;
}

void Light::writeSnapshot(JsonOut& out, std::optional<bool> saved) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto text = [&out](const std::optional<std::string>& v) {
    if (v) out.value(*v);
    else out.null();
  };
  auto number = [&out](const auto& v) {
    if (v) out.value(*v);
    else out.null();
  };
  out.field("connected", connected_).key("power");
  number(power_);
  out.key("brightness");
  number(brightness_);
  out.key("segments");
  number(segments_);
  out.key("cloud_id");
  number(cloudId_);
  out.key("name");
  text(name_);
  out.key("serial");
  text(serial_);
  out.key("firmware");
  text(firmware_);
  out.key("rssi").null().key("last_error");
  text(lastError_);
  out.key("last_command");
  if (haveCommand_) out.beginObject().field("label", commandLabel_).field("ok", true).field("at", 0.0).endObject();
  else out.null();
  out.key("address");
  text(address_);
  out.field("paused", paused_).key("last_attempt").null().field("mock", true).key("lights");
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

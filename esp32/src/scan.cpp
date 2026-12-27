#include "scan.h"

#include <Arduino.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <tuple>

#include "log.h"

ScanHub scanHub;

namespace {
const char* const LIGHT_SERVICES[] = {"0000ff09-0000-1000-8000-00805f9b34fb", "8c850001-0302-41c5-b46e-cf057c562025"};
const size_t MAX_DEVICES = 250;  // busy places: keep memory bounded
}  // namespace

std::string upperAddress(const NimBLEAddress& address) {
  std::string text = address.toString();
  for (char& c : text) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
  return text;
}

bool looksLikeLight(const std::optional<std::string>& name, const std::vector<std::string>& services) {
  if (name && name->size() >= 3) {
    std::string prefix = name->substr(0, 3);
    for (char& c : prefix) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
    if (prefix == "T8L" || prefix == "T8C") return true;
  }
  for (const std::string& uuid : services) {
    for (const char* light : LIGHT_SERVICES) {
      if (uuid == light) return true;
    }
  }
  return false;
}

// ------------------------------------------------------------------ hub

void ScanHub::begin() {
  NimBLEScan* scan = NimBLEDevice::getScan();
  scan->setScanCallbacks(this, true);  // every advertisement, not only the first per device
  scan->setActiveScan(true);           // ask for scan responses: names are often in them
  // Mostly listening, with gaps for Wi-Fi, which shares the radio.
  scan->setInterval(100);
  scan->setWindow(80);
  scan->setMaxResults(0);  // callbacks only, so nothing piles up in memory
}

void ScanHub::startLocked() {
  if (paused_) return;
  NimBLEScan* scan = NimBLEDevice::getScan();
  if (!scan->isScanning() && !scan->start(0, false, true)) LOGW("could not start a Bluetooth scan");
}

void ScanHub::subscribe(Listener* listener) {
  {
    std::lock_guard<std::mutex> lock(listenersMutex_);
    listeners_.push_back(listener);
  }
  std::lock_guard<std::mutex> control(controlMutex_);
  startLocked();
}

void ScanHub::unsubscribe(Listener* listener) {
  {
    std::lock_guard<std::mutex> lock(listenersMutex_);
    listeners_.erase(std::remove(listeners_.begin(), listeners_.end(), listener), listeners_.end());
  }
  std::lock_guard<std::mutex> control(controlMutex_);
  bool empty;
  {
    std::lock_guard<std::mutex> lock(listenersMutex_);
    empty = listeners_.empty();
  }
  NimBLEScan* scan = NimBLEDevice::getScan();
  if (empty && scan->isScanning()) scan->stop();
}

void ScanHub::resume() {
  std::lock_guard<std::mutex> control(controlMutex_);
  paused_ = false;
  bool any;
  {
    std::lock_guard<std::mutex> lock(listenersMutex_);
    any = !listeners_.empty();
  }
  if (any) startLocked();
}

void ScanHub::pause() {
  std::lock_guard<std::mutex> control(controlMutex_);
  paused_ = true;
  NimBLEScan* scan = NimBLEDevice::getScan();
  if (scan->isScanning()) scan->stop();
}

bool ScanHub::scanning() { return NimBLEDevice::getScan()->isScanning(); }

void ScanHub::onResult(const NimBLEAdvertisedDevice* device) {
  std::lock_guard<std::mutex> lock(listenersMutex_);
  for (Listener* listener : listeners_) listener->onAdvert(device);
}

void ScanHub::onScanEnd(const NimBLEScanResults&, int) {
  // A connection attempt stops the scan; the bridge calls resume() after it.
}

// ------------------------------------------------------------------ sightings

Sightings::Sightings() : started_(millis()) {}

void Sightings::onAdvert(const NimBLEAdvertisedDevice* d) {
  const std::string address = upperAddress(d->getAddress());
  const double at = (millis() - started_) / 1000.0;
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = std::find_if(devices_.begin(), devices_.end(), [&](const Device& e) { return e.address == address; });
  if (it == devices_.end()) {
    if (devices_.size() >= MAX_DEVICES) return;
    Device fresh;
    fresh.address = address;
    fresh.firstSeen = std::round(at * 10) / 10;
    devices_.push_back(fresh);
    it = devices_.end() - 1;
  }
  it->adverts++;
  it->lastSeen = std::round(at * 10) / 10;
  if (d->haveName() && !d->getName().empty()) it->name = d->getName();
  const int rssi = d->getRSSI();
  if (rssi > -127 && rssi < 127) {
    it->rssi = rssi;
    if (!it->rssiBest || rssi > *it->rssiBest) it->rssiBest = rssi;
  }
  for (uint8_t i = 0; i < d->getServiceUUIDCount(); i++) {
    NimBLEUUID uuid = d->getServiceUUID(i);
    const std::string text = uuid.to128().toString();
    if (std::find(it->services.begin(), it->services.end(), text) == it->services.end()) it->services.push_back(text);
  }
  for (uint8_t i = 0; i < d->getManufacturerDataCount(); i++) {
    const std::string data = d->getManufacturerData(i);
    if (data.size() < 2) continue;
    char company[8];
    snprintf(company, sizeof(company), "0x%04x", static_cast<uint8_t>(data[0]) | static_cast<uint8_t>(data[1]) << 8);
    std::string hex;
    for (size_t k = 2; k < data.size(); k++) {
      char byte[3];
      snprintf(byte, sizeof(byte), "%02x", static_cast<uint8_t>(data[k]));
      hex += byte;
    }
    auto m = std::find_if(it->manufacturers.begin(), it->manufacturers.end(),
                          [&](const std::pair<std::string, std::string>& e) { return e.first == company; });
    if (m == it->manufacturers.end()) it->manufacturers.emplace_back(company, hex);
    else m->second = hex;
  }
}

void Sightings::writeRows(JsonOut& out, const std::optional<std::string>& wantName,
                          const std::optional<std::string>& wantAddress, const std::optional<std::string>& connected,
                          const std::optional<std::string>& connectedName, std::optional<int> connectedRssi) {
  std::lock_guard<std::mutex> lock(mutex_);
  std::string wantUpper = wantAddress.value_or("");
  for (char& c : wantUpper) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
  struct Row {
    const Device* device;
    bool light, target, connected;
  };
  std::vector<Row> rows;
  bool connectedListed = false;
  for (const Device& d : devices_) {
    Row row{&d, looksLikeLight(d.name, d.services),
            (wantName && !wantName->empty() && d.name == wantName) || (!wantUpper.empty() && d.address == wantUpper),
            connected && d.address == *connected};
    connectedListed |= row.connected;
    rows.push_back(row);
  }
  std::stable_sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
    auto key = [](const Row& r) {
      return std::make_tuple(!r.target, !r.light, !r.device->name.has_value(), -r.device->rssiBest.value_or(-999));
    };
    return key(a) < key(b);
  });
  auto optionalInt = [&out](const std::optional<int>& v) {
    if (v) out.value(*v);
    else out.null();
  };
  out.beginArray();
  if (connected && !connectedListed) {
    // A connected controller stops advertising, so add it by hand.
    out.beginObject().field("address", *connected).key("name");
    if (connectedName) out.value(*connectedName);
    else out.null();
    out.key("rssi").null().key("rssi_best");
    optionalInt(connectedRssi);
    out.field("adverts", 0).key("first_seen").null().key("last_seen").null();
    out.key("services").beginArray().endArray().key("manufacturers").beginObject().endObject();
    out.field("light", true).field("target", true).field("connected", true).endObject();
  }
  for (const Row& r : rows) {
    const Device& d = *r.device;
    out.beginObject().field("address", d.address).key("name");
    if (d.name) out.value(*d.name);
    else out.null();
    out.key("rssi");
    optionalInt(d.rssi);
    out.key("rssi_best");
    optionalInt(d.rssiBest);
    out.field("adverts", d.adverts).field("first_seen", d.firstSeen).field("last_seen", d.lastSeen);
    out.key("services").beginArray();
    for (const std::string& s : d.services) out.value(s);
    out.endArray().key("manufacturers").beginObject();
    for (const auto& m : d.manufacturers) out.field(m.first.c_str(), m.second);
    out.endObject();
    out.field("light", r.light).field("target", r.target).field("connected", r.connected).endObject();
  }
  out.endArray();
}

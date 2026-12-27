// What the Bluetooth radio can hear. One scan is shared by everything that
// wants to listen (the bridge looking for its controller, a scan from the
// Bluetooth tab), like ScanHub in s4bridge/scan.py.
#pragma once

#include <NimBLEDevice.h>

#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "json_out.h"

class ScanHub : public NimBLEScanCallbacks {
 public:
  class Listener {
   public:
    virtual ~Listener() = default;
    // Runs on the Bluetooth task: keep it short and do not block.
    virtual void onAdvert(const NimBLEAdvertisedDevice* device) = 0;
  };

  void begin();  // after NimBLEDevice::init
  void subscribe(Listener* listener);
  void unsubscribe(Listener* listener);
  // Scan again if anyone is still listening; a connection attempt stops it.
  void resume();
  // Stop scanning and hold off until resume(), for resetting the radio.
  void pause();
  bool scanning();

 private:
  void onResult(const NimBLEAdvertisedDevice* device) override;
  void onScanEnd(const NimBLEScanResults& results, int reason) override;
  void startLocked();

  std::mutex listenersMutex_;
  std::vector<Listener*> listeners_;
  std::mutex controlMutex_;  // start and stop
  bool paused_ = false;
};

extern ScanHub scanHub;

// Every advertisement heard during one scan, merged per device (scan.Sightings).
class Sightings : public ScanHub::Listener {
 public:
  Sightings();
  void onAdvert(const NimBLEAdvertisedDevice* device) override;
  // Writes the device list sorted as the page expects. `connected` is the
  // address of the controller the bridge is connected to, which no longer
  // advertises, so it is added by hand when missing.
  void writeRows(JsonOut& out, const std::optional<std::string>& wantName, const std::optional<std::string>& wantAddress,
                 const std::optional<std::string>& connected, const std::optional<std::string>& connectedName,
                 std::optional<int> connectedRssi);

 private:
  struct Device {
    std::string address;
    std::optional<std::string> name;
    std::optional<int> rssi, rssiBest;
    long adverts = 0;
    double firstSeen = 0, lastSeen = 0;
    std::vector<std::string> services;
    std::vector<std::pair<std::string, std::string>> manufacturers;
  };
  std::mutex mutex_;
  std::vector<Device> devices_;
  unsigned long started_;
};

bool looksLikeLight(const std::optional<std::string>& name, const std::vector<std::string>& services);
std::string upperAddress(const NimBLEAddress& address);

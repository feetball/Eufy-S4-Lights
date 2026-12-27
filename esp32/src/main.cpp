// s4bridge on an ESP32-S3: the same web page and API as the Python bridge,
// with the board's own Bluetooth radio talking to the light controller.
#include <Arduino.h>
#include <ArduinoOTA.h>
#include <ESPmDNS.h>
#include <LittleFS.h>
#include <NimBLEDevice.h>
#include <WiFi.h>
#include <WiFiManager.h>
#include <esp_sntp.h>

#include <optional>
#include <string>

#include "civil.h"
#include "config.h"
#include "light.h"
#include "log.h"
#include "protocol.h"
#include "scan.h"
#include "schedule.h"
#include "server.h"
#include "store.h"
#include "web_assets.h"

namespace {

const char* const DATA_FILE = "/littlefs/data.json";
const int BOOT_BUTTON = 0;  // hold at power-up to open the Wi-Fi setup page again
const uint32_t PORTAL_SECONDS = 600;

Store* store = nullptr;
Light* light = nullptr;
schedule::Runner* runner = nullptr;
WiFiManager wifiManager;
bool networkStarted = false;
uint32_t lastWifiTry = 0;

std::optional<std::string> setting(const char* text) {
  if (!text || !*text) return std::nullopt;
  return std::string(text);
}

std::string userId() {
  const std::string id = S4_USER_ID;
  bool ascii = id.size() == 40;
  for (char c : id) ascii = ascii && static_cast<unsigned char>(c) >= 0x20 && static_cast<unsigned char>(c) < 0x7F;
  if (ascii) return id;
  LOGE("S4_USER_ID must be 40 ASCII characters; using the default");
  return proto::ZERO_USER_ID;
}

void runSchedules(void*) {
  // Schedules need the right time: wait for the network clock.
  while (time(nullptr) < 1700000000) vTaskDelay(pdMS_TO_TICKS(1000));
  runner->begin(civil::now());
  LOGI("schedules running (local time %s)", civil::iso(civil::now(), true).c_str());
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(schedule::TICK_SECONDS * 1000));
    try {
      runner->tick(civil::now());
    } catch (const std::exception& exc) {
      LOGE("schedule tick failed: %s", exc.what());
    }
  }
}

void startNetworkServices() {
  networkStarted = true;
  LOGI("Wi-Fi connected: http://%s:%u/ (signal %d dBm)", WiFi.localIP().toString().c_str(), S4_PORT, WiFi.RSSI());
  if (MDNS.begin(S4_HOSTNAME)) {
    MDNS.addService("http", "tcp", S4_PORT);
    LOGI("also at http://%s.local:%u/", S4_HOSTNAME, S4_PORT);
  }
  if (*S4_OTA_PASSWORD) {
    // Firmware updates over Wi-Fi, only with a password: without one anyone
    // on the network could replace the firmware.
    ArduinoOTA.setHostname(S4_HOSTNAME);
    ArduinoOTA.setPassword(S4_OTA_PASSWORD);
    ArduinoOTA.setMdnsEnabled(false);  // MDNS is already running
    ArduinoOTA.onStart([] { LOGI("firmware update starting"); });
    ArduinoOTA.onEnd([] { LOGI("firmware update received; restarting"); });
    ArduinoOTA.onError([](ota_error_t error) { LOGW("firmware update failed (error %d)", error); });
    ArduinoOTA.begin();
    MDNS.enableArduino(3232, true);
  }
}

void startWifi() {
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(S4_HOSTNAME);
  WiFi.setAutoReconnect(true);
  // Modem sleep must stay on: Wi-Fi and Bluetooth share one radio and the
  // chip requires it when both are running.
  WiFi.setSleep(true);

  pinMode(BOOT_BUTTON, INPUT_PULLUP);
  const bool askAgain = digitalRead(BOOT_BUTTON) == LOW;
  wifiManager.setHostname(S4_HOSTNAME);
  wifiManager.setConfigPortalBlocking(false);
  wifiManager.setConnectTimeout(30);
  wifiManager.setTitle("eufy S4 bridge");
  if (!wifiManager.getWiFiIsSaved() || askAgain) {
    // A setup network: join it from a phone and pick the home Wi-Fi. The
    // bridge keeps working meanwhile.
    LOGI("Wi-Fi setup: join the network \"%s\" and open http://192.168.4.1/", S4_SETUP_AP);
    wifiManager.startConfigPortal(S4_SETUP_AP);
  } else {
    WiFi.begin();
  }
  lastWifiTry = millis();
}

void onTimeSet(struct timeval*) {
  static bool first = true;
  if (first) LOGI("clock set from the network");
  first = false;
}

}  // namespace

void setup() {
  Serial.begin(115200);
  delay(200);
  LOGI("s4bridge %s for ESP32-S3 starting", assets::packageVersion());

  if (!LittleFS.begin(true)) LOGE("could not mount the data partition; scenes will not be kept");
  store = new Store(DATA_FILE);
  std::string why;
  if (!store->load(&why)) LOGI("no saved data (%s); starting empty", why.c_str());
  else LOGI("loaded %u scenes and %u schedules", static_cast<unsigned>(store->scenes.size()),
            static_cast<unsigned>(store->schedules.size()));

  // Local time: the saved time zone, else the one built in.
  sntp_set_time_sync_notification_cb(onTimeSet);
  server::applyTimezone(store->settings.timezone);

  NimBLEDevice::init(S4_HOSTNAME);
  NimBLEDevice::setPower(S4_TX_POWER);
  scanHub.begin();
  light = new Light(setting(S4_NAME), setting(S4_ADDRESS), userId());
  if (store->settings.target) light->setTarget(store->settings.target->name, store->settings.target->address);

  runner = new schedule::Runner(
      *store,
      [](const std::string& sceneId, std::optional<int> brightness) {
        server::applyScene(*light, *store, sceneId, brightness);
      },
      [] { light->setPower(false); });

  startWifi();
  const char* rules = getenv("TZ");
  configTzTime(rules ? rules : S4_TZ, "pool.ntp.org", "time.google.com", "time.cloudflare.com");

  light->begin();
  xTaskCreatePinnedToCore(runSchedules, "schedules", 10240, nullptr, 2, nullptr, 1);
  server::start(*light, *store, *runner, S4_PORT);
}

void loop() {
  if (wifiManager.getConfigPortalActive()) {
    wifiManager.process();
    // Close the setup network after a while; it opens again on a restart
    // with the BOOT button held.
    if (WiFi.status() != WL_CONNECTED && millis() > PORTAL_SECONDS * 1000UL && wifiManager.getWiFiIsSaved()) {
      wifiManager.stopConfigPortal();
      WiFi.mode(WIFI_STA);
      WiFi.begin();
    }
  }
  if (WiFi.status() == WL_CONNECTED) {
    if (!networkStarted) startNetworkServices();
    if (*S4_OTA_PASSWORD) ArduinoOTA.handle();
  } else if (!wifiManager.getConfigPortalActive() && millis() - lastWifiTry > 30000) {
    // Router restarted or out of reach: keep trying.
    lastWifiTry = millis();
    WiFi.reconnect();
  }
  delay(20);
}

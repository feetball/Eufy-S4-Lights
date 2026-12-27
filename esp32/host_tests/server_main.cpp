// Drives the firmware's request handling (src/server.cpp) on this computer,
// with a stand-in web server and light (fake/). Reads one request per line,
// {"method": "PUT", "path": "/api/scenes/x", "body": "<raw text>" or null},
// and prints one reply per line, {"status": 200, "type": "...", "body": "..."}.
// Used by server_parity.py.
#include <ArduinoJson.h>
#include <esp_http_server.h>

#include <cstdio>
#include <iostream>
#include <string>

#include "json_out.h"
#include "light.h"
#include "schedule.h"
#include "server.h"
#include "store.h"

int main(int argc, char** argv) {
  if (argc < 2) {
    fprintf(stderr, "usage: server DATA_FILE\n");
    return 2;
  }
  Store store(argv[1]);
  store.load();
  Light light;
  schedule::Runner runner(
      store,
      [&](const std::string& id, std::optional<int> brightness) { server::applyScene(light, store, id, brightness); },
      [&] { light.setPower(false); });
  server::start(light, store, runner, 8734);

  const std::map<std::string, int> methods = {
      {"GET", HTTP_GET}, {"POST", HTTP_POST}, {"PUT", HTTP_PUT}, {"DELETE", HTTP_DELETE}};
  int fd = 50;
  std::string line;
  while (std::getline(std::cin, line)) {
    JsonDocument command;
    deserializeJson(command, line);
    fakehttpd::open(fd);
    httpd_req_t req;
    req.method = methods.at(command["method"].as<std::string>());
    snprintf(req.uri, sizeof(req.uri), "%s", command["path"].as<const char*>());
    if (!command["body"].isNull()) req.in = command["body"].as<std::string>();
    req.content_len = req.in.size();
    req.fd = fd;
    fakehttpd::serve(&req);

    int status;
    std::string type, body;
    if (req.done) {
      status = std::stoi(req.status);
      type = req.type;
      body = req.out;
    } else {
      const std::string raw = fakehttpd::waitReply(fd);
      if (raw.empty()) {
        status = 0;
      } else {
        status = std::stoi(raw.substr(9, 3));
        const size_t t = raw.find("Content-Type: ") + 14;
        type = raw.substr(t, raw.find("\r\n", t) - t);
        body = raw.substr(raw.find("\r\n\r\n") + 4);
      }
    }
    std::string out;
    JsonOut(out).beginObject().field("status", status).field("type", type).field("body", body).endObject();
    std::cout << out << std::endl;
    fd = fd >= 59 ? 50 : fd + 1;
  }
  return 0;
}

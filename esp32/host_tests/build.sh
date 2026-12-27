#!/bin/sh
# Builds the firmware's portable parts for this computer, for parity.py.
# Needs g++, OpenSSL's libcrypto, and PlatformIO's copy of ArduinoJson
# (run `pio pkg install` in esp32/ once).
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
ESP=$(dirname "$HERE")
OUT=${1:-$ESP/.pio/host/parity}
JSON=$ESP/.pio/libdeps/esp32-s3/ArduinoJson/src
if [ ! -d "$JSON" ]; then
  echo "ArduinoJson not found: run 'pio pkg install' in $ESP first" >&2
  exit 1
fi
python3 "$ESP/embed_assets.py"
mkdir -p "$(dirname "$OUT")"
g++ -std=c++17 -O2 -Wall -Wextra -Wno-unused-parameter -I "$ESP/src" -I "$JSON" \
  "$HERE/parity_main.cpp" "$HERE/host_support.cpp" \
  "$ESP/src/protocol.cpp" "$ESP/src/wled.cpp" "$ESP/src/motion.cpp" "$ESP/src/sun.cpp" "$ESP/src/schedule.cpp" \
  "$ESP/src/store.cpp" "$ESP/src/clean.cpp" "$ESP/src/web_assets.cpp" \
  -l:libcrypto.so.3 -o "$OUT"

# The request handling (server.cpp) with a stand-in web server and light. The
# copy lets fake/light.h stand in for the real one, which needs Bluetooth.
SERVER_OUT=${2:-$ESP/.pio/host/server}
COPY=$(dirname "$SERVER_OUT")/server-src
mkdir -p "$COPY"
cp "$ESP/src/server.cpp" "$ESP/src/server.h" "$COPY/"
g++ -std=c++17 -O1 -Wall -Wextra -Wno-unused-parameter -pthread \
  -I "$COPY" -I "$HERE/fake" -I "$ESP/src" -I "$JSON" \
  "$HERE/server_main.cpp" "$COPY/server.cpp" "$HERE/fake/fake_httpd.cpp" "$HERE/fake/fake_light.cpp" \
  "$HERE/host_support.cpp" "$ESP/src/protocol.cpp" "$ESP/src/wled.cpp" "$ESP/src/motion.cpp" "$ESP/src/sun.cpp" \
  "$ESP/src/schedule.cpp" "$ESP/src/store.cpp" "$ESP/src/clean.cpp" "$ESP/src/web_assets.cpp" \
  -l:libcrypto.so.3 -o "$SERVER_OUT"

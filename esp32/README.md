# s4bridge on an ESP32-S3

The same bridge as the Python program in `../s4bridge`, running on an
ESP32-S3 board instead of a Raspberry Pi or other computer. The board uses its
own Bluetooth radio to talk to the light controller and serves the same web
page and JSON API on your Wi-Fi, at `http://s4bridge-esp32.local:8734/`.

The Python bridge is unchanged and still the reference. Both serve the same
page: the build copies `s4bridge/web/index.html` and the preset library in, so
a change there reaches both.

**Status: not yet tried on hardware.** The firmware builds. The parts that
don't need the radio (frames, encryption, effects, sunset times, schedules,
request checking, the data file, and every API route) were compared with the
Python bridge on a computer and give the same answers (see Tests below).
Bluetooth and Wi-Fi on a real board have not been tested yet. If the board
can't connect to the controller, the log (see below) shows why.

## What you need

- An ESP32-S3 board with 8 MB of flash or more, for example the Espressif
  ESP32-S3-DevKitC-1 (N8 or N16), and a USB cable. Power it from any USB
  charger near the controller box; aim for a Bluetooth signal of -80 dBm or
  better (the Bluetooth tab shows it).
- [PlatformIO](https://platformio.org/install/cli) (the command line, or the
  VS Code extension).

## Set it up

1. Edit the "Your settings" block in `platformio.ini`:
   - `S4_NAME`: the controller's Bluetooth name, e.g. `T8L04_E318`. Leave it
     empty to use the strongest T8L light in range. You can change it later on
     the Bluetooth tab.
   - `S4_TZ`: your time zone, as a POSIX TZ rule (the comment there has
     examples). You can change it later on the Settings tab.
   - `S4_HOSTNAME`: the network name, if you want something else.
2. Plug the board in and flash it:
   ```
   cd esp32
   pio run -t upload
   pio device monitor
   ```
   On boards with two USB sockets, use the one marked USB (the native port)
   for the log. Flashing works through either.
3. On first start the board opens a Wi-Fi network called `s4bridge-setup`.
   Join it from a phone, open `http://192.168.4.1/` if the page doesn't
   appear by itself, and pick your Wi-Fi. The bridge keeps working while
   this page is open.
4. Open `http://s4bridge-esp32.local:8734/`. If `.local` names don't work on
   your network, the log shows the board's IP address, and so does your
   router.

To move the bridge to a different Wi-Fi network later, hold the BOOT button
while plugging it in. The setup network opens again.

## Updates over Wi-Fi

Updates over Wi-Fi are off unless you set a password. The password is read
from the `S4_OTA_PASSWORD` environment variable when you build, so it never
goes into `platformio.ini`:

```
export S4_OTA_PASSWORD='something long'
pio run -t upload                      # once over USB, to install a firmware that has the password
pio run -e esp32-s3-ota -t upload      # from then on, over Wi-Fi
```

## Moving scenes and schedules over from the Pi

Both bridges keep scenes, schedules and settings in the same `data.json`
layout. On the Pi it is `~/.s4bridge/data.json`; under Docker it is
`data/data.json`. To load it into the board:

```
curl -X PUT --data-binary @data.json http://s4bridge-esp32.local:8734/api/backup
```

This replaces everything on the board, including the controller picked on
the Bluetooth tab. To copy the board's data back to a Pi:

```
curl -o data.json http://s4bridge-esp32.local:8734/api/backup
```

## How it differs from the Python bridge

- **Time zone.** A computer uses its system time zone. The board has no time
  zone database, so it takes a POSIX TZ rule (Settings tab, or `S4_TZ`). It
  sets its clock from the internet (NTP) and starts running schedules once
  the clock is set.
- **Extra endpoints:** `GET /api/log` (the last 120 log lines, as text) and
  `GET`/`PUT /api/backup` (above). `GET /api/state` also reports
  `"platform": "esp32"`.
- **Reset Bluetooth adapter** restarts the chip's Bluetooth. **Forget device**
  deletes the board's pairing record for the controller, if it has one. The
  S4 doesn't pair, so there is usually nothing to delete.
- **Sunset schedules on dates after a daylight-saving change** use that
  date's own UTC offset. The Python bridge uses today's offset, so it is an
  hour off for those dates until the change has happened.
- **Requests that aren't JSON objects** are refused with 400. The Python
  bridge answers some of them with 500.
- **A settings change with one bad value** is refused as a whole. The Python
  bridge refuses it too, but keeps the values it read before the bad one
  until it restarts.
- No simulated light (`--mock`) and no `--scan` command line. Use the
  Bluetooth tab to scan.

## Things to know

- **No password**, as with the Python bridge: anyone on your network can use
  the page. Don't expose port 8734 to the internet.
- **Request headers are limited to 1 KB** by the ESP32's web server. If a
  browser sends many cookies to the board's address, the board answers 431.
  Opening the page by IP address avoids that.
- **Memory.** Scenes and schedules are kept in memory. The board refuses new
  ones when free memory gets low. By estimate that is around a hundred
  scenes that each colour all 144 lights; it hasn't been measured.
- The controller hangs up about 46 s after each connection. As on the Pi,
  the bridge reconnects straight away.

## How the code is laid out

| File | What it does | Python counterpart |
| --- | --- | --- |
| `src/protocol.*` | frames, encryption, colour and status messages | `protocol.py` |
| `src/light.*` | finding, connecting, handshake, commands, reconnects (NimBLE) | `light.py` (`BleLight`) |
| `src/scan.*` | the shared Bluetooth scan and the Bluetooth tab's device list | `scan.py` |
| `src/wled.*`, `src/pyrandom.h` | WLED-style effects, with Python's random numbers | `wled.py` |
| `src/motion.*` | Bloom, the motion the bridge sends step by step | `motion.py` |
| `src/sun.*`, `src/civil.h` | sunrise and sunset (astral's method), dates | `astral` |
| `src/schedule.*` | schedule timing and the schedule runner | `scheduler.py` |
| `src/store.*` | `data.json` | `store.py` |
| `src/clean.*` | request checking with Python's conversion rules | `server.py` (`clean_*`) |
| `src/server.*` | the API, on the ESP-IDF web server | `server.py` |
| `src/main.cpp` | startup, Wi-Fi, clock, mDNS, updates over Wi-Fi | `__main__.py` |
| `embed_assets.py` | copies the page and presets into the build | |

Commands that wait on the light (finding the controller can take 45 s) run on
worker tasks and answer when they finish. Meanwhile, the page's state polling
gets answered straight away.

## Tests

These run on a computer, against the Python bridge, using the venv that has
its requirements:

```
python esp32/host_tests/parity.py          # protocol, effects, sun, schedules, checking, data file
python esp32/host_tests/server_parity.py   # every API route, on a stand-in light
```

`parity.py` builds the portable C++ with g++ and feeds it and the Python
modules the same generated cases (about 12,000). `server_parity.py` builds the
real `src/server.cpp` against a stand-in web server and a light that behaves
like `MockLight`. It sends the same ~1,500 random requests, valid and not, to
it and to the Python bridge, and compares the answers and the data files.
Both need g++, OpenSSL's libcrypto, and `pio pkg install` run once in
`esp32/`.

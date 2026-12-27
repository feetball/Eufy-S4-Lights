# s4bridge

Local control of **eufy Permanent Outdoor Lights S4** (T8L04), light by light,
from a web page on your own network. No eufy account and no cloud.

A small Python program (the bridge) sits near the light controller, talks to
it over Bluetooth, and serves a web UI that any phone or computer on your
Wi-Fi can open.

- Paint each light its own colour, including the warm and cool white LEDs
- Gradients, repeating patterns, and the controller's built-in motion effects
- Save scenes, export them to a file, import other people's
- Schedules by clock time, sunset or sunrise, weekday and yearly date window
- A library of 78 preset animations captured from the older E22 lights

Unofficial. Not affiliated with or endorsed by Anker or eufy.

## What you need

- A computer with Bluetooth that stays within range of the controller box:
  a Raspberry Pi, a mini PC, or a laptop for trying it out. The controller's
  Bluetooth is weak; aim for a signal of -80 dBm or better (shown under
  Settings).
- Python 3.10 or newer.

Or, instead of a computer: an **ESP32-S3 board** (about the size of a
matchbox, powered from any USB charger) running the same bridge as firmware.
It serves the same page and API. See [esp32/README.md](esp32/README.md).
It has not been tried on real hardware yet.

## Run it

```
pip install -r requirements.txt
python -m s4bridge --name T8L04_XXXX
```

Then open `http://<that computer's address>:8734`.

`--name` is the Bluetooth name of your controller (any BLE scanner app shows
it). Leave it out and the bridge uses the strongest `T8L…` light it can hear.

To look at the UI with no lights at all: `python -m s4bridge --mock`.

### Run it in Docker (Linux hosts)

The container has no Bluetooth stack of its own. It uses the host's BlueZ
service through the system D-Bus socket, so this works on a Linux host with
a working Bluetooth adapter (a Raspberry Pi is ideal). It does not work with
Docker Desktop on macOS or Windows, which cannot pass Bluetooth through; use
`S4_MOCK=1` there to look at the UI.

```
git clone https://github.com/feetball/Eufy-S4-Lights.git
cd Eufy-S4-Lights
# edit docker-compose.yml: set S4_NAME and TZ
docker compose up -d --build
docker compose logs -f
```

Or without compose:

```
docker build -t s4bridge .
docker run -d --name s4bridge --restart unless-stopped --network host \
  -v /run/dbus:/run/dbus:ro -v "$PWD/data:/data" \
  -e S4_NAME=T8L04_XXXX -e TZ=America/Chicago s4bridge
```

Check on the host first that Bluetooth is up: `bluetoothctl show` should say
`Powered: yes`. If the log reports that D-Bus access is not permitted, the
host's AppArmor profile is blocking it; uncomment the `security_opt` lines
in `docker-compose.yml`.

Settings by environment variable: `S4_NAME`, `S4_ADDRESS`, `S4_PORT`,
`S4_HOST`, `S4_DATA`, `S4_USER_ID`, `S4_MOCK=1`, and `TZ` for schedule times.

Scenes, schedules and settings are kept in `~/.s4bridge/data.json`
(change with `--data`).

### Things to know

- **One Bluetooth connection at a time.** While the bridge is running, the
  eufy app reaches the lights over Wi-Fi only. If the bridge cannot connect,
  close the eufy app or switch the phone's Bluetooth off.
- **No password.** Anyone on your network can open the page and change the
  lights. Keep it on a network you trust; do not expose port 8734 to the
  internet. Use `--host 127.0.0.1` to limit it to the bridge machine.
- **Anyone in Bluetooth range can control these lights**, with or without
  this program: the controller accepts an all-zero user id. That is how the
  bridge works without an account.
- **Up to 50 colours at once.** The colour command carries a palette with a
  one-byte length. Layouts with more distinct colours have their closest
  colours merged. If your lights reject busy layouts, lower the number under
  Settings and please report what limit worked.
- **Presets are untested on the S4.** They were captured from an E22. The
  controller says whether it accepted each one, and the page shows that.
- **Schedules run on the bridge**, so it has to be running at the time.
  Sunset and sunrise need your latitude and longitude under Settings.

### Run at boot (Linux, systemd)

```
# /etc/systemd/system/s4bridge.service
[Unit]
Description=eufy S4 lights bridge
After=bluetooth.target network-online.target

[Service]
User=pi
WorkingDirectory=/home/pi/s4bridge
ExecStart=/usr/bin/python3 -m s4bridge --name T8L04_XXXX
Restart=on-failure

[Install]
WantedBy=multi-user.target
```

## What was confirmed on a real S4

Hardware: T8L04, firmware `v3.0.7.9`, 144 lights, controller reports its
platform as `ESP32`.

| Thing | Result |
| --- | --- |
| Advertises as `T8L04_xxxx`, service `0xff09` | seen |
| GATT service `8c850001-…`, write `…0002`, notify `…0003` (same as E10/E22) | confirmed |
| Handshake `0x0001`, `0x0029`, `0x0003`, `0x0005`, `0x0022` with all-zero user id | confirmed |
| AES-128-CBC, key from `0x0022` reply, IV = serial number | confirmed |
| Status query `0x0200` → `0x0A00` | confirmed; segment count in `a3`, blockout mask `a7` is 18 bytes (144 bits) |
| `0x0206` per-light colour, 5-byte colours (R, G, B, warm, cool) | confirmed with two colours |
| Split frames (opcode `0x8000`, 129-byte slices) for a 144-light map | confirmed |
| More than two palette colours, motion effects 20000–20005, `0x020D` presets | not yet tested on the S4 |

The S4's status reply also carries fields the E22 notes do not describe
(`a8`, `aa`, `ab`, `ac`, `ae`); their meaning is unknown.

## Probing a different light

`tools/s4_probe.py` is the read-only script used to work the S4 out: it scans,
dumps the Bluetooth services, runs the handshake and prints the decoded
status. If you have another T8L light, run it and open an issue with the log
(remove your serial number first).

## API

Everything the page does is plain JSON over HTTP, so scripts and home
automation can use it too:

```
GET  /api/state
POST /api/power            {"on": true}
POST /api/brightness       {"value": 60}
POST /api/paint            {"lights": [[r,g,b,warm,cool], …], "effect": "static", "speed": 5}
GET  /api/scenes           POST /api/scenes        POST /api/scenes/<id>/apply
GET  /api/presets          POST /api/presets/apply {"name": "Holiday:Halloween"}
GET  /api/wled             POST /api/wled/render   {"effect": "rainbow", "colors": […], "palette": "party", "size": 50, "seed": 1}
GET  /api/schedules        POST /api/schedules
```

`lights[0]` is the light nearest the controller. Effects: `static`, `chase`,
`chase_reverse`, `swap`, `fade`, `flash`, `breathe`, `bloom`.

`bloom` is not one of the controller's motions. Every other run of colour,
starting with the first, opens from its middle until the runs meet, then
closes again. The bridge sends each step as a still layout (about 7 a second
at speed 8), so it only moves while the bridge is connected. It holds still
during the reconnect after each of the controller's 46-second hang-ups. It has
not been tried on a real S4 yet; how fast the controller accepts steps, and
whether it writes each one to its flash memory, are unknown.

`/api/wled` lists effects named after WLED's, and `/api/wled/render` lays one
out for this strip and returns `{"lights", "effect", "speed"}` to pass to
`/api/paint`. WLED redraws every LED many times a second; the S4 takes one
layout of at most 50 colours and animates it itself, so each effect is a
layout plus the closest built-in motion (see `s4bridge/wled.py`). Effects with
no fixed pattern, such as fire and fireworks, are left out.

## Tests

```
pip install pytest
python -m pytest tests
```

The tests include a frame and a status reply recorded from a real S4.

The ESP32 firmware has its own checks, which compare it with this Python
code. See [esp32/README.md](esp32/README.md#tests).

## Credits and licence

The protocol was reverse-engineered by the authors of
[eufy-local-ha](https://github.com/SudoSaturn/eufy-local-ha) and documented
further for the E22 in [glikely's fork](https://github.com/glikely/eufy-local-ha).
This project builds on their notes and ships their captured preset frames
(`s4bridge/presets_e22.json`). GPL-3.0, like the work it derives from.

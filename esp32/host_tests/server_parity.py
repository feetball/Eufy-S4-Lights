"""Check that the ESP32 firmware answers the web page as the Python bridge does.

Builds the firmware's request handling for this computer (build.sh: the real
src/server.cpp with a stand-in web server and a light that behaves like
MockLight), then sends the same stream of requests, valid and not, to it and
to the Python bridge (aiohttp, MockLight) and compares the replies:

    python esp32/host_tests/server_parity.py

Ignored on purpose: what only the firmware has ("platform", "timezone"), the
Bluetooth adapter details (different hardware), command timestamps, and the
answers to bodies that are not JSON objects: the firmware must refuse them
(400); the Python bridge mostly does, but fails with 500 on POST /api/scenes
and takes a list as "no changes" on PUT /api/settings. A missing scene or
schedule is 404 on both; aiohttp words it as plain text.

Python's put_settings changes the settings before checking them, so a
rejected request can leave half of it applied; the firmware does not. After
each rejected settings request the driver resends the last good settings, so
that difference does not spread into later comparisons.
"""
from __future__ import annotations

import asyncio
import json
import os
import random
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, ROOT)
os.environ["TZ"] = "UTC"
time.tzset()

from aiohttp.test_utils import TestClient, TestServer  # noqa: E402

from s4bridge import protocol as p  # noqa: E402
from s4bridge import motion, server, wled  # noqa: E402
from s4bridge.light import MockLight  # noqa: E402
from s4bridge.store import Store  # noqa: E402

BINARY = os.path.join(ROOT, "esp32", ".pio", "host", "server")
rng = random.Random(20261214)
PRESETS = sorted(server.PRESETS)
PALETTES = [pal["id"] for pal in wled.catalog()["palettes"]]
EFFECTS = [e["id"] for e in wled.catalog()["effects"]]
WEIRD = [None, "", "7", " 12 ", "x", 3.9, -2, True, False, [], {}, "1_0", 1e3]


class Cpp:
    def __init__(self, data: str) -> None:
        self.proc = subprocess.Popen([BINARY, data], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     text=True, env={**os.environ, "TZ": "UTC"})

    def request(self, method: str, path: str, body: str | None) -> tuple[int, str]:
        self.proc.stdin.write(json.dumps({"method": method, "path": path, "body": body}) + "\n")
        self.proc.stdin.flush()
        reply = json.loads(self.proc.stdout.readline())
        return reply["status"], reply["body"]

    def close(self) -> None:
        self.proc.stdin.close()
        self.proc.wait(10)


def color():
    return [rng.randrange(256) for _ in range(5)]


def scene_body():
    body = {"name": rng.choice(["Evening", "  Porch  ", "x" * 70, "Grüße", "", None, 5])}
    if rng.random() < 0.3:
        body["brightness"] = rng.choice(WEIRD + [50, 101])
    if rng.random() < 0.2:
        body.update(kind="preset", preset=rng.choice(PRESETS + ["nope"]))
    else:
        if rng.random() < 0.7:
            body["effect"] = rng.choice(list(motion.MOTIONS) + ["bogus"])
        if rng.random() < 0.5:
            body["speed"] = rng.choice([1, 5, 10, 11, "3", "x"])
        body["lights"] = rng.choice([[color() for _ in range(rng.randrange(1, 6))]] * 4 + [[], "x", [[1, 2, 3]]])
    return body


def time_spec(required: bool):
    kind = rng.choice(["clock", "clock", "sunset", "sunrise"] + ([] if required else [None]))
    if kind is None:
        return None
    good = rng.random() < 0.9
    if kind == "clock":
        return {"type": "clock", "time": f"{rng.randrange(24):02d}:{rng.randrange(60):02d}" if good else rng.choice(["25:00", "x"])}
    return {"type": kind, "offset": rng.choice([0, -30, 45, 900]) if good else "x"}


def schedule_body():
    body = {"name": rng.choice(["Nightly", "Porch", "Grüße", "", None]), "scene_id": rng.choice(["@scene"] * 6 + ["missing"]),
            "start": time_spec(True)}
    if rng.random() < 0.5:
        body["end"] = time_spec(False)
    if rng.random() < 0.5:
        body["days"] = rng.choice([[0, 1, 6], [7, 3], [], ["2"]])
    if rng.random() < 0.3:
        body["from"], body["to"] = rng.choice([("12-01", "01-06"), ("02-30", "03-01"), ("", "")])
    if rng.random() < 0.3:
        body["enabled"] = rng.choice([True, False, 0, "no"])
    if rng.random() < 0.3:
        body["brightness"] = rng.choice([None, 0, 60, 150, "x"])
    return body


def wled_body():
    body = {"effect": rng.choice(EFFECTS * 3 + ["bogus", None])}
    if rng.random() < 0.6:
        body["colors"] = rng.choice([None, [], [color()], [color(), color(), color(), color()], [[1, 2, 3]],
                                     [["12", "300", -5, 0, 0]], [[1.7, 2, 3, 4, 5]], [None, color()], "abc", 5, True,
                                     {"a": 1}, ["12345"]])
    if rng.random() < 0.5:
        body["palette"] = rng.choice(PALETTES + [None, "", "nope", 5, ["x"]])
    if rng.random() < 0.4:
        body["size"] = rng.choice([None, 1, 3, "4", "x", -2, 1000, 2.5])
    if rng.random() < 0.5:
        body["seed"] = rng.choice([None, 0, 7, "9", "x", 1.5, 123456789])
    return body


def settings_body():
    body = {}
    for key in ("latitude", "longitude"):
        if rng.random() < 0.7:
            body[key] = rng.choice([30.72, -97.44, "30.72", "-97.44", "", None, 0, 91, -181, "x", 51.5, True, 12])
    if rng.random() < 0.4:
        body["palette_limit"] = rng.choice([1, 20, 50, 51, 0, "7", "x", 2.9])
    return body


def target_body():
    return rng.choice([{"default": True}, {"name": "T8L04_ABCD"}, {"address": "aa:bb:cc:dd:ee:ff"},
                       {"address": "zz"}, {}, {"name": "  "}, {"name": 5}, {"name": "x" * 50},
                       {"name": "T8L04_1A2B", "address": " F4:9D:8A:F9:D8:2F "}, {"default": 0, "name": "N"}])


def requests(count: int):
    """(method, path, body) with placeholders: @scene / @schedule pick a saved id."""
    scans = 0
    for _ in range(count):
        r = rng.random()
        if r < 0.14:
            yield "POST", "/api/scenes", scene_body()
        elif r < 0.20:
            yield "PUT", "/api/scenes/@scene", scene_body()
        elif r < 0.24:
            yield "DELETE", "/api/scenes/@scene", None
        elif r < 0.28:
            yield "POST", "/api/scenes/@scene/apply", None
        elif r < 0.31:
            yield "GET", "/api/scenes", None
        elif r < 0.40:
            yield "POST", "/api/schedules", schedule_body()
        elif r < 0.44:
            yield "PUT", "/api/schedules/@schedule", schedule_body()
        elif r < 0.47:
            yield "DELETE", "/api/schedules/@schedule", None
        elif r < 0.50:
            yield "GET", "/api/schedules", None
        elif r < 0.57:
            yield "PUT", "/api/settings", settings_body()
        elif r < 0.59:
            yield "GET", "/api/settings", None
        elif r < 0.67:
            yield "POST", "/api/wled/render", wled_body()
        elif r < 0.72:
            body = {"lights": rng.choice([[color()], [color() for _ in range(3)], [], "x", [[1, 2]]])}
            if rng.random() < 0.6:
                body["effect"] = rng.choice(list(motion.MOTIONS) + ["bogus", None, 3])
            if rng.random() < 0.5:
                body["speed"] = rng.choice([1, 5, 99, "4", "x"])
            yield "POST", "/api/paint", body
        elif r < 0.75:
            yield "POST", "/api/power", rng.choice([{"on": True}, {"on": False}, {"on": "x"}, {"on": 0}, {}])
        elif r < 0.78:
            yield "POST", "/api/brightness", rng.choice([{"value": 50}, {"value": "70"}, {"value": 150}, {"value": "x"}, {}])
        elif r < 0.80:
            yield "POST", "/api/presets/apply", {"name": rng.choice(PRESETS + ["nope", None])}
        elif r < 0.85:
            yield "PUT", "/api/bluetooth/target", target_body()
        elif r < 0.89:
            yield "POST", rng.choice(["/api/bluetooth/connect", "/api/bluetooth/disconnect", "/api/bluetooth/forget",
                                      "/api/bluetooth/reset-adapter", "/api/refresh"]), None
        elif r < 0.92:
            yield "GET", rng.choice(["/api/state", "/api/bluetooth", "/api/presets", "/api/wled"]), None
        elif r < 0.95:
            # Not a JSON object: both refuse, in their own words.
            yield rng.choice([("POST", "/api/power"), ("PUT", "/api/settings"), ("POST", "/api/scenes")]) + (
                rng.choice(["not json", "[1, 2]", "", "5"]),)
        elif r < 0.96 and scans < 3:
            scans += 1
            yield "POST", "/api/scan", rng.choice([None, {"seconds": 1}, {"seconds": "x"}, {"seconds": 99}])
        else:
            yield "GET", "/api/state", None


DROP = {"platform", "timezone", "adapters", "devices"}


def normalize(data, ids: dict[str, str]):
    if isinstance(data, dict):
        out = {}
        for k, v in data.items():
            if k in DROP:
                continue
            if k == "last_command" and isinstance(v, dict):
                v = {kk: vv for kk, vv in v.items() if kk != "at"}
            out[k] = normalize(v, ids)
        return out
    if isinstance(data, list):
        return [normalize(v, ids) for v in data]
    if isinstance(data, str) and data in ids:
        return ids[data]
    return data


def fill(value, side_ids: dict[str, list[str]], pick: dict[str, int]):
    """Replace @scene/@schedule with this side's saved id number `pick[kind]`."""
    if isinstance(value, str) and value.startswith("@"):
        kind = value[1:]
        saved = side_ids[kind]
        return saved[pick[kind] % len(saved)] if saved else "missing0000"
    if isinstance(value, dict):
        return {k: fill(v, side_ids, pick) for k, v in value.items()}
    return value


async def main() -> int:
    subprocess.run(["sh", os.path.join(HERE, "build.sh")], check=True, stdout=subprocess.DEVNULL)
    tmp = tempfile.mkdtemp()
    light = MockLight()
    app = server.build_app(light, Store(os.path.join(tmp, "py.json")))
    cpp = Cpp(os.path.join(tmp, "cpp.json"))
    saved = {"py": {"scene": [], "schedule": []}, "cpp": {"scene": [], "schedule": []}}
    good_settings = {"latitude": None, "longitude": None, "palette_limit": 50}
    failures: list[str] = []
    counts: dict[str, int] = {}
    started = time.time()

    async with TestClient(TestServer(app)) as client:
        async def py_request(method, path, body):
            resp = await client.request(method, path, data=body,
                                        headers={"Content-Type": "application/json"} if body is not None else {})
            return resp.status, await resp.text()

        async def both(method, template, body, raw=False):
            pick = {"scene": rng.randrange(1000), "schedule": rng.randrange(1000)}
            replies = {}
            for side in ("py", "cpp"):
                path = template.replace("@scene", str(fill("@scene", saved[side], pick))).replace(
                    "@schedule", str(fill("@schedule", saved[side], pick)))
                text = body if raw or body is None else json.dumps(fill(body, saved[side], pick))
                if side == "py":
                    replies[side] = await py_request(method, path, text)
                else:
                    replies[side] = cpp.request(method, path, text)
            return replies

        def remember(method, template, replies):
            for side, (status, text) in replies.items():
                if status != 200 or method != "POST" or template not in ("/api/scenes", "/api/schedules"):
                    continue
                saved[side]["scene" if template == "/api/scenes" else "schedule"].append(json.loads(text)["id"])

        def id_map(side):
            out = {}
            for kind in ("scene", "schedule"):
                for n, i in enumerate(saved[side][kind]):
                    out[i] = f"<{kind}{n}>"
            return out

        def compare(label, method, template, body, replies, status_only=False):
            counts[label] = counts.get(label, 0) + 1
            (ps, pt), (cs, ct) = replies["py"], replies["cpp"]
            if status_only:
                # Not a JSON object. The firmware refuses it; the Python bridge
                # mostly does too, but crashes (500) on POST /api/scenes and
                # treats a list as "no changes" on PUT /api/settings.
                if cs != 400:
                    failures.append(f"{label}: firmware answered {cs} to {body!r}: {ct[:200]}")
                return
            if ps != cs:
                failures.append(f"{label}: status {ps} vs {cs} for {method} {template} {body!r}\n  py:  {pt[:300]}\n  cpp: {ct[:300]}")
                return
            if status_only or ps == 404:
                return
            try:
                pj, cj = json.loads(pt), json.loads(ct)
            except ValueError:
                if pt != ct:
                    failures.append(f"{label}: text differs for {method} {template}\n  py:  {pt[:300]}\n  cpp: {ct[:300]}")
                return
            pn, cn = normalize(pj, id_map("py")), normalize(cj, id_map("cpp"))
            if template in ("/api/bluetooth", "/api/scan", "/api/bluetooth/reset-adapter") and ps == 200:
                pn.pop("error", None)
                cn.pop("error", None)
            if pn != cn:
                failures.append(f"{label}: body differs for {method} {template} {body!r}\n  py:  {json.dumps(pn)[:600]}\n  cpp: {json.dumps(cn)[:600]}")

        for method, template, body in requests(1500):
            raw = isinstance(body, str)
            replies = await both(method, template, body, raw)
            label = f"{method} {template}"
            remember(method, template, replies)
            compare(label, method, template, body, replies, status_only=raw)
            # Deleted ids stay in the lists: later requests for them are 404 on both.
            if template == "/api/settings" and method == "PUT":
                if replies["py"][0] == 200 and replies["cpp"][0] == 200:
                    settled = json.loads(replies["cpp"][1])
                    good_settings = {k: settled[k] for k in ("latitude", "longitude", "palette_limit")}
                else:
                    resync = await both("PUT", "/api/settings", good_settings)
                    compare("PUT /api/settings (resync)", "PUT", "/api/settings", good_settings, resync)
        # The data files the two wrote should hold the same scenes and schedules.
        for kind in ("scenes", "schedules"):
            py_items = normalize(json.load(open(os.path.join(tmp, "py.json")))[kind], id_map("py")) if os.path.exists(os.path.join(tmp, "py.json")) else []
            cpp_items = normalize(json.load(open(os.path.join(tmp, "cpp.json")))[kind], id_map("cpp")) if os.path.exists(os.path.join(tmp, "cpp.json")) else []
            counts[f"data file {kind}"] = 1
            if py_items != cpp_items:
                failures.append(f"data file {kind} differ\n  py:  {json.dumps(py_items)[:600]}\n  cpp: {json.dumps(cpp_items)[:600]}")
    cpp.close()

    total = sum(counts.values())
    print(f"{total} requests in {time.time() - started:.1f} s; scenes {len(saved['py']['scene'])}, "
          f"schedules {len(saved['py']['schedule'])} created")
    for f in failures[:25]:
        print("MISMATCH", f)
    if len(failures) > 25:
        print(f"... and {len(failures) - 25} more")
    print("ALL MATCH" if not failures else f"{len(failures)} MISMATCHES")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(asyncio.run(main()))

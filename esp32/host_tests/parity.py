"""Check that the ESP32 firmware's portable C++ matches the Python bridge.

Builds the C++ for this computer (build.sh), feeds it and the Python modules
the same generated cases, and reports every difference. Run with the Python
that has the bridge's requirements installed:

    python esp32/host_tests/parity.py

Covered: frames, encryption, status parsing, colour frames and palette
merging, every WLED-style effect, sunrise/sunset, schedule timing, request
validation and the data file. Not covered: Bluetooth, Wi-Fi and HTTP, which
only run on the board.
"""
from __future__ import annotations

import datetime as dt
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

from s4bridge import protocol as p  # noqa: E402
from s4bridge import scheduler as sch  # noqa: E402
from s4bridge import motion, server, wled  # noqa: E402
from s4bridge.store import Store  # noqa: E402

BINARY = os.path.join(ROOT, "esp32", ".pio", "host", "parity")
rng = random.Random(20261213)
failures: list[str] = []
counts: dict[str, int] = {}


def build() -> None:
    subprocess.run(["sh", os.path.join(HERE, "build.sh"), BINARY], check=True)


def run_cpp(commands: list[dict], tz: str) -> list:
    env = {**os.environ, "TZ": tz}
    text = "\n".join(json.dumps(c) for c in commands) + "\n"
    out = subprocess.run([BINARY], input=text, capture_output=True, text=True, env=env, check=True)
    return [json.loads(line) for line in out.stdout.splitlines()]


def check(name: str, ok: bool, detail) -> None:
    counts[name] = counts.get(name, 0) + 1
    if not ok and sum(1 for f in failures if f.startswith(name + ":")) < 5:
        failures.append(f"{name}: {detail}")
    elif not ok:
        failures.append(f"{name}: (more)")


def python_error(fn):
    """Run fn the way server.py's middleware would see it: (result, error message)."""
    try:
        return fn(), None
    except server.BadRequest as exc:
        return None, str(exc)
    except (p.ProtocolError, KeyError, TypeError, ValueError) as exc:
        return None, f"Bad request: {exc}"


def color(r):
    return [r.randrange(256) for _ in range(5)]


# ------------------------------------------------------------------ protocol
def protocol_cases():
    cmds, expect = [], []
    for _ in range(300):
        payload = bytes(rng.randrange(256) for _ in range(rng.choice([0, 5, 64, 129, 224, 225, 400, 1935, 1936])))
        seq, typ, opcode = rng.randrange(65536), rng.randrange(256), rng.randrange(65536) & 0x7FFF
        limit = rng.choice([None, 100, 150])
        if limit is not None:
            saved, p.SINGLE_FRAME_LIMIT = p.SINGLE_FRAME_LIMIT, limit
        result, error = python_error(lambda: [f.hex() for f in p.frames(seq, typ, opcode, payload)])
        if limit is not None:
            p.SINGLE_FRAME_LIMIT = saved
        cmd = {"op": "frames", "seq": seq, "type": typ, "opcode": opcode, "payload": payload.hex()}
        if limit is not None:
            cmd["limit"] = limit
        cmds.append(cmd)
        expect.append(("frames", {"frames": result} if error is None else {"error": error.replace("Bad request: ", "")}))
    for _ in range(200):
        key, iv = os.urandom(16), os.urandom(16)
        data = os.urandom(rng.randrange(0, 90))
        cmds.append({"op": "encrypt", "key": key.hex(), "iv": iv.hex(), "data": data.hex()})
        cipher = p.encrypt(key, iv, data)
        expect.append(("encrypt", {"out": cipher.hex()}))
        cmds.append({"op": "decrypt", "key": key.hex(), "iv": iv.hex(), "data": cipher.hex()})
        expect.append(("decrypt", {"out": data.hex()}))
        junk = os.urandom(rng.choice([0, 15, 16, 48]))
        result, error = python_error(lambda: p.decrypt(key, iv, junk).hex())
        cmds.append({"op": "decrypt", "key": key.hex(), "iv": iv.hex(), "data": junk.hex()})
        expect.append(("decrypt-junk", {"out": result} if error is None else "error"))
    for _ in range(20):
        user, t = "".join(rng.choice("0123456789abcdef") for _ in range(40)), rng.randrange(2**32)
        saved, p.time.time = p.time.time, lambda: t
        expect.append(("envelope", {"out": p.envelope(user).hex()}))
        p.time.time = saved
        cmds.append({"op": "envelope", "user": user, "time": t})
    for _ in range(200):
        fields = b"".join(bytes([rng.choice([0xA1, 0xA2, 0xA3, 0xA6, 0xA7, 0xAA]), n]) + os.urandom(n)
                          for n in (rng.randrange(0, 7) for _ in range(rng.randrange(0, 6))))
        if rng.random() < 0.2:
            fields += b"\xa2"  # truncated
        cmds.append({"op": "parse_state", "body": fields.hex()})
        expect.append(("parse_state", p.parse_state(fields)))
    for _ in range(400):
        n = rng.choice([1, 2, 7, 50, 144, 199, 200, 201, 0])
        distinct = [color(rng) for _ in range(rng.choice([1, 2, 3, 10, 49, 50, 51, 80, 200]))]
        if rng.random() < 0.5:
            distinct = [[rng.choice([0, 128, 255]) for _ in range(5)] for _ in range(len(distinct))]  # ties
        lights = [list(rng.choice(distinct)) for _ in range(n)]
        effect = rng.choice(list(p.EFFECTS) + ["bogus"])
        speed, limit = rng.randrange(-3, 15), rng.choice([-1, 0, 1, 2, 8, 50, 60])
        result, error = python_error(lambda: p.color_tail([tuple(c) for c in lights], effect, speed, limit).hex())
        cmds.append({"op": "color_tail", "lights": lights, "effect": effect, "speed": speed, "limit": limit})
        expect.append(("color_tail", {"tail": result} if error is None else "error"))
        if lights and rng.random() < 0.3:
            lim = rng.randrange(1, 60)
            cmds.append({"op": "reduce", "lights": lights, "limit": lim})
            expect.append(("reduce", {"lights": [list(c) for c in p.reduce_palette([tuple(c) for c in lights], lim)]}))
    return cmds, expect


# ------------------------------------------------------------------ effects
def wled_cases():
    cmds, expect = [], []
    effects = list(wled.EFFECTS)
    for effect in effects:  # every effect at the defaults, on the S4's 144 lights
        cmds.append({"op": "wled", "effect": effect, "n": 144, "colors": [], "palette": "", "size": None, "seed": 0, "limit": 50})
        expect.append((f"wled", wled.render(effect, 144)))
    for _ in range(2500):
        effect = rng.choice(effects + ["bogus"])
        n = rng.choice([1, 2, 3, 4, 5, 6, 7, 9, 10, 13, 50, 99, 144, 199, 200, 0, 201])
        colors = [color(rng) if rng.random() < 0.8 else [0, 0, 0, 0, 0] for _ in range(rng.randrange(0, 4))]
        palette = rng.choice(["", "", "party", "c9", "christmas", "usa", "lava", "bogus"] + list(wled.PALETTES))
        size = rng.choice([None, None, 1, 2, 37, 50, 99, 100, -5, 0, 150])
        seed = rng.choice([0, 1, 2, 7, 12345, -7, 2**40 + 3, rng.randrange(10**6)])
        limit = rng.choice([50, 50, 8, 1, 0, 70])
        result, error = python_error(lambda: wled.render(effect, n, colors, palette or None, size, seed, limit))
        cmds.append({"op": "wled", "effect": effect, "n": n, "colors": colors, "palette": palette, "size": size,
                     "seed": seed, "limit": limit})
        expect.append(("wled", result if error is None else "error"))
    own = random.Random(20261226)  # its own sequence, so the other cases stay as they were
    for _ in range(600):  # the motion the bridge sends itself, on layouts of all shapes
        shades = [color(own) for _ in range(own.choice([1, 2, 2, 3, 6]))]
        lights = []
        while len(lights) < own.choice([1, 2, 9, 60, 144]):
            lights += [own.choice(shades)] * own.randrange(1, 12)
        lights = [list(c) for c in lights[:200]]
        step, speed = own.randrange(0, 60), own.randrange(-2, 14)
        layout = [tuple(c) for c in lights]
        cmds.append({"op": "bloom", "lights": lights, "step": step, "speed": speed})
        expect.append(("bloom", {"ms": motion.step_ms(speed), "steps": motion.bloom_steps(layout),
                                 "lights": [list(c) for c in motion.bloom_frame(layout, step)]}))
    cmds.append({"op": "catalog"})
    expect.append(("catalog", wled.catalog()))
    return cmds, expect


# ------------------------------------------------------------------ time
def iso(moment: dt.datetime | None) -> str | None:
    return None if moment is None else moment.replace(microsecond=0).isoformat()


def random_spec(required: bool):
    kind = rng.choice(["clock", "clock", "sunset", "sunrise"] + ([] if required else [None, None]))
    if kind is None:
        return None
    if kind == "clock":
        return {"type": "clock", "time": f"{rng.randrange(24):02d}:{rng.randrange(60):02d}"}
    return {"type": kind, "offset": rng.choice([0, 0, -30, 45, -720, 720, rng.randrange(-200, 200)])}


def random_schedule(n: int, sun: bool = True):
    while True:
        s = {"id": f"s{n}", "name": f"S{n}", "enabled": rng.random() < 0.9, "scene_id": "scene",
             "start": random_spec(True), "end": random_spec(False),
             "days": sorted(rng.sample(range(7), rng.randrange(0, 4))),
             "from": None, "to": None, "brightness": None}
        if rng.random() < 0.3:
            s["from"], s["to"] = f"{rng.randrange(1, 13):02d}-{rng.randrange(1, 29):02d}", f"{rng.randrange(1, 13):02d}-{rng.randrange(1, 29):02d}"
        if sun or all((x or {}).get("type") in (None, "clock") for x in (s["start"], s["end"])):
            return s


def time_cases(winter_only: bool):
    cmds, expect = [], []
    for _ in range(600):  # sunrise / sunset
        lat, lon = rng.uniform(-58, 58), rng.uniform(-180, 180)
        if winter_only:
            day = dt.date(rng.choice([2026, 2027]), rng.choice([1, 2, 12]), rng.randrange(1, 29))
        else:
            day = dt.date(rng.randrange(2020, 2036), rng.randrange(1, 13), rng.randrange(1, 29))
        kind = rng.choice(["sunset", "sunrise"])
        cmds.append({"op": "sun", "kind": kind, "date": day.isoformat(), "lat": lat, "lon": lon})
        expect.append(("sun", {"at": iso(sch.sun_time(kind, day, lat, lon))}))
    for _ in range(150):  # polar: Python gives up for the whole day when dawn or dusk is missing
        lat, lon = rng.choice([-1, 1]) * rng.uniform(62, 89.9), rng.uniform(-180, 180)
        day = dt.date(2026, rng.choice([1, 2, 12]) if winter_only else rng.randrange(1, 13), rng.randrange(1, 29))
        kind = rng.choice(["sunset", "sunrise"])
        theirs = sch.sun_time(kind, day, lat, lon)
        cmds.append({"op": "sun", "kind": kind, "date": day.isoformat(), "lat": lat, "lon": lon})
        expect.append(("sun-polar", {"at": iso(theirs)} if theirs else "skip"))

    settings = {"latitude": 30.72, "longitude": -97.44}
    for n in range(500):
        s = random_schedule(n)
        if winter_only:
            day = dt.date(2026, 12, rng.randrange(1, 29))
        else:
            day = dt.date(rng.randrange(2025, 2028), rng.randrange(1, 13), rng.randrange(1, 29))
        local = settings if rng.random() < 0.85 else {}
        cmds.append({"op": "events", "schedule": s, "date": day.isoformat(), "settings": local})
        expect.append(("events", [[iso(m), k] for m, k in sch.events(s, day, local)]))
        now = dt.datetime.combine(day, dt.time(rng.randrange(24), rng.randrange(60), rng.randrange(60)))
        cmds.append({"op": "next", "schedule": s, "settings": local, "now": now.isoformat()})
        expect.append(("next", sch.next_events(s, local, now)))
        cmds.append({"op": "running", "schedule": s, "settings": local, "now": now.isoformat()})
        expect.append(("running", iso(sch.running(s, local, now))))
    for n in range(300):  # due(), on clock times so second-level rounding cannot matter
        group = [random_schedule(n * 10 + k, sun=False) for k in range(rng.randrange(1, 5))]
        until = dt.datetime(2026, rng.randrange(1, 13), rng.randrange(1, 29), rng.randrange(24), rng.randrange(60), 30)
        after = until - dt.timedelta(minutes=rng.choice([1, 10, 61, 600, 1440, 3000]))
        cmds.append({"op": "due", "schedules": group, "settings": settings, "after": after.isoformat(), "until": until.isoformat()})
        expect.append(("due", [[iso(m), s["id"], k] for m, s, k in sch.due(group, settings, after, until)]))
    return cmds, expect


# ------------------------------------------------------------------ validation
class FakeStore:
    def __init__(self, ids):
        self.ids = ids

    def get(self, kind, item_id):
        return {"id": item_id} if item_id in self.ids else None


WEIRD = [None, "", 0, 1, True, False, -3, 2.7, "12", " 7 ", "1_0", "x", [], [1], {}, {"a": 1}, 300, 1e3]


def validation_cases():
    cmds, expect = [], []
    preset = rng.choice(sorted(server.PRESETS))
    for _ in range(1500):
        body = {}
        if rng.random() < 0.9:
            body["name"] = rng.choice(["Evening", "  Porch  ", "x" * 70, "", None, 5, True, "Grüße " * 15, 0, 1.5])
        if rng.random() < 0.4:
            body["brightness"] = rng.choice(WEIRD + [50, 101])
        if rng.random() < 0.15:
            body["kind"] = "preset"
            body["preset"] = rng.choice([preset, "nope", None, 3])
        elif rng.random() < 0.3:
            body["kind"] = rng.choice(["paint", None, 1])
        if rng.random() < 0.6:
            body["effect"] = rng.choice(list(motion.MOTIONS) + ["bogus", None, 3])
        if rng.random() < 0.6:
            body["speed"] = rng.choice(WEIRD + [5, 11])
        if rng.random() < 0.9:
            body["lights"] = rng.choice([
                [color(rng) for _ in range(rng.randrange(1, 5))],
                [[rng.choice(WEIRD + [0, 255, 256, -1]) for _ in range(5)]],
                [], "x", [[1, 2, 3]], [color(rng)] * 201, None,
            ])
        result, error = python_error(lambda: server.clean_scene(body))
        if result is not None:
            result = {**result, "id": "x"}
        cmds.append({"op": "clean_scene", "body": body})
        expect.append(("clean_scene", result if error is None else {"error": error}))
    ids = ["abc123", "def456"]
    for _ in range(1500):
        body = {"name": rng.choice(["Nightly", "", None, "  y ", 7]),
                "scene_id": rng.choice(ids + ["missing", None])}
        if rng.random() < 0.7:
            body["enabled"] = rng.choice([True, False, 0, 1, "", "no", None])
        body["start"] = rng.choice([random_spec(True), None, "", {}, {"type": "clock", "time": rng.choice(["7:5", "24:00", "18:60", "x", "18", " 6 : 30 ", None, "-1:00"])},
                                    {"type": "sunset", "offset": rng.choice(WEIRD + [800, -800])}, {"type": "moon"}])
        if rng.random() < 0.6:
            body["end"] = rng.choice([random_spec(False), None, "", {}])
        if rng.random() < 0.6:
            body["days"] = rng.choice([[0, 1, 1, 6], [7, -1, 3], [], None, ["2", 4.9], ["x"]])
        if rng.random() < 0.5:
            body["from"], body["to"] = rng.choice([("12-01", "01-06"), ("2-29", "3-1"), ("13-01", "01-01"), ("12-1-1", None), ("", ""), (None, "x"), ("02-30", "03-01")])
        if rng.random() < 0.5:
            body["brightness"] = rng.choice(WEIRD + [60])
        result, error = python_error(lambda: server.clean_schedule(body, FakeStore(ids)))
        if result is not None:
            result = {**result, "id": "x", "scene_id": str(result["scene_id"])}
        cmds.append({"op": "clean_schedule", "body": body, "scenes": ids})
        expect.append(("clean_schedule", result if error is None else {"error": error}))
    return cmds, expect


def compare(cmds, expect, results):
    for cmd, (name, want), got in zip(cmds, expect, results):
        if want == "skip":
            continue
        if want == "error":
            check(name, isinstance(got, dict) and "error" in got, (cmd, got))
            continue
        if isinstance(want, dict) and "error" in want and isinstance(got, dict) and "error" in got:
            # Plain messages must match; Python's own int()/KeyError wording only roughly.
            same = want["error"] == got["error"] or (want["error"].startswith("Bad request: ") and got["error"].startswith("Bad request: "))
            check(name, same, (cmd, want, got))
            continue
        check(name, want == got, (cmd, want, got))


def store_case(tmp: str):
    src, out = os.path.join(tmp, "data.json"), os.path.join(tmp, "copy.json")
    store = Store(src)
    for k in range(30):
        store.add("scenes", server.clean_scene({"name": f"Scene {k} ✓", "lights": [color(rng) for _ in range(144)],
                                                "effect": rng.choice(list(motion.MOTIONS)), "speed": rng.randrange(1, 11),
                                                "brightness": rng.choice([None, 40])}))
    store.add("scenes", {"name": "Preset", "kind": "preset", "preset": sorted(server.PRESETS)[3], "brightness": None})
    for k in range(10):
        s = random_schedule(k)
        s["scene_id"] = store.items("scenes")[k]["id"]
        store.add("schedules", server.clean_schedule(s, store))
    store.data["settings"].update(latitude=30.72, longitude=-97.44, palette_limit=33,
                                  target={"name": "T8L04_E318", "address": None})
    store.save()
    got = run_cpp([{"op": "store", "in": src, "out": out}], "UTC")[0]
    check("store", got == {"scenes": 31, "schedules": 10}, got)
    again = Store(out)
    settings = {k: v for k, v in again.data["settings"].items() if k != "timezone"}
    check("store", again.data["scenes"] == store.data["scenes"], "scenes differ after a round trip")
    check("store", again.data["schedules"] == store.data["schedules"], "schedules differ after a round trip")
    check("store", settings == store.data["settings"], (settings, store.data["settings"]))


def main() -> int:
    build()
    started = time.time()
    for label, make, tz in (
        ("protocol", protocol_cases, "UTC"),
        ("effects", wled_cases, "UTC"),
        ("time (UTC)", lambda: time_cases(False), "UTC"),
        ("time (America/Chicago, winter)", lambda: time_cases(True), "America/Chicago"),
        ("validation", validation_cases, "UTC"),
    ):
        os.environ["TZ"] = tz
        time.tzset()
        cmds, expect = make()
        compare(cmds, expect, run_cpp(cmds, tz))
        print(f"{label}: {len(cmds)} cases")
    with tempfile.TemporaryDirectory() as tmp:
        store_case(tmp)
    print(f"{sum(counts.values())} checks in {time.time() - started:.1f} s: "
          + ", ".join(f"{k} {v}" for k, v in sorted(counts.items())))
    for failure in failures:
        print("FAIL", str(failure)[:1500])
    print("ALL MATCH" if not failures else f"{len(failures)} FAILURES")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())

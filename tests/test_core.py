import asyncio
import datetime as dt
import struct

from s4bridge import protocol as p
from s4bridge import scheduler as sch
from s4bridge.light import BleLight


def test_known_frame_from_real_s4():
    # First frame the probe sent to a real S4, with the timestamp pinned.
    payload = b"\xa1\x04" + bytes.fromhex("d143176b") + b"\xa2\x28" + b"0" * 40
    wire = p.frame(1, 1, 0x0001, payload).hex()
    assert wire == ("ff093a000100010001a104d143176ba228" + "30" * 40 + "0c")


def test_status_reply_from_real_s4():
    # Plaintext of a status reply recorded from a real S4, re-encrypted here
    # with a made-up serial number and key so no device identifiers are stored.
    serial, key = b"T8L04TEST0000001", bytes(range(16))
    recorded = bytes.fromhex(
        "00a10101a2015ba30190a6041eb70800a712" + "00" * 18 + "a80103aa0101ab0101ac0100ae0103"
    )
    raw = p.frame(6, 2, 0x4A00, p.encrypt(key, serial, recorded))
    assert p.checksum(raw[:-1]) == raw[-1:]
    plain = p.decrypt(key, serial, raw[9:-1])
    assert plain == recorded and plain[0] == 0
    assert p.parse_state(plain[1:]) == {
        "power": True, "brightness": 91, "segments": 144, "cloud_id": 571166}


def test_two_colour_layout_matches_probe():
    lights = [(255, 0, 0, 0, 0)] * 72 + [(0, 0, 255, 0, 0)] * 72
    f = p.tlvs(p.color_tail(lights))
    assert f[0xA3] == struct.pack("<H", 20006)
    assert f[0xA6] == bytes([2, 255, 0, 0, 0, 0, 0, 0, 255, 0, 0])
    assert f[0xA7] == bytes([72]) + bytes(range(72)) + bytes([72]) + bytes(range(72, 144))
    assert f[0xB0] == b"\x07"


def test_every_light_listed_once_and_palette_capped():
    lights = [(i, 255 - i, (i * 7) % 256, 0, 0) for i in range(144)]  # 144 distinct
    f = p.tlvs(p.color_tail(lights))
    assert f[0xA6][0] == 50 and len(f[0xA6]) == 1 + 50 * 5
    seen, m, i = [], f[0xA7], 0
    while i < len(m):
        seen += list(m[i + 1 : i + 1 + m[i]]); i += 1 + m[i]
    assert sorted(seen) == list(range(144))
    assert p.tlvs(p.color_tail(lights, palette_limit=8))[0xA6][0] == 8


def test_split_frames_reassemble():
    payload = bytes(range(256)) * 2
    parts = p.frames(7, 2, 0x4206, payload)
    assert len(parts) == 4
    joined = b""
    for n, part in enumerate(parts):
        assert struct.unpack(">H", part[7:9])[0] == 0xC206
        assert part[9] == (n + 1) << 4 | 4
        joined += part[10:-1]
    assert joined == payload


def test_schedule_windows_and_overnight():
    s = {"enabled": True, "scene_id": "x", "start": {"type": "clock", "time": "18:00"},
         "end": {"type": "clock", "time": "06:00"}, "days": [], "from": "12-01", "to": "01-06"}
    ev = sch.events(s, dt.date(2026, 12, 24), {})
    assert ev == [(dt.datetime(2026, 12, 24, 18), "start"), (dt.datetime(2026, 12, 25, 6), "end")]
    assert sch.events(s, dt.date(2026, 1, 6), {}) and not sch.events(s, dt.date(2026, 1, 7), {})
    assert not sch.events(s, dt.date(2026, 11, 30), {})
    hits = sch.due([s], {}, dt.datetime(2026, 12, 25, 5, 59, 50), dt.datetime(2026, 12, 25, 6, 0, 10))
    assert [(h[0], h[2]) for h in hits] == [(dt.datetime(2026, 12, 25, 6), "end")]
    s["days"] = [0]  # Mondays only; 2026-12-24 is a Thursday
    assert not sch.events(s, dt.date(2026, 12, 24), {})


def test_sunset_is_plausible():
    t = sch.resolve({"type": "sunset", "offset": -15}, dt.date(2026, 6, 21),
                    {"latitude": 51.5, "longitude": 0.0})
    plain = sch.resolve({"type": "sunset", "offset": 0}, dt.date(2026, 6, 21),
                        {"latitude": 51.5, "longitude": 0.0})
    assert plain - t == dt.timedelta(minutes=15)
    assert sch.resolve({"type": "sunset"}, dt.date(2026, 6, 21), {"latitude": None, "longitude": None}) is None


class FakeBle:
    """Minimal controller following the behaviour logged from the real S4."""
    SERIAL, KEY = b"T8L04TEST0000001", bytes(range(16))

    def __init__(self, light):
        self.light, self.is_connected, self.got, self.frag = light, True, [], {}

    async def write_gatt_char(self, _uuid, packet, response=False):
        seq = struct.unpack("<H", packet[4:6])[0]
        op = struct.unpack(">H", packet[7:9])[0]
        body = packet[9:-1]
        if op & 0x8000:
            parts = self.frag.setdefault(seq, {})
            parts[body[0] >> 4] = body[1:]
            if len(parts) < body[0] & 15:
                return
            body, op = b"".join(parts[k] for k in sorted(parts)), op & ~0x8000

        def reply(rop, plain, key=None):
            if key:
                plain, rop = p.encrypt(key, self.SERIAL, plain), rop | 0x4000
            self.light._on_notify(None, bytearray(p.frame(seq, 1, rop, plain)))

        if op == 0x0029:
            reply(0x0829, b"\x00\xa2\x05ESP32\xa3\x08v3.0.7.9\xa4\x10" + self.SERIAL)
        elif op == 0x4022:
            reply(0x0822, b"\x00\xa1\x10" + self.KEY, self.light.initial_key)
        elif op & 0x4000:
            plain = p.decrypt(self.KEY, self.SERIAL, body)
            self.got.append((op & ~0x4000, p.tlvs(plain)))
            if op == 0x4200:
                reply(0x0A00, b"\x00\xa1\x01\x00\xa2\x01\x5b\xa3\x01\x90", self.KEY)
            else:
                reply(op & ~0x4000 | 0x0800, b"\x00", self.KEY)

    async def disconnect(self):
        self.is_connected = False


def test_ble_light_session_and_paint():
    async def run():
        light = BleLight(name="T8L04_TEST")

        async def fake_connect():  # skip scanning; run the real handshake
            light.client = FakeBle(light)
            light.seq = 1
            await light._send(0x0001, b"", type_value=1)
            info = await light._request(0x0029, b"", type_value=1, encrypted=False)
            light.serial = p.tlvs(info[1:])[0xA4]
            reply = await light._request(0x0022, bytes.fromhex("a304e0e3ffff"), type_value=1, encrypted=True)
            light.session_key = reply[3:19]
            light.state["connected"] = True

        light._connect = fake_connect
        await light.refresh()
        assert light.state["segments"] == 144 and light.state["power"] is False
        await light.paint([[255, 0, 0, 0, 0]] * 10, "chase", 7, brightness=60)  # short list is padded
        ops = [op for op, _ in light.client.got]
        assert ops == [0x0200, 0x0201, 0x0201, 0x0206]
        color = light.client.got[-1][1]
        assert color[0xA3] == struct.pack("<H", 20000) and color[0xA5] == b"\x07"
        assert color[0xA6][0] == 2 and len(light.lights) == 144
        assert light.state["power"] is True and light.state["brightness"] == 60

    asyncio.run(run())


def test_scan_sightings_merge_and_sort():
    from s4bridge import scan as sc

    seen = sc.Sightings()
    t = seen.started
    seen.add("aa:00:00:00:00:01", None, -50, [], {0x004C: b"\x01"}, at=t + 1)
    seen.add("AA:00:00:00:00:02", "T8C00_D82F", -80, ["0000FF09-0000-1000-8000-00805F9B34FB"], at=t + 17)
    seen.add("AA:00:00:00:00:02", None, -70, [], {0xFFFF: b"\x01\xf4"}, at=t + 40)  # name kept, best rssi
    seen.add("AA:00:00:00:00:03", "Speaker", -127, [], at=t + 2)  # -127 means "no reading"
    seen.add("AA:00:00:00:00:04", "T8L04_1A2B", -90, [], at=t + 3)

    rows = seen.rows(want_name="T8C00_D82F")
    assert [r["address"] for r in rows] == [
        "AA:00:00:00:00:02", "AA:00:00:00:00:04", "AA:00:00:00:00:03", "AA:00:00:00:00:01"]
    lamp = rows[0]
    assert lamp["target"] and lamp["light"] and not lamp["connected"]
    assert lamp["name"] == "T8C00_D82F" and lamp["adverts"] == 2
    assert (lamp["rssi"], lamp["rssi_best"]) == (-70, -70)
    assert (lamp["first_seen"], lamp["last_seen"]) == (17.0, 40.0)
    assert lamp["services"] == ["0000ff09-0000-1000-8000-00805f9b34fb"]
    assert lamp["manufacturers"] == {"0xffff": "01f4"}
    assert rows[1]["light"] and not rows[1]["target"]  # T8L name alone is enough
    assert rows[2]["rssi"] is None
    assert sc.clamp_seconds("abc") == 15.0 and sc.clamp_seconds(500) == 60.0 and sc.clamp_seconds(0) == 3.0


def test_mock_scan():
    from s4bridge.light import MockLight

    out = asyncio.run(MockLight().scan(3))
    assert out["adapters"][0]["id"] == "hci0" and out["seconds"] == 3
    assert out["devices"][0]["name"] == "T8L04_MOCK" and out["devices"][0]["target"]


def test_pause_retarget_and_saved_target(tmp_path):
    from aiohttp.test_utils import TestClient, TestServer

    from s4bridge.light import LightError
    from s4bridge.server import build_app
    from s4bridge.store import Store

    async def run():
        light = BleLight(name="T8C00_D82F")
        light.state.update(name="T8C00_D82F", serial="X", address="F4:9D:8A:F9:D8:2F")
        await light.disconnect()
        assert light.state["paused"] and not light.state["connected"]
        for call in (light.refresh(), light.set_power(True)):
            try:
                await call
                raise AssertionError("should refuse while paused")
            except LightError as exc:
                assert "on purpose" in str(exc)

        await light.set_target("T8L04_1A2B", None)
        assert light.want_name == "T8L04_1A2B" and not light.state["paused"]
        assert light.state["serial"] is None and light.state["address"] is None
        assert light.default_target == ("T8C00_D82F", None)

        # Through the API: saved, then restored on the next start, then reset.
        light = BleLight(name="T8C00_D82F")
        light.start = light.stop = _noop  # no Bluetooth in tests
        store = Store(tmp_path / "data.json")
        async with TestClient(TestServer(build_app(light, store))) as client:
            bad = await client.put("/api/bluetooth/target", json={"address": "nope"})
            assert bad.status == 400
            res = await client.put("/api/bluetooth/target", json={"address": "aa:bb:cc:dd:ee:ff"})
            body = await res.json()
            assert res.status == 200 and body["target"] == {"name": None, "address": "AA:BB:CC:DD:EE:FF", "saved": True}

        light2 = BleLight(name="T8C00_D82F")
        light2.start = light2.stop = _noop
        async with TestClient(TestServer(build_app(light2, Store(tmp_path / "data.json")))) as client:
            assert light2.want_address == "AA:BB:CC:DD:EE:FF" and light2.want_name is None
            res = await client.put("/api/bluetooth/target", json={"default": True})
            assert (await res.json())["target"]["name"] == "T8C00_D82F"
        assert Store(tmp_path / "data.json").data["settings"]["target"] is None

    asyncio.run(run())


async def _noop(*_args):
    return None


def test_running_run_and_catch_up_after_restart():
    s = {"id": "a", "name": "Eve", "enabled": True, "scene_id": "x", "days": [], "from": None, "to": None,
         "start": {"type": "clock", "time": "17:00"}, "end": {"type": "clock", "time": "06:00"}}
    assert sch.running(s, {}, dt.datetime(2026, 12, 11, 20, 48)) == dt.datetime(2026, 12, 12, 6, 0)
    assert sch.running(s, {}, dt.datetime(2026, 12, 12, 5, 59)) == dt.datetime(2026, 12, 12, 6, 0)
    assert sch.running(s, {}, dt.datetime(2026, 12, 12, 6, 0)) is None
    assert sch.running(s, {}, dt.datetime(2026, 12, 11, 16, 59)) is None
    assert sch.running({**s, "end": None}, {}, dt.datetime(2026, 12, 11, 20, 48)) is None
    assert sch.running({**s, "enabled": False}, {}, dt.datetime(2026, 12, 11, 20, 48)) is None

    class FakeStore:
        data = {"settings": {}}
        def items(self, kind): return [s]
        def get(self, kind, item_id): return s if item_id == "a" else None

    shown, reachable = [], [False]
    async def apply_scene(scene_id, brightness=None):
        if not reachable[0]:
            raise RuntimeError("lights out of reach")
        shown.append(scene_id)
    async def turn_off(): shown.append("off")

    async def go():
        runner = sch.Scheduler(FakeStore(), apply_scene, turn_off)
        now = dt.datetime.now().replace(hour=20, minute=48)
        runner.catch_up(now)
        assert runner.owed == {"a": sch.running(s, {}, now)}
        await runner._settle(now)            # lights not connected yet: keep it owed, quietly
        assert runner.owed and not shown and not runner.log
        reachable[0] = True
        await runner._settle(now)            # connected: the scene goes on, once
        await runner._settle(now)
        assert shown == ["x"] and not runner.owed
        assert runner.log[-1]["ok"] and runner.log[-1]["late"]
        reachable[0] = False                 # an on-time start that fails is owed too
        await runner._fire(s, "start")
        assert "a" in runner.owed and runner.log[-1]["ok"] is False
        await runner._fire(s, "end")         # switching off cancels it
        assert not runner.owed and shown[-1] == "off"
    asyncio.run(go())


def test_wled_effects_fit_the_controller():
    from s4bridge import motion, wled
    listed = wled.catalog()
    assert len(listed["effects"]) == len(wled.EFFECTS) and listed["palettes"][0]["id"] == ""
    colors = [[255, 0, 0, 0, 0], [0, 0, 0, 0, 0], [0, 0, 255, 0, 0]]
    for key, spec in wled.EFFECTS.items():
        for n in (144, 30, 1):
            for size in (1, spec[5], 100):
                for palette in (None, "party"):
                    out = wled.render(key, n, colors, palette, size, seed=7)
                    lights = out["lights"]
                    assert len(lights) == n, key
                    assert all(len(c) == 5 and all(0 <= v <= 255 for v in c) for c in lights), key
                    assert len({tuple(c) for c in lights}) <= p.MAX_PALETTE, key
                    assert out["effect"] in motion.MOTIONS and 1 <= out["speed"] <= p.MAX_SPEED
                    if out["effect"] in p.EFFECTS:
                        p.color_tail(lights, out["effect"], out["speed"])  # encodes as a real frame
        assert any(any(c) for c in wled.render(key, 144, colors)["lights"]), f"{key} is all dark"
    # same seed, same layout; a new seed reshuffles the random ones
    assert wled.render("twinkle", 144, colors, seed=1) == wled.render("twinkle", 144, colors, seed=1)
    assert wled.render("twinkle", 144, colors, seed=1) != wled.render("twinkle", 144, colors, seed=2)
    assert wled.render("theater", 9, colors, size=1)["lights"][:4] == [colors[0], colors[1], colors[1], colors[0]]
    try:
        wled.render("nope", 144)
        assert False
    except ValueError:
        pass


def test_bloom_matches_the_filmed_lights():
    from s4bridge import motion, wled
    red, green = (255, 0, 0, 0, 0), (0, 255, 0, 0, 0)
    out = wled.render("bloom", 40, [red, green])
    lights = [tuple(c) for c in out["lights"]]
    # The first 20 lamps of the shop front, one line per step, read off the video.
    filmed = [
        "RRRRggggggRRRRgggggg",
        "RRRRRggggRRRRRRggggR",
        "RRRRRRggRRRRRRRRggRR",
        "RRRRRRRRRRRRRRRRRRRR",
        "RRRRRRggRRRRRRRRggRR",
        "RRRRRggggRRRRRRggggR",
        "RRRRggggggRRRRgggggg",
        "gRRggggggggRRggggggg",
        "gggggggggggggggggggg",
        "gRRggggggggRRggggggg",
    ]
    assert motion.bloom_steps(lights) == len(filmed)
    for step in range(25):  # and round again
        shown = "".join("R" if c == red else "g" for c in motion.bloom_frame(lights, step))
        assert shown[:20] == filmed[step % 10], step
    assert out["effect"] == "bloom" and motion.step_ms(out["speed"]) == 137


def test_bloom_copes_with_any_layout():
    from s4bridge import motion
    a, b, off = (255, 0, 0, 0, 0), (0, 0, 9, 0, 0), (0, 0, 0, 0, 0)
    for lights in ([a], [a, b], [a] * 7, [a, b] * 72, [a] * 3 + [b] * 141, [b] * 5 + [a] * 2 + [off] * 9):
        steps = motion.bloom_steps(lights)
        frames = [motion.bloom_frame(lights, k) for k in range(steps + 1)]
        assert frames[0] == lights == frames[steps]
        assert all(len(f) == len(lights) and set(f) <= {*lights, off} for f in frames)
    solid = [motion.bloom_frame([a] * 7, k) for k in range(motion.bloom_steps([a] * 7))]
    assert [off] * 7 in solid  # one colour alone closes to dark


def test_bloom_plays_pauses_and_gives_way():
    async def run():
        light = BleLight(name="T8L04_TEST")
        fake, drops = FakeBle(light), []

        async def fake_connect():
            fake.is_connected = True
            light.client, light.serial, light.session_key = fake, fake.SERIAL, fake.KEY
            light.state["connected"] = True
            drops.append(1)

        light._connect = fake_connect
        await light.refresh()

        def colours():
            return [f for op, f in fake.got if op == p.OP_COLOR]

        async def until(ready):
            for _ in range(400):
                if ready():
                    return
                await asyncio.sleep(0.01)
            raise AssertionError("timed out")

        layout = ([[255, 0, 0, 0, 0]] * 4 + [[0, 255, 0, 0, 0]] * 6) * 15
        await light.paint(layout, "bloom", 10)
        await until(lambda: len(colours()) >= 11)
        assert {f[0xA3] for f in colours()} == {struct.pack("<H", 20006)}  # each step is a still layout
        assert len({(f[0xA6], f[0xA7]) for f in colours()}) == 6 and light.state["last_command"]["label"] == "paint"
        assert [list(c) for c in light.lights] == layout[:144]  # the page still shows what was painted

        await light.set_power(False)  # off: no more steps; on: carries on
        count = len(colours())
        await asyncio.sleep(0.7)
        assert len(colours()) == count
        await light.set_power(True)
        await until(lambda: len(colours()) > count + 2)

        fake.is_connected = False  # the S4 hangs up: reconnects and carries on
        light._on_disconnect(None)
        count = len(colours())
        await until(lambda: len(drops) == 2 and len(colours()) > count + 2)

        await light.paint([[0, 0, 255, 0, 0]] * 144)  # anything else replaces it
        count = len(colours())
        await asyncio.sleep(0.4)
        assert len(colours()) == count and light.show is None
        await light.paint(layout, "bloom", 10)
        await light.raw(p.OP_ANIMATION, b"")
        await asyncio.sleep(0.4)
        assert fake.got[-1][0] == p.OP_ANIMATION
        await light.stop()

    asyncio.run(run())

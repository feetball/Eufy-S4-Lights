"""Connection to one light controller: real (Bluetooth) or simulated."""
from __future__ import annotations

import asyncio
import contextlib
import logging
import struct
import time
from collections.abc import Callable

from . import motion
from . import protocol as p
from . import scan as sc

log = logging.getLogger("s4bridge.light")

STEP_DELAY = 0.15
ACK_TIMEOUT = 5.0
POLL_SECONDS = 30.0
TARGET_SCAN_SECONDS = 45.0


class LightError(Exception):
    """Something went wrong talking to the light; the message is for the UI."""


class Show:
    """A motion the bridge sends step by step (see motion.py)."""

    def __init__(self, lights: list[p.Color], speed: int) -> None:
        self.lights = lights
        self.seconds = motion.step_ms(speed) / 1000
        self.steps = motion.bloom_steps(lights)

    def tail(self, step: int) -> bytes:
        return p.color_tail(motion.bloom_frame(self.lights, step), "static")


class BaseLight:
    mock = False

    def __init__(self) -> None:
        self.state: dict = {
            "connected": False,
            "power": None,
            "brightness": None,
            "segments": None,
            "cloud_id": None,
            "name": None,
            "serial": None,
            "firmware": None,
            "rssi": None,
            "last_error": None,
            "last_command": None,
            "address": None,       # Bluetooth address of the controller last found
            "paused": False,       # disconnected on purpose: no automatic reconnects
            "last_attempt": None,  # when the bridge last tried to connect (epoch s)
        }
        self.want_name: str | None = None
        self.want_address: str | None = None
        self.default_target: tuple[str | None, str | None] = (None, None)
        self.lights: list[p.Color] | None = None  # last layout we sent
        self.lock = asyncio.Lock()
        self.show: Show | None = None  # the motion being sent step by step, if any
        self.player: asyncio.Task | None = None

    async def start(self) -> None: ...

    async def stop(self) -> None:
        self.show = None
        if self.player:
            self.player.cancel()
            with contextlib.suppress(asyncio.CancelledError):
                await self.player

    async def command(
        self, opcode: int, tail: bytes, label: str, wanted: Callable[[], bool] | None = None
    ) -> None:
        """Send a command and wait for the light to accept it.

        `wanted` marks a step of a running show: it is asked once the link is
        free, and the step is dropped if something newer has replaced the show.
        """
        raise NotImplementedError

    # -------------------------------------------- motions the bridge sends
    def _playing(self, show: Show) -> bool:
        """Whether `show` is still wanted and the lights are there to show it."""
        return self.show is show and self.state["power"] is not False and not self.state["paused"]

    async def _play(self, show: Show) -> None:
        loop = asyncio.get_running_loop()
        step, due, wait = 0, loop.time() + show.seconds, 0.0
        while self.show is show:
            if not self._playing(show):  # switched off or disconnected: carry on afterwards
                await asyncio.sleep(0.5)
                due = loop.time()
                continue
            if not self.state["connected"]:
                await asyncio.sleep(1.0)  # let BlueZ finish tearing the old link down
            await asyncio.sleep(max(0.01, due - loop.time()))
            following = (step + 1) % show.steps
            try:
                await self.command(p.OP_COLOR, show.tail(following), "paint", lambda: self._playing(show))
            except Exception as exc:
                wait = min(30.0, wait * 2 or 2.0)
                log.warning("motion step failed, trying again in %.0f s: %s", wait, exc)
                await asyncio.sleep(wait)
                due = loop.time()
                continue
            # A slow link stretches the motion instead of skipping steps.
            step, wait = following, 0.0
            due = max(due + show.seconds, loop.time())

    async def refresh(self) -> dict:
        raise NotImplementedError

    async def scan(self, seconds: float) -> dict:
        """What the Bluetooth adapter hears for `seconds`, plus the adapter itself."""
        raise NotImplementedError

    def snapshot(self) -> dict:
        return {**self.state, "mock": self.mock, "lights": self.lights,
                "target": {"name": self.want_name, "address": self.want_address},
                "default_target": {"name": self.default_target[0], "address": self.default_target[1]}}

    # ------------------------------------------------- connection management
    def _forget_identity(self) -> None:
        for key in ("name", "serial", "firmware", "rssi", "segments", "power",
                    "brightness", "cloud_id", "address", "last_error"):
            self.state[key] = None

    async def reconnect(self) -> dict:
        """Drop any connection and connect again now; resumes if paused."""
        async with self.lock:
            self.state["paused"] = False
            self.state["connected"] = True
            self.state["last_error"] = None
        return self.snapshot()

    async def disconnect(self) -> dict:
        """Let go of the controller and stop reconnecting until told to."""
        async with self.lock:
            self.state["connected"] = False
            self.state["paused"] = True
        return self.snapshot()

    async def forget(self) -> bool:
        """Clear the host's cached record of the controller."""
        return True

    async def reset_adapter(self) -> None:
        """Power-cycle the host's Bluetooth adapter."""
        await asyncio.sleep(0.2)

    async def set_target(self, name: str | None, address: str | None) -> dict:
        async with self.lock:
            self.want_name, self.want_address = name, address
            self.show = None
            self._forget_identity()
            self.state["paused"] = False
        return self.snapshot()

    # ------------------------------------------------------ user actions
    async def set_power(self, on: bool) -> None:
        await self.command(p.OP_POWER_SETTINGS, p.power_tail(on), "power")
        self.state["power"] = bool(on)

    async def set_brightness(self, percent: int) -> None:
        await self.command(p.OP_POWER_SETTINGS, p.brightness_tail(percent), "brightness")
        self.state["brightness"] = max(0, min(100, int(percent)))

    async def paint(
        self,
        lights: list,
        effect: str = "static",
        speed: int = 5,
        palette_limit: int = p.MAX_PALETTE,
        brightness: int | None = None,
    ) -> None:
        segments = self.state.get("segments")
        lights = [tuple(int(c) for c in color) for color in lights]
        if segments:
            lights = (lights + [(0, 0, 0, 0, 0)] * segments)[:segments]
        show = None
        if effect in motion.STREAMED:
            if not lights:
                raise p.ProtocolError("no lights given")
            limit = max(1, min(palette_limit, p.MAX_PALETTE - 1))  # room for unlit
            show = Show(p.reduce_palette(lights, limit), speed)
        tail = show.tail(0) if show else p.color_tail(lights, effect, speed, palette_limit)
        self.show = None
        if not self.state.get("power"):
            await self.set_power(True)
            await asyncio.sleep(0.5)
        if brightness is not None:
            await self.set_brightness(brightness)
        await self.command(p.OP_COLOR, tail, "paint")
        self.lights = lights
        self.show = show
        if show:
            self.player = asyncio.create_task(self._play(show))

    async def raw(self, opcode: int, tail: bytes, brightness: int | None = None) -> None:
        """Replay a captured frame tail (used for the E22 preset library)."""
        self.show = None
        if not self.state.get("power"):
            await self.set_power(True)
            await asyncio.sleep(0.5)
        if brightness is not None:
            await self.set_brightness(brightness)
        await self.command(opcode, tail, f"preset 0x{opcode:04x}")
        self.lights = None
        self.show = None  # in case a paint finished while this one waited


class MockLight(BaseLight):
    """Stands in for a controller so the UI can be run with no hardware."""

    mock = True

    def __init__(self, segments: int = 144) -> None:
        super().__init__()
        self.state.update(
            connected=True, power=True, brightness=80, segments=segments,
            name="T8L04_MOCK", serial="T8L04MOCK0000001", firmware="mock", cloud_id=0,
            address="AA:BB:CC:00:00:01",
        )
        self.want_name = "T8L04_MOCK"
        self.default_target = ("T8L04_MOCK", None)
        self.sent: list[tuple[int, bytes]] = []

    async def command(self, opcode, tail, label, wanted=None) -> None:
        async with self.lock:
            if wanted and not wanted():
                return
            await asyncio.sleep(0.05)
            if wanted:  # not recorded: a motion would grow the list for ever
                return
            self.sent.append((opcode, tail))
            self.state["last_command"] = {"label": label, "ok": True, "at": time.time()}

    async def refresh(self) -> dict:
        return self.snapshot()

    async def scan(self, seconds: float) -> dict:
        await asyncio.sleep(min(seconds, 1.0))
        return {**sc.MOCK_ADAPTERS, "seconds": seconds,
                "devices": sc.mock_sightings().rows(self.want_name, self.want_address)}


class BleLight(BaseLight):
    def __init__(
        self,
        name: str | None = None,
        address: str | None = None,
        user_id: str = p.ZERO_USER_ID,
        scan_seconds: float = 20.0,
    ) -> None:
        super().__init__()
        self.want_name = name
        self.want_address = address
        self.default_target = (name, address)
        self.user_id = user_id
        self.initial_key = user_id[:16].encode("ascii")
        self.scan_seconds = scan_seconds
        self.client = None
        self.serial: bytes | None = None
        self.session_key: bytes | None = None
        self.seq = 1
        self.waiters: dict[int, asyncio.Future] = {}
        self.fragments: dict[tuple[int, int], dict[int, bytes]] = {}
        self.poller: asyncio.Task | None = None
        self.connected_at = 0.0
        self.wake = asyncio.Event()  # set when the link drops, to reconnect without waiting for the next poll

    # ---------------------------------------------------------- lifecycle
    async def start(self) -> None:
        self.poller = asyncio.create_task(self._poll())

    async def stop(self) -> None:
        await super().stop()
        if self.poller:
            self.poller.cancel()
            with contextlib.suppress(asyncio.CancelledError):
                await self.poller
        async with self.lock:
            await self._disconnect()

    async def _poll(self) -> None:
        while True:
            if self.state["paused"]:
                await asyncio.sleep(1.0)
                continue
            try:
                await self.refresh()
            except LightError as exc:
                log.warning("status poll failed: %s", exc)
            except Exception:
                log.exception("status poll crashed")
            # Sleep until the next poll, or until the link drops. The S4 hangs
            # up about 45 s after every connect, so reconnect straight away.
            self.wake.clear()
            with contextlib.suppress(asyncio.TimeoutError):
                await asyncio.wait_for(self.wake.wait(), POLL_SECONDS)
                await asyncio.sleep(1.0)  # let BlueZ finish tearing the old link down

    async def scan(self, seconds: float) -> dict:
        # No lock: the scan shares one discovery session with the bridge's own
        # search (see scan.ScanHub), so it never waits for a connection attempt.
        try:
            seen = await sc.listen(seconds)
        except Exception as exc:
            if sc.no_adapter(exc):
                raise LightError(sc.NO_ADAPTER) from exc
            detail = str(exc) or type(exc).__name__
            raise LightError(f"Bluetooth scan failed ({detail}).") from exc
        connected = self.client.address if self.client and self.client.is_connected else None
        info = await sc.adapters()
        rows = seen.rows(self.want_name, self.want_address, connected)
        if connected and not any(r["connected"] for r in rows):
            # A connected controller stops advertising, so add it by hand.
            rows.insert(0, {
                "address": connected.upper(), "name": self.state.get("name"),
                "rssi": None, "rssi_best": self.state.get("rssi"), "adverts": 0,
                "first_seen": None, "last_seen": None, "services": [], "manufacturers": {},
                "light": True, "target": True, "connected": True,
            })
        return {**info, "seconds": seconds, "devices": rows}

    async def reconnect(self) -> dict:
        async with self.lock:
            self.state["paused"] = False
            await self._disconnect()
            try:
                await self._connect()
            except LightError as exc:
                self.state["last_error"] = str(exc)
                raise
        return self.snapshot()

    async def disconnect(self) -> dict:
        async with self.lock:
            self.state["paused"] = True
            await self._disconnect()
            self.state["last_error"] = None
        log.info("disconnected on request; automatic reconnects paused")
        return self.snapshot()

    async def forget(self) -> bool:
        async with self.lock:
            address = self.state.get("address") or self.want_address
            if not address:
                raise LightError("The bridge has not found the controller yet, so there is "
                                 "nothing to forget. Run a scan first.")
            await self._disconnect()
            try:
                removed = await sc.forget_device(address, await sc.first_adapter())
            except sc.NoAdapter as exc:
                raise LightError(str(exc)) from exc
            except Exception as exc:
                raise LightError(f"Could not make Bluetooth forget {address} ({exc}).") from exc
        log.info("asked BlueZ to forget %s (removed=%s)", address, removed)
        return removed

    async def reset_adapter(self) -> None:
        async with self.lock:
            await self._disconnect()
            try:
                await sc.reset_adapter(await sc.first_adapter())
            except sc.NoAdapter as exc:
                raise LightError(str(exc)) from exc
            except Exception as exc:
                raise LightError(
                    f"Could not reset the Bluetooth adapter ({exc}). Try "
                    "`bluetoothctl power off` then `power on` on the host.") from exc
        log.info("Bluetooth adapter power-cycled on request")

    async def set_target(self, name: str | None, address: str | None) -> dict:
        async with self.lock:
            await self._disconnect()
            self.want_name, self.want_address = name, address
            self.show = None
            self._forget_identity()
            self.state["paused"] = False
        log.info("controller set to %s", name or address or "strongest T8L light")
        return self.snapshot()

    # --------------------------------------------------------- connection
    @property
    def ready(self) -> bool:
        return bool(self.client and self.client.is_connected and self.session_key)

    async def _find(self):
        if self.want_name or self.want_address:
            # A named controller: stop as soon as it is heard. Some go ~20 s
            # between adverts, so allow well over one interval.
            heard = {}

            def match(device, adv) -> bool:
                local = adv.local_name or device.name or ""
                if (self.want_address and device.address.lower() == self.want_address.lower()) or (
                        self.want_name and local == self.want_name):
                    heard.update(rssi=adv.rssi, name=local)
                    return True
                return False

            hit = await sc.wait_for(match, max(self.scan_seconds, TARGET_SCAN_SECONDS))
            device = hit[0] if hit else None
            if device is None:
                raise LightError(
                    f"Could not find {self.want_name or self.want_address} over Bluetooth in "
                    f"{max(self.scan_seconds, TARGET_SCAN_SECONDS):g} s. Close the eufy app, or check "
                    "the Bluetooth tab to see whether the adapter can hear it."
                )
            self.state["name"] = heard.get("name") or self.want_name
            self.state["rssi"] = heard.get("rssi")
            self.state["address"] = device.address.upper()
            return device

        found = await sc.collect(self.scan_seconds)
        best = None
        for device, adv in found.values():
            local = adv.local_name or device.name or ""
            if self.want_address and device.address.lower() != self.want_address.lower():
                continue
            if self.want_name and local != self.want_name:
                continue
            if not (self.want_name or self.want_address) and not local.upper().startswith("T8L"):
                continue
            if best is None or adv.rssi > best[1].rssi:
                best = (device, adv, local)
        if best is None:
            wanted = self.want_name or self.want_address or "a T8L light"
            raise LightError(
                f"Could not find {wanted} over Bluetooth. Close the eufy app, "
                "or move the bridge closer to the controller."
            )
        self.state["name"] = best[2]
        self.state["rssi"] = best[1].rssi
        self.state["address"] = best[0].address.upper()
        return best[0]

    async def _connect(self) -> None:
        from bleak import BleakClient

        await self._disconnect()
        self.state["last_attempt"] = time.time()
        try:
            device = await self._find()
        except LightError:
            raise
        except Exception as exc:
            if sc.no_adapter(exc):
                raise LightError(sc.NO_ADAPTER) from exc
            raise LightError(f"Bluetooth search failed ({str(exc) or type(exc).__name__}).") from exc
        self.seq = 1
        self.session_key = None
        # The controller can go ~20 s between adverts and BlueZ must hear one to
        # connect, so a 20 s timeout misses about every other attempt.
        client = BleakClient(device, disconnected_callback=self._on_disconnect, timeout=45.0)
        try:
            await client.connect()
            self.client = client
            await client.start_notify(p.CHAR_NOTIFY, self._on_notify)

            await self._send(0x0001, b"", type_value=1)
            await asyncio.sleep(STEP_DELAY)
            info = await self._request(0x0029, b"", type_value=1, encrypted=False)
            fields = p.tlvs(info[1:])
            serial = fields.get(0xA4, b"")
            if info[:1] != b"\x00" or len(serial) != 16:
                raise LightError("The light did not report its serial number.")
            self.serial = serial
            self.state["serial"] = serial.decode("ascii", "replace")
            self.state["firmware"] = fields.get(0xA3, b"").decode("ascii", "replace") or None

            capabilities = bytes.fromhex("a30120a4029600")
            for opcode in (0x0003, 0x0005):
                await self._send(opcode, capabilities, type_value=1)
                await asyncio.sleep(STEP_DELAY)
            reply = await self._request(
                0x0022, bytes.fromhex("a304e0e3ffff"), type_value=1, encrypted=True, timeout=6.0
            )
            marker = reply.find(b"\xa1\x10")
            if marker < 0 or len(reply) < marker + 18:
                raise LightError("The light did not hand out a session key.")
            self.session_key = reply[marker + 2 : marker + 18]
            self.connected_at = time.monotonic()
            self.state["connected"] = True
            self.state["last_error"] = None
            log.info("connected to %s (%s)", self.state["name"], self.state["serial"])
        except LightError:
            await self._disconnect()
            raise
        except Exception as exc:
            await self._disconnect()
            detail = str(exc) or type(exc).__name__
            raise LightError(
                f"Bluetooth connection failed ({detail}). The eufy app may be holding the "
                "connection, or the signal is weaker than -80 dBm (see the Bluetooth tab)."
            ) from exc

    def _on_disconnect(self, _client) -> None:
        if self.state["connected"]:  # still marked connected: we did not ask for this
            lasted = time.monotonic() - self.connected_at
            log.warning("Bluetooth link to %s dropped after %.0f s", self.state.get("name"), lasted)
            # A link that dies at once points at a real fault; leave that to
            # the ordinary poll so the bridge does not hammer the controller.
            if lasted >= 10 and not self.state["paused"]:
                self.wake.set()
        self.session_key = None
        self.state["connected"] = False

    async def _disconnect(self) -> None:
        client, self.client = self.client, None
        self.session_key = None
        self.state["connected"] = False
        for future in self.waiters.values():
            if not future.done():
                future.cancel()
        self.waiters.clear()
        if client is not None:
            with contextlib.suppress(Exception):
                await client.disconnect()

    # -------------------------------------------------------------- wire
    def _next_seq(self) -> int:
        value = self.seq
        self.seq = 1 if self.seq >= 0xFFFF else self.seq + 1
        return value

    async def _send(
        self, opcode: int, tail: bytes, *, type_value: int, encrypted: bool = False
    ) -> None:
        if self.client is None or not self.client.is_connected:
            raise LightError("Bluetooth is not connected.")
        payload = p.envelope(self.user_id) + tail
        if encrypted:
            payload = p.encrypt(self.session_key or self.initial_key, self.serial, payload)
            opcode |= p.FLAG_ENCRYPTED
        for packet in p.frames(self._next_seq(), type_value, opcode, payload):
            await self.client.write_gatt_char(p.CHAR_WRITE, packet, response=False)
            await asyncio.sleep(0.03)

    async def _request(
        self,
        opcode: int,
        tail: bytes,
        *,
        type_value: int,
        encrypted: bool,
        timeout: float = ACK_TIMEOUT,
    ) -> bytes:
        ack = opcode | p.ACK_BIT
        future = asyncio.get_running_loop().create_future()
        self.waiters[ack] = future
        try:
            await self._send(opcode, tail, type_value=type_value, encrypted=encrypted)
            return await asyncio.wait_for(future, timeout)
        except asyncio.TimeoutError as exc:
            raise LightError(f"The light did not answer command 0x{opcode:04x}.") from exc
        finally:
            self.waiters.pop(ack, None)

    def _on_notify(self, _sender, data: bytearray) -> None:
        raw = bytes(data)
        if len(raw) < 10 or raw[:2] != b"\xff\x09":
            return
        seq = struct.unpack("<H", raw[4:6])[0]
        opcode = struct.unpack(">H", raw[7:9])[0]
        body = raw[9:-1]
        if opcode & p.FLAG_SPLIT:
            number, total = body[0] >> 4, body[0] & 0x0F
            parts = self.fragments.setdefault((seq, opcode), {})
            parts[number] = body[1:]
            if len(parts) < total:
                return
            body = b"".join(parts[i] for i in sorted(parts))
            del self.fragments[(seq, opcode)]
            opcode &= ~p.FLAG_SPLIT
        if opcode & p.FLAG_ENCRYPTED:
            opcode &= ~p.FLAG_ENCRYPTED
            plain = None
            for key in (self.session_key, self.initial_key):
                if key is None or self.serial is None:
                    continue
                try:
                    plain = p.decrypt(key, self.serial, body)
                    break
                except p.ProtocolError:
                    continue
            if plain is None:
                log.debug("undecryptable 0x%04x: %s", opcode, raw.hex())
                return
            body = plain
        log.debug("<- 0x%04x %s", opcode, body.hex())
        if opcode == 0x0204:  # pushed after any change, whoever made it
            self.state.update(p.parse_state(body))
            return
        future = self.waiters.get(opcode)
        if future and not future.done():
            future.set_result(body)

    # ----------------------------------------------------------- commands
    async def command(self, opcode, tail, label, wanted=None) -> None:
        async with self.lock:
            if wanted and not wanted():
                return
            if self.state["paused"]:
                raise LightError("The bridge is disconnected on purpose. Press Connect on the Bluetooth tab.")
            last: Exception | None = None
            for attempt in range(2):
                try:
                    if not self.ready:
                        await self._connect()
                    reply = await self._request(opcode, tail, type_value=2, encrypted=True)
                    if reply[:1] != b"\x00":
                        self.state["last_command"] = {
                            "label": label, "ok": False, "at": time.time(),
                            "detail": reply.hex(),
                        }
                        raise LightError(
                            f"The light rejected the {label} command (reply {reply.hex()})."
                        )
                    if not wanted:  # the steps of a motion are not worth reporting
                        self.state["last_command"] = {"label": label, "ok": True, "at": time.time()}
                    self.state["last_error"] = None
                    return
                except LightError as exc:
                    last = exc
                    if "rejected" in str(exc):
                        break
                    await self._disconnect()
            self.state["last_error"] = str(last)
            raise last

    async def refresh(self) -> dict:
        async with self.lock:
            if self.state["paused"]:
                raise LightError("The bridge is disconnected on purpose. Press Connect on the Bluetooth tab.")
            try:
                if not self.ready:
                    await self._connect()
                reply = await self._request(p.OP_STATUS, p.status_tail(), type_value=2, encrypted=True)
                if reply[:1] == b"\x00":
                    self.state.update(p.parse_state(reply[1:]))
                self.state["last_error"] = None
            except LightError as exc:
                self.state["last_error"] = str(exc)
                await self._disconnect()
                raise
        return self.snapshot()

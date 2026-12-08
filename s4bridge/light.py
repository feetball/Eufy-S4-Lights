"""Connection to one light controller: real (Bluetooth) or simulated."""
from __future__ import annotations

import asyncio
import contextlib
import logging
import struct
import time

from . import protocol as p
from . import scan as sc

log = logging.getLogger("s4bridge.light")

STEP_DELAY = 0.15
ACK_TIMEOUT = 5.0
POLL_SECONDS = 30.0
TARGET_SCAN_SECONDS = 45.0


class LightError(Exception):
    """Something went wrong talking to the light; the message is for the UI."""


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
        }
        self.lights: list[p.Color] | None = None  # last layout we sent
        self.lock = asyncio.Lock()

    async def start(self) -> None: ...
    async def stop(self) -> None: ...

    async def command(self, opcode: int, tail: bytes, label: str) -> None:
        raise NotImplementedError

    async def refresh(self) -> dict:
        raise NotImplementedError

    async def scan(self, seconds: float) -> dict:
        """What the Bluetooth adapter hears for `seconds`, plus the adapter itself."""
        raise NotImplementedError

    def snapshot(self) -> dict:
        return {**self.state, "mock": self.mock, "lights": self.lights}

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
        tail = p.color_tail(lights, effect, speed, palette_limit)
        if not self.state.get("power"):
            await self.set_power(True)
            await asyncio.sleep(0.5)
        if brightness is not None:
            await self.set_brightness(brightness)
        await self.command(p.OP_COLOR, tail, "paint")
        self.lights = lights

    async def raw(self, opcode: int, tail: bytes, brightness: int | None = None) -> None:
        """Replay a captured frame tail (used for the E22 preset library)."""
        if not self.state.get("power"):
            await self.set_power(True)
            await asyncio.sleep(0.5)
        if brightness is not None:
            await self.set_brightness(brightness)
        await self.command(opcode, tail, f"preset 0x{opcode:04x}")
        self.lights = None


class MockLight(BaseLight):
    """Stands in for a controller so the UI can be run with no hardware."""

    mock = True

    def __init__(self, segments: int = 144) -> None:
        super().__init__()
        self.state.update(
            connected=True, power=True, brightness=80, segments=segments,
            name="T8L04_MOCK", serial="T8L04MOCK0000001", firmware="mock", cloud_id=0,
        )
        self.sent: list[tuple[int, bytes]] = []

    async def command(self, opcode: int, tail: bytes, label: str) -> None:
        async with self.lock:
            await asyncio.sleep(0.05)
            self.sent.append((opcode, tail))
            self.state["last_command"] = {"label": label, "ok": True, "at": time.time()}

    async def refresh(self) -> dict:
        return self.snapshot()

    async def scan(self, seconds: float) -> dict:
        await asyncio.sleep(min(seconds, 1.0))
        return {**sc.MOCK_ADAPTERS, "seconds": seconds,
                "devices": sc.mock_sightings().rows(want_name="T8L04_MOCK")}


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

    # ---------------------------------------------------------- lifecycle
    async def start(self) -> None:
        self.poller = asyncio.create_task(self._poll())

    async def stop(self) -> None:
        if self.poller:
            self.poller.cancel()
            with contextlib.suppress(asyncio.CancelledError):
                await self.poller
        async with self.lock:
            await self._disconnect()

    async def _poll(self) -> None:
        while True:
            try:
                await self.refresh()
            except LightError as exc:
                log.warning("status poll failed: %s", exc)
            except Exception:
                log.exception("status poll crashed")
            await asyncio.sleep(POLL_SECONDS)

    async def scan(self, seconds: float) -> dict:
        # Hold the lock so this never overlaps the bridge's own search for the
        # controller; BlueZ allows one discovery per client at a time.
        async with self.lock:
            connected = self.client.address if self.client and self.client.is_connected else None
            try:
                seen = await sc.listen(seconds)
            except Exception as exc:
                detail = str(exc) or type(exc).__name__
                raise LightError(f"Bluetooth scan failed ({detail}).") from exc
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

    # --------------------------------------------------------- connection
    @property
    def ready(self) -> bool:
        return bool(self.client and self.client.is_connected and self.session_key)

    async def _find(self):
        from bleak import BleakScanner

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

            device = await BleakScanner.find_device_by_filter(
                match, timeout=max(self.scan_seconds, TARGET_SCAN_SECONDS))
            if device is None:
                raise LightError(
                    f"Could not find {self.want_name or self.want_address} over Bluetooth in "
                    f"{max(self.scan_seconds, TARGET_SCAN_SECONDS):g} s. Close the eufy app, or check "
                    "the Bluetooth tab to see whether the adapter can hear it."
                )
            self.state["name"] = heard.get("name") or self.want_name
            self.state["rssi"] = heard.get("rssi")
            return device

        found = await BleakScanner.discover(timeout=self.scan_seconds, return_adv=True)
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
        return best[0]

    async def _connect(self) -> None:
        from bleak import BleakClient

        await self._disconnect()
        device = await self._find()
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
    async def command(self, opcode: int, tail: bytes, label: str) -> None:
        async with self.lock:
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

"""See what the Bluetooth adapter can hear: nearby devices and the adapter itself.

Used by the Bluetooth tab, `POST /api/scan` and `python -m s4bridge --scan`.
"""
from __future__ import annotations

import asyncio
import contextlib
import time
from pathlib import Path

# Advertised by the eufy light controllers seen so far (S4, E10, E22, T8C00).
LIGHT_SERVICES = {
    "0000ff09-0000-1000-8000-00805f9b34fb",
    "8c850001-0302-41c5-b46e-cf057c562025",
}
LIGHT_PREFIXES = ("T8L", "T8C")

MIN_SECONDS, MAX_SECONDS = 3.0, 60.0


def clamp_seconds(value) -> float:
    try:
        seconds = float(value)
    except (TypeError, ValueError):
        seconds = 15.0
    return max(MIN_SECONDS, min(MAX_SECONDS, seconds))


def looks_like_light(name: str | None, services) -> bool:
    if name and name.upper().startswith(LIGHT_PREFIXES):
        return True
    return any(str(s).lower() in LIGHT_SERVICES for s in services or ())


class Sightings:
    """Every advertisement heard during one scan, merged per device."""

    def __init__(self) -> None:
        self.started = time.monotonic()
        self.devices: dict[str, dict] = {}

    def add(self, address: str, name: str | None, rssi: int | None,
            services=(), manufacturers=None, at: float | None = None) -> None:
        at = time.monotonic() if at is None else at
        key = address.upper()
        entry = self.devices.get(key)
        if entry is None:
            entry = self.devices[key] = {
                "address": key, "name": None, "rssi": None, "rssi_best": None,
                "adverts": 0, "first_seen": round(at - self.started, 1), "last_seen": None,
                "services": [], "manufacturers": {},
            }
        entry["adverts"] += 1
        entry["last_seen"] = round(at - self.started, 1)
        if name:
            entry["name"] = name
        if rssi is not None and rssi > -127:
            entry["rssi"] = rssi
            if entry["rssi_best"] is None or rssi > entry["rssi_best"]:
                entry["rssi_best"] = rssi
        for uuid in services or ():
            uuid = str(uuid).lower()
            if uuid not in entry["services"]:
                entry["services"].append(uuid)
        for company, data in (manufacturers or {}).items():
            entry["manufacturers"][f"0x{int(company):04x}"] = bytes(data).hex()

    def rows(self, want_name: str | None = None, want_address: str | None = None,
             connected_address: str | None = None) -> list[dict]:
        out = []
        for entry in self.devices.values():
            row = dict(entry)
            row["light"] = looks_like_light(row["name"], row["services"])
            row["target"] = bool(
                (want_name and row["name"] == want_name)
                or (want_address and row["address"] == want_address.upper())
            )
            row["connected"] = bool(connected_address and row["address"] == connected_address.upper())
            out.append(row)
        out.sort(key=lambda r: (not r["target"], not r["light"], r["name"] is None,
                                -(r["rssi_best"] if r["rssi_best"] is not None else -999)))
        return out


class ScanHub:
    """One shared BlueZ discovery session for everything in this process.

    BlueZ lets a client run only one discovery at a time ("Operation already
    in progress"), so the bridge's search for its controller and a scan from
    the Bluetooth tab both subscribe here instead of starting their own.
    """

    def __init__(self) -> None:
        self.listeners: set = set()
        self.scanner = None
        self.lock = asyncio.Lock()

    def _dispatch(self, device, adv) -> None:
        for callback in list(self.listeners):
            try:
                callback(device, adv)
            except Exception:  # one bad listener must not stop the others
                pass

    @contextlib.asynccontextmanager
    async def subscribe(self, callback):
        from bleak import BleakScanner

        async with self.lock:
            if self.scanner is None:
                scanner = BleakScanner(self._dispatch)
                await scanner.start()
                self.scanner = scanner
            self.listeners.add(callback)
        try:
            yield
        finally:
            async with self.lock:
                self.listeners.discard(callback)
                if not self.listeners and self.scanner is not None:
                    scanner, self.scanner = self.scanner, None
                    with contextlib.suppress(Exception):
                        await scanner.stop()


HUB = ScanHub()


async def listen(seconds: float, hub: ScanHub = HUB) -> Sightings:
    """Scan for `seconds`, keeping every advertisement (not just the last)."""
    seen = Sightings()

    def on_advert(device, adv) -> None:
        seen.add(device.address, adv.local_name or device.name, adv.rssi,
                 adv.service_uuids, adv.manufacturer_data)

    async with hub.subscribe(on_advert):
        await asyncio.sleep(seconds)
    return seen


async def wait_for(match, timeout: float, hub: ScanHub = HUB):
    """First (device, adv) for which `match(device, adv)` is true, or None."""
    loop = asyncio.get_running_loop()
    found: asyncio.Future = loop.create_future()

    def on_advert(device, adv) -> None:
        if not found.done() and match(device, adv):
            found.set_result((device, adv))

    async with hub.subscribe(on_advert):
        try:
            return await asyncio.wait_for(found, timeout)
        except asyncio.TimeoutError:
            return None


async def collect(seconds: float, hub: ScanHub = HUB) -> dict:
    """Latest (device, adv) per address heard in `seconds`."""
    heard: dict = {}

    def on_advert(device, adv) -> None:
        heard[device.address] = (device, adv)

    async with hub.subscribe(on_advert):
        await asyncio.sleep(seconds)
    return heard


def _usb_details(hci: str) -> dict:
    """USB vendor/product of an adapter, read from sysfs when it is visible."""
    base = Path("/sys/class/bluetooth") / hci / "device" / ".."
    out = {}
    for key in ("manufacturer", "product", "idVendor", "idProduct"):
        try:
            out[key] = (base / key).read_text(encoding="utf-8", errors="replace").strip()
        except OSError:
            pass
    if "idVendor" in out and "idProduct" in out:
        out["usb_id"] = f"{out.pop('idVendor')}:{out.pop('idProduct')}"
    return out


async def adapters() -> dict:
    """The host's Bluetooth adapters as BlueZ reports them over D-Bus."""
    try:
        from dbus_fast import BusType
        from dbus_fast.aio import MessageBus

        bus = await asyncio.wait_for(MessageBus(bus_type=BusType.SYSTEM).connect(), 5)
        try:
            intro = await bus.introspect("org.bluez", "/")
            manager = bus.get_proxy_object("org.bluez", "/", intro).get_interface(
                "org.freedesktop.DBus.ObjectManager")
            objects = await manager.call_get_managed_objects()
        finally:
            bus.disconnect()
    except Exception as exc:  # no bus, no BlueZ, AppArmor, ...
        return {"adapters": [], "error": f"Could not ask BlueZ about adapters ({exc or type(exc).__name__})."}

    found = []
    for path, interfaces in sorted(objects.items()):
        props = interfaces.get("org.bluez.Adapter1")
        if not props:
            continue
        value = lambda key: props[key].value if key in props else None  # noqa: E731
        hci = path.rsplit("/", 1)[-1]
        found.append({
            "id": hci,
            "address": value("Address"),
            "name": value("Alias") or value("Name"),
            "powered": value("Powered"),
            "discovering": value("Discovering"),
            **_usb_details(hci),
        })
    return {"adapters": found, "error": None if found else "BlueZ reports no Bluetooth adapter."}


async def _bluez_call(fn):
    """Run `fn(bus)` on a fresh system-bus connection, closing it afterwards."""
    from dbus_fast import BusType
    from dbus_fast.aio import MessageBus

    bus = await asyncio.wait_for(MessageBus(bus_type=BusType.SYSTEM).connect(), 5)
    try:
        return await fn(bus)
    finally:
        bus.disconnect()


async def _interface(bus, path: str, name: str):
    intro = await bus.introspect("org.bluez", path)
    return bus.get_proxy_object("org.bluez", path, intro).get_interface(name)


async def reset_adapter(hci: str = "hci0") -> None:
    """Power the adapter off and on again, as `bluetoothctl power off/on` does."""
    from dbus_fast import Variant

    async def run(bus):
        props = await _interface(bus, f"/org/bluez/{hci}", "org.freedesktop.DBus.Properties")
        await props.call_set("org.bluez.Adapter1", "Powered", Variant("b", False))
        await asyncio.sleep(1.5)
        await props.call_set("org.bluez.Adapter1", "Powered", Variant("b", True))
        await asyncio.sleep(1.5)

    await _bluez_call(run)


async def forget_device(address: str, hci: str = "hci0") -> bool:
    """Drop BlueZ's cached record of a device (like `bluetoothctl remove`)."""
    path = f"/org/bluez/{hci}/dev_" + address.upper().replace(":", "_")

    async def run(bus):
        adapter = await _interface(bus, f"/org/bluez/{hci}", "org.bluez.Adapter1")
        try:
            await adapter.call_remove_device(path)
        except Exception as exc:  # DoesNotExist: nothing cached, which is fine
            if "DoesNotExist" in type(exc).__name__ or "does not exist" in str(exc).lower():
                return False
            raise
        return True

    return await _bluez_call(run)


NO_ADAPTER = "No Bluetooth adapter found. Is the dongle plugged in? Check `lsusb` on the host."


class NoAdapter(Exception):
    pass


def no_adapter(exc: BaseException) -> bool:
    text = f"{type(exc).__name__} {exc}"
    return "NotAvailable" in text or "No Bluetooth adapters" in text


async def first_adapter() -> str:
    info = await adapters()
    if not info["adapters"]:
        raise NoAdapter(NO_ADAPTER)
    return info["adapters"][0]["id"]


MOCK_ADAPTERS = {"adapters": [{
    "id": "hci0", "address": "00:00:00:00:00:00", "name": "mock-adapter",
    "powered": True, "discovering": False, "product": "Simulated adapter", "usb_id": "0000:0000",
}], "error": None}


def mock_sightings() -> Sightings:
    seen = Sightings()
    seen.add("AA:BB:CC:00:00:01", "T8L04_MOCK", -68, ["0000ff09-0000-1000-8000-00805f9b34fb"],
             {0xFFFF: b"\x01"}, at=seen.started + 1.2)
    seen.add("AA:BB:CC:00:00:02", "Living room TV", -55, [], {0x0075: b"\x42"}, at=seen.started + 0.4)
    seen.add("AA:BB:CC:00:00:03", None, -88, [], {0x004C: b"\x10\x05"}, at=seen.started + 2.0)
    return seen

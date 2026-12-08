"""Command line: python -m s4bridge"""
from __future__ import annotations

import argparse
import asyncio
import logging
import os
from pathlib import Path

from aiohttp import web

from . import __version__
from . import scan as sc
from .light import BleLight, MockLight
from .protocol import ZERO_USER_ID
from .server import build_app
from .store import Store


def print_scan(result: dict) -> None:
    for a in result.get("adapters") or []:
        usb = " ".join(x for x in (a.get("manufacturer"), a.get("product"), a.get("usb_id")) if x)
        print(f"Adapter {a['id']}  {a['address']}  {'powered' if a['powered'] else 'OFF'}"
              + (f"  ({usb})" if usb else ""))
    if result.get("error"):
        print(result["error"])
    devices = result["devices"]
    print(f"\nHeard {len(devices)} device(s) in {result['seconds']:g} s:\n")
    print(f"{'ADDRESS':<18} {'RSSI':>5} {'BEST':>5} {'SEEN':>5}  NAME / NOTES")
    for d in devices:
        notes = [n for n, on in (("LIGHT?", d["light"]), ("CONFIGURED", d["target"]),
                                 ("CONNECTED", d["connected"])) if on]
        rssi = lambda v: "" if v is None else str(v)  # noqa: E731
        print(f"{d['address']:<18} {rssi(d['rssi']):>5} {rssi(d['rssi_best']):>5} {d['adverts']:>5}  "
              f"{d['name'] or '-'}" + (f"   [{', '.join(notes)}]" if notes else ""))
    print("\nRSSI in dBm: -80 or better is usable. A light controller advertises rarely,"
          "\nso scan for 30 s or more if it does not show up. SEEN counts updates from\nBlueZ, which drops repeats, so it is lower than the real advert rate.")


def main() -> None:
    parser = argparse.ArgumentParser(
        prog="s4bridge",
        description="Local Bluetooth bridge and web UI for eufy Permanent Outdoor Lights S4.",
    )
    env = os.environ.get
    parser.add_argument("--name", default=env("S4_NAME") or None,
                        help="Bluetooth name of the controller, e.g. T8L04_1A2B "
                             "(default: strongest T8L light in range) [env S4_NAME]")
    parser.add_argument("--address", default=env("S4_ADDRESS") or None,
                        help="Bluetooth address instead of a name [env S4_ADDRESS]")
    parser.add_argument("--host", default=env("S4_HOST", "0.0.0.0"),
                        help="address to serve on (default: all) [env S4_HOST]")
    parser.add_argument("--port", type=int, default=int(env("S4_PORT", "8734")),
                        help="[env S4_PORT]")
    parser.add_argument("--data",
                        default=env("S4_DATA") or str(Path.home() / ".s4bridge" / "data.json"),
                        help="where scenes and schedules are kept [env S4_DATA]")
    parser.add_argument("--user-id", default=env("S4_USER_ID", ZERO_USER_ID),
                        help="40-character eufy user id, only if the light refuses the default")
    parser.add_argument("--mock", action="store_true", default=env("S4_MOCK") == "1",
                        help="simulate a light (no Bluetooth) [env S4_MOCK=1]")
    parser.add_argument("--mock-segments", type=int, default=144)
    parser.add_argument("--scan", type=float, metavar="SECONDS", nargs="?", const=30.0,
                        help="list what the Bluetooth adapter can hear (default 30 s) and exit")
    parser.add_argument("--debug", action="store_true")
    parser.add_argument("--version", action="version", version=__version__)
    args = parser.parse_args()
    if len(args.user_id) != 40 or not args.user_id.isascii():
        parser.error("--user-id must be 40 ASCII characters")

    logging.basicConfig(
        level=logging.DEBUG if args.debug else logging.INFO,
        format="%(asctime)s %(levelname)s %(name)s: %(message)s",
    )
    light = (
        MockLight(args.mock_segments)
        if args.mock
        else BleLight(name=args.name, address=args.address, user_id=args.user_id)
    )
    if args.scan is not None:
        print_scan(asyncio.run(light.scan(sc.clamp_seconds(args.scan))))
        return
    app = build_app(light, Store(Path(args.data)))
    web.run_app(app, host=args.host, port=args.port)


if __name__ == "__main__":
    main()

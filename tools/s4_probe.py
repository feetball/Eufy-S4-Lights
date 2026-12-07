#!/usr/bin/env python3
"""Probe a eufy Permanent Outdoor Lights S4 (T8L04) over Bluetooth LE.

Finds out whether the S4 speaks the same encrypted BLE protocol that the
community reverse-engineered for the E10 (T8L10) and E22 (T8L02), and logs
everything it sees so the differences can be worked out.

Protocol knowledge comes from https://github.com/glikely/eufy-local-ha
(PROTOCOL.md and ble.py, GPL-3.0). This script is GPL-3.0 as well.

    pip install bleak pycryptodome
    python s4_probe.py                  # read-only: scan, GATT dump, handshake, status
    python s4_probe.py --paint          # also paint a two-colour per-segment test
    python s4_probe.py --paint --count 20     # same, first 20 segments only (short frame)
    python s4_probe.py --paint --no-split     # whole strip in one long frame
    python s4_probe.py --name T8L04_1A2B
    python s4_probe.py --user-id <40-char eufy user id>   # if all-zero is refused

Close the eufy app first (or turn the phone's Bluetooth off): the controller
is expected to accept one BLE connection at a time.

Read-only by default. --paint changes what the lights show (static red on the
half nearest the controller, blue on the other half); pick any scene in the
eufy app to undo it.
"""
from __future__ import annotations

import argparse
import asyncio
import datetime
import struct
import sys
import time

from bleak import BleakClient, BleakScanner
from Crypto.Cipher import AES

SERVICE_HINT = "8c85"
CHAR_WRITE = "8c850002-0302-41c5-b46e-cf057c562025"
CHAR_NOTIFY = "8c850003-0302-41c5-b46e-cf057c562025"
ZERO_USER_ID = "0" * 40
STEP_DELAY = 0.15
# From the E22 notes: the app cuts long commands after 129 ciphertext bytes,
# and the light ignores single frames over 240 encrypted bytes.
FRAGMENT_BYTES = 129
SINGLE_FRAME_LIMIT = 224

LOG_LINES: list[str] = []


def log(text: str = "") -> None:
    print(text)
    LOG_LINES.append(text)


# ---------------------------------------------------------------- framing

def checksum(data: bytes) -> bytes:
    value = 0
    for byte in data:
        value ^= byte
    return bytes([value])


def frame(seq: int, type_value: int, opcode: int, payload: bytes) -> bytes:
    packet = (
        b"\xff\x09"
        + struct.pack("<H", len(payload) + 10)
        + struct.pack("<H", seq)
        + bytes([type_value])
        + struct.pack(">H", opcode)
        + payload
    )
    return packet + checksum(packet)


def envelope(user_id: str) -> bytes:
    return (
        b"\xa1\x04"
        + struct.pack("<I", int(time.time()))
        + b"\xa2\x28"
        + user_id.encode("ascii")
    )


def pad(data: bytes) -> bytes:
    length = 16 - len(data) % 16
    return data + bytes([length]) * length


def unpad(data: bytes) -> bytes:
    length = data[-1] if data else 0
    if not 1 <= length <= 16 or data[-length:] != bytes([length]) * length:
        raise ValueError("bad PKCS#7 padding (wrong key or IV?)")
    return data[:-length]


def tlvs(body: bytes) -> list[tuple[int, bytes]]:
    fields = []
    index = 0
    while index + 2 <= len(body):
        tag, length = body[index], body[index + 1]
        value = body[index + 2 : index + 2 + length]
        if len(value) != length:
            break
        fields.append((tag, value))
        index += 2 + length
    return fields


def show_tlvs(body: bytes, indent: str = "      ") -> None:
    for tag, value in tlvs(body):
        text = ""
        if value and all(32 <= b < 127 for b in value):
            text = f'  "{value.decode("ascii")}"'
        elif 1 <= len(value) <= 4:
            text = f"  = {int.from_bytes(value, 'little')}"
        log(f"{indent}{tag:02x} [{len(value):3d}] {value.hex()}{text}")


# ----------------------------------------------------------------- session

class Session:
    def __init__(self, client: BleakClient, user_id: str) -> None:
        self.client = client
        self.user_id = user_id
        self.initial_key = user_id[:16].encode("ascii")
        self.serial: bytes | None = None
        self.session_key: bytes | None = None
        self.seq = 1
        self.replies: dict[int, bytes] = {}
        self.event = asyncio.Event()
        self.fragments: dict[tuple[int, int], dict[int, bytes]] = {}
        self.allow_split = True

    def next_seq(self) -> int:
        value = self.seq
        self.seq = 1 if self.seq >= 0xFFFF else self.seq + 1
        return value

    def decrypt(self, ciphertext: bytes) -> bytes | None:
        if self.serial is None or len(ciphertext) % 16:
            return None
        for name, key in (("session", self.session_key), ("initial", self.initial_key)):
            if key is None:
                continue
            try:
                plain = unpad(AES.new(key, AES.MODE_CBC, iv=self.serial).decrypt(ciphertext))
            except ValueError:
                continue
            log(f"      decrypted with the {name} key: {plain.hex()}")
            return plain
        log("      could not decrypt with either key")
        return None

    def on_notify(self, _sender, data: bytearray) -> None:
        raw = bytes(data)
        log(f"  <- {raw.hex()}")
        if len(raw) < 10 or raw[:2] != b"\xff\x09":
            log("      (not an ff09 frame)")
            return
        length, seq = struct.unpack("<HH", raw[2:6])
        opcode = struct.unpack(">H", raw[7:9])[0]
        body = raw[9:-1]
        ok = checksum(raw[:-1]) == raw[-1:]
        log(
            f"      len={length} seq={seq} type={raw[6]} opcode=0x{opcode:04x} "
            f"body={len(body)}B checksum={'ok' if ok else 'BAD'}"
        )
        if opcode & 0x8000:
            # Split frame: first payload byte is <fragment no><total>.
            number, total = body[0] >> 4, body[0] & 0x0F
            parts = self.fragments.setdefault((seq, opcode), {})
            parts[number] = body[1:]
            log(f"      fragment {number} of {total}")
            if len(parts) < total:
                return
            body = b"".join(parts[i] for i in sorted(parts))
            del self.fragments[(seq, opcode)]
            opcode &= ~0x8000
        if opcode & 0x4000:
            plain = self.decrypt(body)
            opcode &= ~0x4000
            if plain is None:
                self.replies[opcode] = b""
                self.event.set()
                return
            body = plain
        self.replies[opcode] = body
        self.interpret(opcode, body)
        self.event.set()

    def interpret(self, opcode: int, body: bytes) -> None:
        if opcode == 0x0829 and body[:1] == b"\x00":
            log("      device info:")
            show_tlvs(body[1:])
            for tag, value in tlvs(body[1:]):
                if tag == 0xA4 and len(value) == 16:
                    self.serial = value
        elif opcode == 0x0822:
            marker = body.find(b"\xa1\x10")
            if marker >= 0 and len(body) >= marker + 18:
                self.session_key = body[marker + 2 : marker + 18]
                log("      SESSION KEY NEGOTIATED")
        elif opcode == 0x0204:
            log("      pushed state report:")
            show_tlvs(body)
        elif body:
            log(f"      status byte {body[0]:02x}; fields:")
            show_tlvs(body[1:])

    async def send(
        self, opcode: int, payload: bytes, *, encrypted: bool = False, type_value: int = 1
    ) -> None:
        label = f"0x{opcode:04x}"
        if encrypted:
            if self.serial is None:
                raise RuntimeError("no serial number yet, cannot encrypt")
            key = self.session_key or self.initial_key
            log(f"  -> {label} plaintext {payload.hex()}")
            payload = AES.new(key, AES.MODE_CBC, iv=self.serial).encrypt(pad(payload))
            opcode |= 0x4000
        seq = self.next_seq()
        if len(payload) <= SINGLE_FRAME_LIMIT or not self.allow_split:
            packets = [frame(seq, type_value, opcode, payload)]
        else:
            chunks = [
                payload[i : i + FRAGMENT_BYTES]
                for i in range(0, len(payload), FRAGMENT_BYTES)
            ]
            packets = [
                frame(
                    seq,
                    type_value,
                    opcode | 0x8000,
                    bytes([(n + 1) << 4 | len(chunks)]) + chunk,
                )
                for n, chunk in enumerate(chunks)
            ]
            log(f"     (split into {len(chunks)} fragments - untested on the S4)")
        for packet in packets:
            log(f"  -> {label} wire {packet.hex()}")
            await self.client.write_gatt_char(CHAR_WRITE, packet, response=False)
            await asyncio.sleep(0.05)

    async def wait_for(self, opcode: int, timeout: float = 5.0) -> bytes | None:
        deadline = time.monotonic() + timeout
        while opcode not in self.replies:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                return None
            self.event.clear()
            try:
                await asyncio.wait_for(self.event.wait(), remaining)
            except asyncio.TimeoutError:
                return None
        return self.replies.pop(opcode)


# ------------------------------------------------------------------- steps

async def find_light(name: str | None, timeout: float):
    log(f"Scanning for {timeout:.0f} s ...")
    found = await BleakScanner.discover(timeout=timeout, return_adv=True)
    candidates = []
    for device, adv in found.values():
        local = adv.local_name or device.name or ""
        uuids = [u.lower() for u in adv.service_uuids]
        eufy_like = local.upper().startswith("T8") or any(
            u.startswith(SERVICE_HINT) for u in uuids
        )
        if name and local != name and device.address != name:
            continue
        if eufy_like or name:
            candidates.append((device, adv, local))
    for device, adv, local in candidates:
        log(f"  {local or '(no name)'}  {device.address}  rssi={adv.rssi}")
        log(f"      service uuids: {adv.service_uuids}")
        for company, data in adv.manufacturer_data.items():
            log(f"      manufacturer 0x{company:04x}: {data.hex()}")
        for uuid, data in adv.service_data.items():
            log(f"      service data {uuid}: {data.hex()}")
    if not candidates:
        log("No eufy-looking device found. All named devices seen:")
        for device, adv in found.values():
            local = adv.local_name or device.name
            if local:
                log(f"  {local}  {device.address}  rssi={adv.rssi}")
        return None
    s4 = [c for c in candidates if c[2].upper().startswith("T8L04")]
    pick = (s4 or candidates)[0]
    if len(candidates) > 1:
        log(f"Several candidates; using {pick[2]} (override with --name)")
    return pick[0]


def dump_gatt(client: BleakClient) -> bool:
    log("GATT table:")
    has_write = has_notify = False
    for service in client.services:
        log(f"  service {service.uuid}")
        for char in service.characteristics:
            log(f"    char {char.uuid}  {','.join(char.properties)}")
            has_write |= char.uuid.lower() == CHAR_WRITE
            has_notify |= char.uuid.lower() == CHAR_NOTIFY
    try:
        log(f"MTU: {client.mtu_size}")
    except Exception:
        pass
    return has_write and has_notify


async def handshake(session: Session) -> bool:
    base = envelope(session.user_id)
    log("Handshake step 1/2 (unencrypted hello + device info)")
    await session.send(0x0001, base)
    await asyncio.sleep(STEP_DELAY)
    await session.send(0x0029, envelope(session.user_id))
    if await session.wait_for(0x0829) is None or session.serial is None:
        log("!! No usable 0x0829 device-info reply. The S4 differs here.")
        return False
    log(f"Serial number (AES IV): {session.serial.decode('ascii', 'replace')}")

    capabilities = bytes.fromhex("a30120a4029600")
    log("Handshake step 3/4 (capabilities)")
    for opcode in (0x0003, 0x0005):
        await session.send(opcode, envelope(session.user_id) + capabilities)
        await asyncio.sleep(STEP_DELAY)
    log("Handshake step 5 (session key request, encrypted with the initial key)")
    await session.send(
        0x0022, envelope(session.user_id) + bytes.fromhex("a304e0e3ffff"), encrypted=True
    )
    await session.wait_for(0x0822, timeout=6.0)
    if session.session_key is None:
        log("!! No session key. Try --user-id with your real eufy user id.")
        return False
    return True


async def status(session: Session) -> int | None:
    log("Status query 0x0200 (all fields)")
    await session.send(
        0x0200,
        envelope(session.user_id) + bytes.fromhex("a302ffff"),
        encrypted=True,
        type_value=2,
    )
    body = await session.wait_for(0x0A00)
    if not body or body[0] != 0:
        log("!! No good status reply.")
        return None
    for tag, value in tlvs(body[1:]):
        if tag == 0xA3:
            return int.from_bytes(value, "little")
    return None


async def paint(session: Session, segments: int, count: int | None = None) -> None:
    if count:
        segments = min(segments, count)
    half = segments // 2
    first = bytes(range(0, half))
    second = bytes(range(half, segments))
    palette = bytes([2]) + bytes([255, 0, 0, 0, 0]) + bytes([0, 0, 255, 0, 0])
    seg_map = bytes([len(first)]) + first + bytes([len(second)]) + second
    payload = (
        envelope(session.user_id)
        + bytes.fromhex("a302264e")  # effect 20006 = static
        + bytes.fromhex("a50105")
        + bytes([0xA6, len(palette)]) + palette
        + bytes([0xA7, len(seg_map)]) + seg_map
        + bytes.fromhex("a80164")
        + bytes.fromhex("a9050000000000")
        + bytes.fromhex("aa0100")
        + bytes.fromhex("ac0400000000")
        + bytes.fromhex("ae0100")
        + bytes.fromhex("b00107")
    )
    log(f"Painting segments 0-{half - 1} red and {half}-{segments - 1} blue (0x0206)")
    await session.send(0x0201, envelope(session.user_id) + bytes.fromhex("a30101"),
                       encrypted=True, type_value=2)
    await asyncio.sleep(0.5)
    await session.send(0x0206, payload, encrypted=True, type_value=2)
    ack = await session.wait_for(0x0A06)
    if ack is None:
        log("!! No 0x0A06 ack.")
    elif ack[:1] == b"\x00":
        log("Accepted. Look at the lights: is it half red, half blue?")
    else:
        log("!! Rejected: the S4 wants a different colour frame.")
    await asyncio.sleep(2.5)  # catch the pushed 0x0204 report


async def run(args: argparse.Namespace) -> None:
    log(f"eufy S4 probe, {datetime.datetime.now().isoformat(timespec='seconds')}")
    device = await find_light(args.name, args.scan)
    if device is None:
        return
    log(f"Connecting to {device.address} ...")
    async with BleakClient(device, timeout=20.0) as client:
        same_gatt = dump_gatt(client)
        if not same_gatt:
            log("!! The E10/E22 command characteristics are not here.")
            log("   The S4 uses a different BLE layout; send me this log.")
            return
        session = Session(client, args.user_id)
        await client.start_notify(CHAR_NOTIFY, session.on_notify)
        if not await handshake(session):
            return
        segments = await status(session)
        log(f"Segment count reported: {segments}")
        if args.paint:
            if not segments or segments > 250:
                log("!! No sensible segment count; not painting.")
            else:
                session.allow_split = not args.no_split
                await paint(session, segments, args.count)
        await asyncio.sleep(1.0)
    log("Done.")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--name", help="advertised name or address to use")
    parser.add_argument("--user-id", default=ZERO_USER_ID, help="40-character eufy user id")
    parser.add_argument("--scan", type=float, default=10.0, help="scan seconds")
    parser.add_argument("--paint", action="store_true", help="paint a two-colour test")
    parser.add_argument("--count", type=int, help="with --paint: only use the first N segments")
    parser.add_argument("--no-split", action="store_true",
                        help="with --paint: send one long frame instead of fragments")
    parser.add_argument("--log", default="s4_probe_log.txt", help="log file to write")
    args = parser.parse_args()
    if len(args.user_id) != 40 or not args.user_id.isascii():
        sys.exit("--user-id must be 40 ASCII characters")
    try:
        asyncio.run(run(args))
    except Exception as exc:  # keep the log even when BLE falls over
        log(f"!! {type(exc).__name__}: {exc}")
    finally:
        with open(args.log, "w", encoding="utf-8") as handle:
            handle.write("\n".join(LOG_LINES) + "\n")
        print(f"\nLog saved to {args.log}")


if __name__ == "__main__":
    main()

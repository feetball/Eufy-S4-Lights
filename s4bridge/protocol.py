"""Wire protocol of eufy T8L-series light controllers (BLE).

Framing, encryption and command layouts follow the notes in
https://github.com/glikely/eufy-local-ha (PROTOCOL.md, GPL-3.0), confirmed on
an S4 (T8L04, firmware v3.0.7.9) for the handshake, status query, split
frames and the 0x0206 per-segment colour frame.
"""
from __future__ import annotations

import struct
import time

from Crypto.Cipher import AES

CHAR_WRITE = "8c850002-0302-41c5-b46e-cf057c562025"
CHAR_NOTIFY = "8c850003-0302-41c5-b46e-cf057c562025"
ZERO_USER_ID = "0" * 40

# The app cuts long commands after 129 ciphertext bytes; lights ignore single
# frames much over 240 encrypted bytes.
FRAGMENT_BYTES = 129
SINGLE_FRAME_LIMIT = 224

OP_POWER_SETTINGS = 0x0201
OP_STATUS = 0x0200
OP_COLOR = 0x0206
OP_ANIMATION = 0x020D
FLAG_ENCRYPTED = 0x4000
FLAG_SPLIT = 0x8000
ACK_BIT = 0x0800

# Built-in effects of the 0x0206 frame (a3, u16 LE).
EFFECTS = {
    "static": 20006,
    "chase": 20000,
    "chase_reverse": 20001,
    "swap": 20002,
    "fade": 20003,
    "flash": 20004,
    "breathe": 20005,
}
MAX_SPEED = 10
# a6 is one length byte: 1 count byte + 5 bytes per colour.
MAX_PALETTE = 50

Color = tuple[int, int, int, int, int]  # R, G, B, warm white, cool white


class ProtocolError(Exception):
    pass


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


def frames(seq: int, type_value: int, opcode: int, payload: bytes) -> list[bytes]:
    """One frame, or several split frames sharing a sequence number."""
    if len(payload) <= SINGLE_FRAME_LIMIT:
        return [frame(seq, type_value, opcode, payload)]
    chunks = [payload[i : i + FRAGMENT_BYTES] for i in range(0, len(payload), FRAGMENT_BYTES)]
    if len(chunks) > 15:
        raise ProtocolError("command too long to split")
    return [
        frame(seq, type_value, opcode | FLAG_SPLIT, bytes([(n + 1) << 4 | len(chunks)]) + chunk)
        for n, chunk in enumerate(chunks)
    ]


def envelope(user_id: str = ZERO_USER_ID) -> bytes:
    return b"\xa1\x04" + struct.pack("<I", int(time.time())) + b"\xa2\x28" + user_id.encode("ascii")


def pad(data: bytes) -> bytes:
    length = 16 - len(data) % 16
    return data + bytes([length]) * length


def unpad(data: bytes) -> bytes:
    length = data[-1] if data else 0
    if not 1 <= length <= 16 or data[-length:] != bytes([length]) * length:
        raise ProtocolError("bad padding (wrong key or serial?)")
    return data[:-length]


def encrypt(key: bytes, serial: bytes, plaintext: bytes) -> bytes:
    return AES.new(key, AES.MODE_CBC, iv=serial).encrypt(pad(plaintext))


def decrypt(key: bytes, serial: bytes, ciphertext: bytes) -> bytes:
    if not ciphertext or len(ciphertext) % 16:
        raise ProtocolError("ciphertext is not a whole number of blocks")
    return unpad(AES.new(key, AES.MODE_CBC, iv=serial).decrypt(ciphertext))


def tlvs(body: bytes) -> dict[int, bytes]:
    fields: dict[int, bytes] = {}
    index = 0
    while index + 2 <= len(body):
        tag, length = body[index], body[index + 1]
        value = body[index + 2 : index + 2 + length]
        if len(value) != length:
            break
        fields[tag] = value
        index += 2 + length
    return fields


def tlv(tag: int, value: bytes) -> bytes:
    if len(value) > 255:
        raise ProtocolError(f"field {tag:02x} is too long ({len(value)} bytes)")
    return bytes([tag, len(value)]) + value


def parse_state(body: bytes) -> dict:
    """Fields of a 0x0A00 status reply or a pushed 0x0204 report."""
    fields = tlvs(body)
    number = lambda tag: int.from_bytes(fields[tag], "little")  # noqa: E731
    state: dict = {}
    if 0xA1 in fields:
        state["power"] = number(0xA1) != 0
    if 0xA2 in fields:
        state["brightness"] = number(0xA2)
    if 0xA3 in fields:
        state["segments"] = number(0xA3)
    if 0xA6 in fields and len(fields[0xA6]) <= 4:
        state["cloud_id"] = number(0xA6)
    return state


# ------------------------------------------------------------ command tails

def power_tail(on: bool) -> bytes:
    return tlv(0xA3, bytes([1 if on else 0]))


def brightness_tail(percent: int) -> bytes:
    return tlv(0xA4, bytes([max(0, min(100, int(percent)))]))


def status_tail() -> bytes:
    return bytes.fromhex("a302ffff")


def _distance(a: Color, b: Color) -> int:
    return sum((x - y) ** 2 for x, y in zip(a, b))


def reduce_palette(lights: list[Color], limit: int) -> list[Color]:
    """Merge the closest colours until at most `limit` distinct ones remain."""
    counts: dict[Color, int] = {}
    for color in lights:
        counts[color] = counts.get(color, 0) + 1
    mapping = {color: color for color in counts}
    while len(counts) > limit:
        colors = list(counts)
        best = None
        for i, a in enumerate(colors):
            for b in colors[i + 1 :]:
                d = _distance(a, b)
                if best is None or d < best[0]:
                    best = (d, a, b)
        _, a, b = best
        keep, drop = (a, b) if counts[a] >= counts[b] else (b, a)
        total = counts[keep] + counts[drop]
        merged = tuple(
            round((keep[i] * counts[keep] + drop[i] * counts[drop]) / total) for i in range(5)
        )
        del counts[keep], counts[drop]
        counts[merged] = counts.get(merged, 0) + total
        for source, target in mapping.items():
            if target in (keep, drop):
                mapping[source] = merged
    return [mapping[color] for color in lights]


def color_tail(
    lights: list[Color],
    effect: str = "static",
    speed: int = 5,
    palette_limit: int = MAX_PALETTE,
) -> bytes:
    """0x0206: one colour per light, numbered from the controller end.

    The frame carries a palette (a6) and, per palette colour, the list of
    segments that show it (a7). Every light is listed, dark ones as black.
    """
    if not lights:
        raise ProtocolError("no lights given")
    if len(lights) > 200:
        raise ProtocolError("too many lights for one colour frame")
    if effect not in EFFECTS:
        raise ProtocolError(f"unknown effect {effect!r}")
    cleaned: list[Color] = []
    for color in lights:
        if len(color) != 5 or any(not 0 <= int(c) <= 255 for c in color):
            raise ProtocolError("each light needs five 0-255 channels (R, G, B, warm, cool)")
        cleaned.append(tuple(int(c) for c in color))
    limit = max(1, min(palette_limit, MAX_PALETTE, 255 - len(cleaned)))
    cleaned = reduce_palette(cleaned, limit)

    groups: dict[Color, list[int]] = {}
    for index, color in enumerate(cleaned):
        groups.setdefault(color, []).append(index)
    palette = bytes([len(groups)]) + b"".join(bytes(color) for color in groups)
    seg_map = b"".join(bytes([len(members)]) + bytes(members) for members in groups.values())
    return (
        tlv(0xA3, struct.pack("<H", EFFECTS[effect]))
        + tlv(0xA5, bytes([max(1, min(MAX_SPEED, int(speed)))]))
        + tlv(0xA6, palette)
        + tlv(0xA7, seg_map)
        + bytes.fromhex("a80164a9050000000000aa0100ac0400000000ae0100b00107")
    )

#include "protocol.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "aes_cbc.h"

namespace proto {

const Effect EFFECTS[] = {
    {"static", 20006}, {"chase", 20000}, {"chase_reverse", 20001}, {"swap", 20002},
    {"fade", 20003},   {"flash", 20004}, {"breathe", 20005},
};
const size_t EFFECT_COUNT = sizeof(EFFECTS) / sizeof(EFFECTS[0]);

int effectCode(const std::string& name) {
  for (size_t i = 0; i < EFFECT_COUNT; i++) {
    if (name == EFFECTS[i].name) return EFFECTS[i].code;
  }
  return -1;
}

uint8_t checksum(const uint8_t* data, size_t length) {
  uint8_t value = 0;
  for (size_t i = 0; i < length; i++) value ^= data[i];
  return value;
}

Bytes frame(uint16_t seq, uint8_t type, uint16_t opcode, const Bytes& payload) {
  const size_t total = payload.size() + FRAME_OVERHEAD;
  Bytes packet;
  packet.reserve(total);
  packet.push_back(0xFF);
  packet.push_back(0x09);
  packet.push_back(total & 0xFF);
  packet.push_back((total >> 8) & 0xFF);
  packet.push_back(seq & 0xFF);
  packet.push_back(seq >> 8);
  packet.push_back(type);
  packet.push_back(opcode >> 8);  // opcode is big-endian
  packet.push_back(opcode & 0xFF);
  packet.insert(packet.end(), payload.begin(), payload.end());
  packet.push_back(checksum(packet.data(), packet.size()));
  return packet;
}

std::vector<Bytes> frames(uint16_t seq, uint8_t type, uint16_t opcode, const Bytes& payload,
                          size_t singleLimit) {
  if (payload.size() <= singleLimit) return {frame(seq, type, opcode, payload)};
  const size_t count = (payload.size() + FRAGMENT_BYTES - 1) / FRAGMENT_BYTES;
  if (count > 15) throw ProtocolError("command too long to split");
  std::vector<Bytes> out;
  for (size_t n = 0; n < count; n++) {
    Bytes part;
    part.push_back(static_cast<uint8_t>((n + 1) << 4 | count));
    const size_t start = n * FRAGMENT_BYTES;
    const size_t end = std::min(payload.size(), start + FRAGMENT_BYTES);
    part.insert(part.end(), payload.begin() + start, payload.begin() + end);
    out.push_back(frame(seq, type, opcode | FLAG_SPLIT, part));
  }
  return out;
}

Bytes envelope(const std::string& userId, uint32_t unixTime) {
  Bytes out;
  out.reserve(8 + userId.size());
  out = {0xA1, 0x04, static_cast<uint8_t>(unixTime), static_cast<uint8_t>(unixTime >> 8),
         static_cast<uint8_t>(unixTime >> 16), static_cast<uint8_t>(unixTime >> 24), 0xA2, 0x28};
  for (char c : userId) out.push_back(static_cast<uint8_t>(c));
  return out;
}

Bytes pad(const Bytes& data) {
  const uint8_t length = 16 - data.size() % 16;
  Bytes out = data;
  out.insert(out.end(), length, length);
  return out;
}

Bytes unpad(const Bytes& data) {
  const uint8_t length = data.empty() ? 0 : data.back();
  bool ok = length >= 1 && length <= 16 && data.size() >= length;
  for (size_t i = 0; ok && i < length; i++) ok = data[data.size() - 1 - i] == length;
  if (!ok) throw ProtocolError("bad padding (wrong key or serial?)");
  return Bytes(data.begin(), data.end() - length);
}

Bytes encrypt(const uint8_t key[16], const uint8_t iv[16], const Bytes& plaintext) {
  Bytes in = pad(plaintext);
  Bytes out(in.size());
  if (!aes128_cbc(true, key, iv, in.data(), out.data(), in.size())) throw ProtocolError("encryption failed");
  return out;
}

Bytes decrypt(const uint8_t key[16], const uint8_t iv[16], const Bytes& ciphertext) {
  if (ciphertext.empty() || ciphertext.size() % 16) {
    throw ProtocolError("ciphertext is not a whole number of blocks");
  }
  Bytes out(ciphertext.size());
  if (!aes128_cbc(false, key, iv, ciphertext.data(), out.data(), ciphertext.size())) {
    throw ProtocolError("decryption failed");
  }
  return unpad(out);
}

std::map<uint8_t, Bytes> tlvs(const uint8_t* body, size_t length) {
  std::map<uint8_t, Bytes> fields;
  size_t index = 0;
  while (index + 2 <= length) {
    const uint8_t tag = body[index], size = body[index + 1];
    if (index + 2 + size > length) break;
    fields[tag] = Bytes(body + index + 2, body + index + 2 + size);
    index += 2 + size;
  }
  return fields;
}

Bytes tlv(uint8_t tag, const Bytes& value) {
  if (value.size() > 255) {
    char message[64];
    snprintf(message, sizeof(message), "field %02x is too long (%u bytes)", tag,
             static_cast<unsigned>(value.size()));
    throw ProtocolError(message);
  }
  Bytes out = {tag, static_cast<uint8_t>(value.size())};
  out.insert(out.end(), value.begin(), value.end());
  return out;
}

static unsigned long long littleEndian(const Bytes& value) {
  unsigned long long number = 0;
  for (size_t i = 0; i < value.size() && i < 8; i++) number |= static_cast<unsigned long long>(value[i]) << (8 * i);
  return number;
}

StateFields parseState(const uint8_t* body, size_t length) {
  const auto fields = tlvs(body, length);
  StateFields state;
  auto it = fields.find(0xA1);
  if (it != fields.end()) state.power = littleEndian(it->second) != 0;
  it = fields.find(0xA2);
  if (it != fields.end()) state.brightness = static_cast<long>(littleEndian(it->second));
  it = fields.find(0xA3);
  if (it != fields.end()) state.segments = static_cast<long>(littleEndian(it->second));
  it = fields.find(0xA6);
  if (it != fields.end() && it->second.size() <= 4) state.cloudId = static_cast<long long>(littleEndian(it->second));
  return state;
}

// ------------------------------------------------------------ command tails

Bytes powerTail(bool on) { return tlv(0xA3, {static_cast<uint8_t>(on ? 1 : 0)}); }

Bytes brightnessTail(long percent) {
  return tlv(0xA4, {static_cast<uint8_t>(std::max(0L, std::min(100L, percent)))});
}

Bytes statusTail() { return {0xA3, 0x02, 0xFF, 0xFF}; }

static long distance(const Color& a, const Color& b) {
  long total = 0;
  for (int i = 0; i < 5; i++) {
    const long d = static_cast<long>(a[i]) - b[i];
    total += d * d;
  }
  return total;
}

std::vector<Color> reducePalette(const std::vector<Color>& lights, int limit) {
  // Mirrors the Python exactly, including the order colours are considered
  // in (dict insertion order) and round-half-to-even, so both bridges send the
  // same frames for the same layout.
  std::vector<std::pair<Color, long>> counts;
  auto find = [&counts](const Color& color) {
    return std::find_if(counts.begin(), counts.end(), [&color](const std::pair<Color, long>& e) { return e.first == color; });
  };
  for (const Color& color : lights) {
    auto it = find(color);
    if (it == counts.end()) counts.emplace_back(color, 1);
    else it->second++;
  }
  std::map<Color, Color> mapping;
  for (const auto& entry : counts) mapping[entry.first] = entry.first;
  while (static_cast<long>(counts.size()) > limit) {
    size_t bestA = 0, bestB = 0;
    long best = -1;
    for (size_t i = 0; i < counts.size(); i++) {
      for (size_t j = i + 1; j < counts.size(); j++) {
        const long d = distance(counts[i].first, counts[j].first);
        if (best < 0 || d < best) {
          best = d;
          bestA = i;
          bestB = j;
        }
      }
    }
    const bool keepA = counts[bestA].second >= counts[bestB].second;
    const auto keep = counts[keepA ? bestA : bestB];
    const auto drop = counts[keepA ? bestB : bestA];
    const long total = keep.second + drop.second;
    Color merged;
    for (int i = 0; i < 5; i++) {
      const double mean = static_cast<double>(keep.first[i] * keep.second + drop.first[i] * drop.second) / total;
      merged[i] = static_cast<uint8_t>(std::nearbyint(mean));  // banker's rounding, like Python's round()
    }
    counts.erase(counts.begin() + std::max(bestA, bestB));
    counts.erase(counts.begin() + std::min(bestA, bestB));
    auto it = find(merged);
    if (it == counts.end()) counts.emplace_back(merged, total);
    else it->second += total;
    for (auto& entry : mapping) {
      if (entry.second == keep.first || entry.second == drop.first) entry.second = merged;
    }
  }
  std::vector<Color> out;
  out.reserve(lights.size());
  for (const Color& color : lights) out.push_back(mapping[color]);
  return out;
}

Bytes colorTail(const std::vector<Color>& lights, const std::string& effect, long speed, long paletteLimit) {
  // 0x0206: one colour per light, numbered from the controller end. The frame
  // carries a palette (a6) and, per palette colour, the list of segments that
  // show it (a7). Every light is listed, dark ones as black.
  if (lights.empty()) throw ProtocolError("no lights given");
  if (lights.size() > 200) throw ProtocolError("too many lights for one colour frame");
  const int code = effectCode(effect);
  if (code < 0) throw ProtocolError("unknown effect '" + effect + "'");
  const long limit = std::max(1L, std::min({paletteLimit, static_cast<long>(MAX_PALETTE),
                                            255L - static_cast<long>(lights.size())}));
  const std::vector<Color> cleaned = reducePalette(lights, static_cast<int>(limit));

  std::vector<std::pair<Color, Bytes>> groups;
  for (size_t index = 0; index < cleaned.size(); index++) {
    auto it = std::find_if(groups.begin(), groups.end(),
                           [&](const std::pair<Color, Bytes>& g) { return g.first == cleaned[index]; });
    if (it == groups.end()) groups.push_back({cleaned[index], {static_cast<uint8_t>(index)}});
    else it->second.push_back(static_cast<uint8_t>(index));
  }
  Bytes palette = {static_cast<uint8_t>(groups.size())};
  Bytes segMap;
  for (const auto& group : groups) {
    palette.insert(palette.end(), group.first.begin(), group.first.end());
    segMap.push_back(static_cast<uint8_t>(group.second.size()));
    segMap.insert(segMap.end(), group.second.begin(), group.second.end());
  }
  Bytes out = tlv(0xA3, {static_cast<uint8_t>(code & 0xFF), static_cast<uint8_t>(code >> 8)});
  const Bytes parts[] = {
      tlv(0xA5, {static_cast<uint8_t>(std::max(1L, std::min(static_cast<long>(MAX_SPEED), speed)))}),
      tlv(0xA6, palette), tlv(0xA7, segMap), fromHex("a80164a9050000000000aa0100ac0400000000ae0100b00107")};
  for (const Bytes& part : parts) out.insert(out.end(), part.begin(), part.end());
  return out;
}

Bytes fromHex(const std::string& hex) {
  auto nibble = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  Bytes out;
  for (size_t i = 0; i + 1 < hex.size(); i += 2) {
    const int hi = nibble(hex[i]), lo = nibble(hex[i + 1]);
    if (hi < 0 || lo < 0) throw ProtocolError("bad hex");
    out.push_back(static_cast<uint8_t>(hi << 4 | lo));
  }
  return out;
}

std::string toHex(const uint8_t* data, size_t length) {
  static const char digits[] = "0123456789abcdef";
  std::string out;
  out.reserve(length * 2);
  for (size_t i = 0; i < length; i++) {
    out.push_back(digits[data[i] >> 4]);
    out.push_back(digits[data[i] & 15]);
  }
  return out;
}

}  // namespace proto

// Wire protocol of eufy T8L-series light controllers (BLE).
// A port of s4bridge/protocol.py; keep the two in step.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace proto {

using Bytes = std::vector<uint8_t>;
using Color = std::array<uint8_t, 5>;  // R, G, B, warm white, cool white

constexpr const char* SERVICE_UUID = "8c850001-0302-41c5-b46e-cf057c562025";
constexpr const char* CHAR_WRITE = "8c850002-0302-41c5-b46e-cf057c562025";
constexpr const char* CHAR_NOTIFY = "8c850003-0302-41c5-b46e-cf057c562025";
constexpr const char* ZERO_USER_ID = "0000000000000000000000000000000000000000";

// The app cuts long commands after 129 ciphertext bytes; lights ignore single
// frames much over 240 encrypted bytes.
constexpr size_t FRAGMENT_BYTES = 129;
constexpr size_t SINGLE_FRAME_LIMIT = 224;
constexpr size_t FRAME_OVERHEAD = 10;  // header, opcode and checksum around a payload

constexpr uint16_t OP_STATUS = 0x0200;
constexpr uint16_t OP_POWER_SETTINGS = 0x0201;
constexpr uint16_t OP_COLOR = 0x0206;
constexpr uint16_t OP_ANIMATION = 0x020D;
constexpr uint16_t FLAG_ENCRYPTED = 0x4000;
constexpr uint16_t FLAG_SPLIT = 0x8000;
constexpr uint16_t ACK_BIT = 0x0800;

constexpr int MAX_SPEED = 10;
// a6 is one length byte: 1 count byte + 5 bytes per colour.
constexpr int MAX_PALETTE = 50;

// Built-in effects of the 0x0206 frame (a3, u16 LE), in the Python order.
struct Effect {
  const char* name;
  uint16_t code;
};
extern const Effect EFFECTS[];
extern const size_t EFFECT_COUNT;
int effectCode(const std::string& name);  // -1 when unknown

class ProtocolError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

uint8_t checksum(const uint8_t* data, size_t length);
Bytes frame(uint16_t seq, uint8_t type, uint16_t opcode, const Bytes& payload);
// One frame, or several split frames sharing a sequence number. `singleLimit`
// is lowered when the Bluetooth link cannot carry a full-size frame.
std::vector<Bytes> frames(uint16_t seq, uint8_t type, uint16_t opcode, const Bytes& payload,
                          size_t singleLimit = SINGLE_FRAME_LIMIT);
Bytes envelope(const std::string& userId, uint32_t unixTime);

Bytes pad(const Bytes& data);
Bytes unpad(const Bytes& data);
Bytes encrypt(const uint8_t key[16], const uint8_t iv[16], const Bytes& plaintext);
Bytes decrypt(const uint8_t key[16], const uint8_t iv[16], const Bytes& ciphertext);

std::map<uint8_t, Bytes> tlvs(const uint8_t* body, size_t length);
Bytes tlv(uint8_t tag, const Bytes& value);

// Fields of a 0x0A00 status reply or a pushed 0x0204 report; -1 = absent.
struct StateFields {
  int power = -1;
  long brightness = -1;
  long segments = -1;
  long long cloudId = -1;
};
StateFields parseState(const uint8_t* body, size_t length);

Bytes powerTail(bool on);
Bytes brightnessTail(long percent);
Bytes statusTail();
std::vector<Color> reducePalette(const std::vector<Color>& lights, int limit);
Bytes colorTail(const std::vector<Color>& lights, const std::string& effect = "static", long speed = 5,
                long paletteLimit = MAX_PALETTE);

Bytes fromHex(const std::string& hex);
std::string toHex(const uint8_t* data, size_t length);
inline std::string toHex(const Bytes& data) { return toHex(data.data(), data.size()); }

}  // namespace proto

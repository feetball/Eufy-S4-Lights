// The web page and preset library, embedded from ../s4bridge at build time
// (embed_assets.py). Only web_assets.cpp includes the generated data.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

struct PresetData;  // name, opcode, tail, length (generated/assets.h)

namespace assets {

const uint8_t* indexHtmlGz(size_t& length);
const char* packageVersion();

size_t presetCount();
const char* presetName(size_t index);  // sorted by name
// False when there is no preset of that name.
bool findPreset(const std::string& name, uint16_t& opcode, const uint8_t*& tail, size_t& length);

}  // namespace assets

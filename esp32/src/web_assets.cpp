#include "web_assets.h"

#include <cstring>

#include "generated/assets.h"

namespace assets {

const uint8_t* indexHtmlGz(size_t& length) {
  length = INDEX_HTML_GZ_LEN;
  return INDEX_HTML_GZ;
}

const char* packageVersion() { return S4_PACKAGE_VERSION; }

size_t presetCount() { return PRESET_COUNT; }

const char* presetName(size_t index) { return index < PRESET_COUNT ? PRESET_TABLE[index].name : nullptr; }

bool findPreset(const std::string& name, uint16_t& opcode, const uint8_t*& tail, size_t& length) {
  for (size_t i = 0; i < PRESET_COUNT; i++) {
    if (name == PRESET_TABLE[i].name) {
      opcode = PRESET_TABLE[i].opcode;
      tail = PRESET_TABLE[i].tail;
      length = PRESET_TABLE[i].length;
      return true;
    }
  }
  return false;
}

}  // namespace assets

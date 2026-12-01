#include "src/util/crc32c.h"

#include <array>

namespace minilsm::crc32c {

namespace {

// Compile-time generation of standard Castagnoli CRC32C lookup table.
// Polynomial: 0x82F63B78 (reflected form of 0x1EDC6F41).
constexpr auto MakeTable() {
  std::array<uint32_t, 256> table{};
  constexpr uint32_t kPoly = 0x82F63B78;
  for (uint32_t i = 0; i < 256; ++i) {
    uint32_t c = i;
    for (int j = 0; j < 8; ++j) {
      c = (c >> 1) ^ ((c & 1) ? kPoly : 0);
    }
    table[i] = c;
  }
  return table;
}

constexpr auto kTable = MakeTable();

}  // namespace

uint32_t Extend(uint32_t crc, const char* data, size_t n) {
  const auto* p = reinterpret_cast<const uint8_t*>(data);
  uint32_t c = crc ^ 0xFFFFFFFF;
  while (n--) {
    c = (c >> 8) ^ kTable[(c ^ *p++) & 0xFF];
  }
  return c ^ 0xFFFFFFFF;
}

uint32_t Value(const char* data, size_t n) {
  return Extend(0, data, n);
}

}  // namespace minilsm::crc32c

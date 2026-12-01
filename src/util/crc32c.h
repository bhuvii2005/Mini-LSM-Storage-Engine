#pragma once

#include <cstddef>
#include <cstdint>

namespace minilsm::crc32c {

// Compute CRC32C over data[0..n-1]
uint32_t Value(const char* data, size_t n);

// Extend an existing CRC with data[0..n-1]
uint32_t Extend(uint32_t crc, const char* data, size_t n);

// Mask a CRC to prevent storing a raw CRC value inside the protected data stream.
// Standard constant from LevelDB/RocksDB.
constexpr uint32_t kMaskDelta = 0xa282ead8ul;

inline uint32_t Mask(uint32_t crc) {
  return ((crc >> 15) | (crc << 17)) + kMaskDelta;
}

inline uint32_t Unmask(uint32_t masked_crc) {
  uint32_t rot = masked_crc - kMaskDelta;
  return (rot >> 17) | (rot << 15);
}

}  // namespace minilsm::crc32c

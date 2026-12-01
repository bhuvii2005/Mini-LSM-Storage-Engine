#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace minilsm {

// 64-bit hash based on MurmurHash64A.
// Produces uniform 64-bit distribution suitable for Bloom filter double hashing.
uint64_t Hash64(const char* data, size_t n, uint64_t seed = 0);

inline uint64_t Hash64(std::string_view sv, uint64_t seed = 0) {
  return Hash64(sv.data(), sv.size(), seed);
}

}  // namespace minilsm

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace minilsm {

class BloomFilter {
 public:
  BloomFilter() = default;

  // Build a Bloom filter from a list of keys with the given bits_per_key.
  static BloomFilter Build(const std::vector<std::string>& keys, int bits_per_key);

  // Deserialize a Bloom filter from raw block bytes ([bit_array][k u8]).
  // Returns false if the buffer is empty or malformed.
  static bool Deserialize(std::string_view data, BloomFilter* out);

  // Serialize to [bit_array][k u8].
  std::string Serialize() const;

  // Returns true if 'key' may be in the set; false if definitely not in the set.
  bool MayContain(std::string_view key) const;

  uint8_t NumProbes() const { return k_; }
  size_t BitCount() const { return bits_.size() * 8; }

 private:
  std::vector<uint8_t> bits_;
  uint8_t k_ = 0;
};

}  // namespace minilsm

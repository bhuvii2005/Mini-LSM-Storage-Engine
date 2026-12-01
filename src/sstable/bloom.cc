#include "src/sstable/bloom.h"

#include <algorithm>
#include <cmath>

#include "src/util/hash.h"

namespace minilsm {

BloomFilter BloomFilter::Build(const std::vector<std::string>& keys, int bits_per_key) {
  BloomFilter bf;
  if (bits_per_key <= 0) {
    bits_per_key = 10;
  }

  // k = round(bits_per_key * ln(2)) -> k = 7 for 10 bits/key.
  int k = static_cast<int>(std::round(bits_per_key * 0.69));
  bf.k_ = static_cast<uint8_t>(std::clamp(k, 1, 30));

  size_t nbits = keys.size() * static_cast<size_t>(bits_per_key);
  if (nbits < 64) {
    nbits = 64;
  }
  const size_t nbytes = (nbits + 7) / 8;
  nbits = nbytes * 8;
  bf.bits_.assign(nbytes, 0);

  for (const auto& key : keys) {
    const uint64_t h = Hash64(key);
    const uint32_t h1 = static_cast<uint32_t>(h);
    const uint32_t h2 = static_cast<uint32_t>(h >> 32) | 1u;
    for (uint8_t i = 0; i < bf.k_; ++i) {
      const uint32_t bitpos = static_cast<uint32_t>((h1 + static_cast<uint64_t>(i) * h2) % nbits);
      bf.bits_[bitpos / 8] |= static_cast<uint8_t>(1u << (bitpos % 8));
    }
  }

  return bf;
}

bool BloomFilter::Deserialize(std::string_view data, BloomFilter* out) {
  if (data.size() < 2) {
    return false;
  }
  const uint8_t k = static_cast<uint8_t>(data.back());
  if (k == 0 || k > 30) {
    return false;
  }
  out->bits_.assign(data.begin(), data.end() - 1);
  out->k_ = k;
  return true;
}

std::string BloomFilter::Serialize() const {
  std::string out;
  out.reserve(bits_.size() + 1);
  out.append(reinterpret_cast<const char*>(bits_.data()), bits_.size());
  out.push_back(static_cast<char>(k_));
  return out;
}

bool BloomFilter::MayContain(std::string_view key) const {
  if (bits_.empty() || k_ == 0) {
    return false;
  }
  const size_t nbits = bits_.size() * 8;
  const uint64_t h = Hash64(key);
  const uint32_t h1 = static_cast<uint32_t>(h);
  const uint32_t h2 = static_cast<uint32_t>(h >> 32) | 1u;

  for (uint8_t i = 0; i < k_; ++i) {
    const uint32_t bitpos = static_cast<uint32_t>((h1 + static_cast<uint64_t>(i) * h2) % nbits);
    if ((bits_[bitpos / 8] & (1u << (bitpos % 8))) == 0) {
      return false;
    }
  }
  return true;
}

}  // namespace minilsm

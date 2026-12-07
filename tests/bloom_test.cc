#include "src/sstable/bloom.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace minilsm {

TEST(BloomTest, ZeroFalseNegativesAndLowFalsePositiveRate) {
  constexpr int kNumKeys = 10000;
  std::vector<std::string> keys;
  keys.reserve(kNumKeys);
  for (int i = 0; i < kNumKeys; ++i) {
    keys.push_back("bloom_key_" + std::to_string(i));
  }

  BloomFilter bf = BloomFilter::Build(keys, 10);
  EXPECT_EQ(bf.NumProbes(), 7);

  // Zero false negatives
  for (const auto& k : keys) {
    EXPECT_TRUE(bf.MayContain(k));
  }

  // False positive rate under 2% at 10 bits/key
  int fp = 0;
  constexpr int kProbes = 10000;
  for (int i = kNumKeys; i < kNumKeys + kProbes; ++i) {
    if (bf.MayContain("bloom_key_" + std::to_string(i))) {
      ++fp;
    }
  }
  const double fpr = static_cast<double>(fp) / kProbes;
  EXPECT_LT(fpr, 0.02) << "False positive rate too high: " << fpr;
}

TEST(BloomTest, SerializeDeserializeRoundTrip) {
  std::vector<std::string> keys = {"alpha", "beta", "gamma", std::string("a\0b", 3)};
  BloomFilter bf = BloomFilter::Build(keys, 10);

  std::string raw = bf.Serialize();
  BloomFilter decoded;
  ASSERT_TRUE(BloomFilter::Deserialize(raw, &decoded));
  EXPECT_EQ(decoded.NumProbes(), bf.NumProbes());
  EXPECT_EQ(decoded.BitCount(), bf.BitCount());
  for (const auto& k : keys) {
    EXPECT_TRUE(decoded.MayContain(k));
  }

  EXPECT_FALSE(BloomFilter::Deserialize("", &decoded));
  EXPECT_FALSE(BloomFilter::Deserialize("a", &decoded));
}

}  // namespace minilsm

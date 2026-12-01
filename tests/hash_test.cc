#include "src/util/hash.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace minilsm {

TEST(HashTest, Deterministic) {
  std::string s = "minilsm storage engine test key";
  uint64_t h1 = Hash64(s);
  uint64_t h2 = Hash64(s);
  EXPECT_EQ(h1, h2);
}

TEST(HashTest, SeedSensitivity) {
  std::string s = "test key with different seeds";
  uint64_t h1 = Hash64(s, 0);
  uint64_t h2 = Hash64(s, 1);
  uint64_t h3 = Hash64(s, 0x12345678ULL);
  EXPECT_NE(h1, h2);
  EXPECT_NE(h1, h3);
  EXPECT_NE(h2, h3);
}

TEST(HashTest, DataSensitivity) {
  std::string s1 = "test_key_1";
  std::string s2 = "test_key_2";
  EXPECT_NE(Hash64(s1), Hash64(s2));

  // Small change should cause large difference (avalanche)
  std::string a = "key_a";
  std::string b = "key_b";
  uint64_t diff_bits = Hash64(a) ^ Hash64(b);
  int popcount = __builtin_popcountll(diff_bits);
  EXPECT_GE(popcount, 15);  // High bit-flip variance
}

TEST(HashTest, EmptyString) {
  uint64_t h1 = Hash64("", 0, 0);
  uint64_t h2 = Hash64("", 0, 42);
  EXPECT_NE(h1, h2);
}

TEST(HashTest, UnalignedInput) {
  // Test that reading from unaligned memory doesn't trigger UBSan or fault
  std::vector<char> buf(64, 'x');
  for (size_t offset = 0; offset < 8; ++offset) {
    uint64_t h = Hash64(buf.data() + offset, 32);
    EXPECT_NE(h, 0u);
  }
}

}  // namespace minilsm

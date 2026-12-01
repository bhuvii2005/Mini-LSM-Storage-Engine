#include "src/util/crc32c.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace minilsm::crc32c {

TEST(Crc32cTest, StandardVectors) {
  // Vector 1: "123456789" -> 0xE3069283
  const char digits[] = "123456789";
  EXPECT_EQ(Value(digits, 9), 0xE3069283);

  // Vector 2: 32 bytes of 0x00 -> 0x8A9136AA
  std::string zeroes(32, '\0');
  EXPECT_EQ(Value(zeroes.data(), zeroes.size()), 0x8A9136AA);

  // Vector 3: 32 bytes of 0xFF -> 0x62A8AB43
  std::string ones(32, static_cast<char>(0xFF));
  EXPECT_EQ(Value(ones.data(), ones.size()), 0x62A8AB43);

  // Vector 4: ascending 0..31 -> 0x46DD794E
  std::string ascending(32, '\0');
  for (int i = 0; i < 32; ++i) {
    ascending[i] = static_cast<char>(i);
  }
  EXPECT_EQ(Value(ascending.data(), ascending.size()), 0x46DD794E);

  // Vector 5: descending 31..0 -> 0x113FDB5C
  std::string descending(32, '\0');
  for (int i = 0; i < 32; ++i) {
    descending[i] = static_cast<char>(31 - i);
  }
  EXPECT_EQ(Value(descending.data(), descending.size()), 0x113FDB5C);

  // Vector 6: empty string -> 0x00000000
  EXPECT_EQ(Value("", 0), 0x00000000);
}

TEST(Crc32cTest, IncrementalExtendMatchesValue) {
  std::string data;
  for (int i = 0; i < 256; ++i) {
    data.push_back(static_cast<char>(i));
  }

  uint32_t full_crc = Value(data.data(), data.size());

  // Split at various boundaries and accumulate with Extend
  for (size_t split = 0; split <= data.size(); ++split) {
    uint32_t crc = Extend(0, data.data(), split);
    crc = Extend(crc, data.data() + split, data.size() - split);
    EXPECT_EQ(crc, full_crc) << "Failed at split = " << split;
  }
}

TEST(Crc32cTest, MaskAndUnmask) {
  const uint32_t test_values[] = {0, 1, 0x12345678, 0x82f63b78, 0xe3069283, 0xffffffff};

  for (uint32_t crc : test_values) {
    uint32_t masked = Mask(crc);
    EXPECT_NE(masked, crc);
    EXPECT_EQ(Unmask(masked), crc);
  }
}

}  // namespace minilsm::crc32c

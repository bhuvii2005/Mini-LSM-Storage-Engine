#include "src/util/coding.h"

#include <gtest/gtest.h>

#include <limits>
#include <vector>

namespace minilsm {

TEST(CodingTest, Fixed32RoundTrip) {
  const std::vector<uint32_t> test_values = {
      0, 1, 2, 127, 128, 255, 256, 65535, 65536, 0x12345678, 0xdeadbeef, 0x7fffffff, 0xffffffff};

  for (uint32_t v : test_values) {
    char buf[4];
    EncodeFixed32(buf, v);
    uint32_t decoded = DecodeFixed32(buf);
    EXPECT_EQ(v, decoded);

    std::string s;
    PutFixed32(&s, v);
    EXPECT_EQ(s.size(), 4u);
    EXPECT_EQ(v, DecodeFixed32(s.data()));
  }
}

TEST(CodingTest, Fixed64RoundTrip) {
  const std::vector<uint64_t> test_values = {0,
                                             1,
                                             2,
                                             127,
                                             128,
                                             255,
                                             256,
                                             65535,
                                             65536,
                                             0x12345678ULL,
                                             0xdeadbeefcafebabeULL,
                                             0x7fffffffffffffffULL,
                                             0xffffffffffffffffULL};

  for (uint64_t v : test_values) {
    char buf[8];
    EncodeFixed64(buf, v);
    uint64_t decoded = DecodeFixed64(buf);
    EXPECT_EQ(v, decoded);

    std::string s;
    PutFixed64(&s, v);
    EXPECT_EQ(s.size(), 8u);
    EXPECT_EQ(v, DecodeFixed64(s.data()));
  }
}

TEST(CodingTest, Varint32RoundTrip) {
  const std::vector<uint32_t> test_values = {0,     1,     2,          127,        128,
                                             129,   255,   256,        16383,      16384,
                                             65535, 65536, 0x12345678, 0x7fffffff, 0xffffffff};

  for (uint32_t v : test_values) {
    std::string s;
    PutVarint32(&s, v);
    EXPECT_EQ(s.size(), static_cast<size_t>(VarintLength(v)));

    std::string_view sv = s;
    uint32_t decoded = 0;
    EXPECT_TRUE(GetVarint32(&sv, &decoded));
    EXPECT_EQ(v, decoded);
    EXPECT_TRUE(sv.empty());
  }
}

TEST(CodingTest, Varint64RoundTrip) {
  const std::vector<uint64_t> test_values = {0,
                                             1,
                                             2,
                                             127,
                                             128,
                                             129,
                                             255,
                                             256,
                                             16383,
                                             16384,
                                             65535,
                                             65536,
                                             0x12345678ULL,
                                             0xdeadbeefcafebabeULL,
                                             0x7fffffffffffffffULL,
                                             0xffffffffffffffffULL};

  for (uint64_t v : test_values) {
    std::string s;
    PutVarint64(&s, v);
    EXPECT_EQ(s.size(), static_cast<size_t>(VarintLength(v)));

    std::string_view sv = s;
    uint64_t decoded = 0;
    EXPECT_TRUE(GetVarint64(&sv, &decoded));
    EXPECT_EQ(v, decoded);
    EXPECT_TRUE(sv.empty());
  }
}

TEST(CodingTest, VarintTruncation) {
  // Value requiring 2 bytes: 300 = 0xac 0x02
  std::string full;
  PutVarint32(&full, 300);
  ASSERT_EQ(full.size(), 2u);

  // 1-byte truncated view
  std::string_view truncated(full.data(), 1);
  uint32_t val32 = 0;
  EXPECT_FALSE(GetVarint32(&truncated, &val32));

  // Empty view
  std::string_view empty_sv("");
  EXPECT_FALSE(GetVarint32(&empty_sv, &val32));

  // 64-bit truncation
  std::string full64;
  PutVarint64(&full64, 1ULL << 40);
  std::string_view trunc64(full64.data(), full64.size() - 1);
  uint64_t val64 = 0;
  EXPECT_FALSE(GetVarint64(&trunc64, &val64));
}

TEST(CodingTest, Varint32RejectsOverLongAndOverflow) {
  uint32_t val = 0;

  // 1. Continuation bit set on 5th byte (over-long > 5 bytes)
  const char overlong5[] = "\x80\x80\x80\x80\x80";
  EXPECT_EQ(GetVarint32Ptr(overlong5, overlong5 + 5, &val), nullptr);

  // 2. 6-byte varint
  const char overlong6[] = "\x80\x80\x80\x80\x80\x01";
  EXPECT_EQ(GetVarint32Ptr(overlong6, overlong6 + 6, &val), nullptr);

  // 3. Overflow bits in 5th byte: bits 4..6 must be 0 for uint32
  // 5th byte with bit 4 set (0x10): 28 + 4 = 32 bits exceeded
  const char overflow_bit4[] = "\xff\xff\xff\xff\x10";
  EXPECT_EQ(GetVarint32Ptr(overflow_bit4, overflow_bit4 + 5, &val), nullptr);

  // 5th byte with bit 5 set (0x20)
  const char overflow_bit5[] = "\xff\xff\xff\xff\x20";
  EXPECT_EQ(GetVarint32Ptr(overflow_bit5, overflow_bit5 + 5, &val), nullptr);

  // 5th byte with bit 6 set (0x40)
  const char overflow_bit6[] = "\xff\xff\xff\xff\x40";
  EXPECT_EQ(GetVarint32Ptr(overflow_bit6, overflow_bit6 + 5, &val), nullptr);

  // Valid maximum uint32 in varint (0x0f in 5th byte, bits 0..3 set)
  const char valid_max[] = "\xff\xff\xff\xff\x0f";
  const char* end = GetVarint32Ptr(valid_max, valid_max + 5, &val);
  EXPECT_NE(end, nullptr);
  EXPECT_EQ(val, 0xffffffffu);

  // 4. Non-minimal encoding of 0 (e.g. 0x80 0x00)
  const char non_minimal_zero[] = "\x80\x00";
  EXPECT_EQ(GetVarint32Ptr(non_minimal_zero, non_minimal_zero + 2, &val), nullptr);

  // Non-minimal encoding of 1 (0x81 0x00)
  const char non_minimal_one[] = "\x81\x00";
  EXPECT_EQ(GetVarint32Ptr(non_minimal_one, non_minimal_one + 2, &val), nullptr);

  // 5-byte non-minimal encoding of 0
  const char non_minimal_5b[] = "\x80\x80\x80\x80\x00";
  EXPECT_EQ(GetVarint32Ptr(non_minimal_5b, non_minimal_5b + 5, &val), nullptr);
}

TEST(CodingTest, Varint64RejectsOverLongAndOverflow) {
  uint64_t val = 0;

  // 1. Continuation bit set on 10th byte (over-long > 10 bytes)
  const char overlong10[] = "\x80\x80\x80\x80\x80\x80\x80\x80\x80\x80";
  EXPECT_EQ(GetVarint64Ptr(overlong10, overlong10 + 10, &val), nullptr);

  // 2. 11-byte varint
  const char overlong11[] = "\x80\x80\x80\x80\x80\x80\x80\x80\x80\x80\x01";
  EXPECT_EQ(GetVarint64Ptr(overlong11, overlong11 + 11, &val), nullptr);

  // 3. Overflow bits in 10th byte: only bit 0 is allowed (63 + 1 = 64 bits)
  // 10th byte with bit 1 set (0x02)
  const char overflow_bit1[] = "\xff\xff\xff\xff\xff\xff\xff\xff\xff\x02";
  EXPECT_EQ(GetVarint64Ptr(overflow_bit1, overflow_bit1 + 10, &val), nullptr);

  // 10th byte with bit 6 set (0x40)
  const char overflow_bit6[] = "\xff\xff\xff\xff\xff\xff\xff\xff\xff\x40";
  EXPECT_EQ(GetVarint64Ptr(overflow_bit6, overflow_bit6 + 10, &val), nullptr);

  // Valid maximum uint64 in varint (0x01 in 10th byte, bit 0 set)
  const char valid_max[] = "\xff\xff\xff\xff\xff\xff\xff\xff\xff\x01";
  const char* end = GetVarint64Ptr(valid_max, valid_max + 10, &val);
  EXPECT_NE(end, nullptr);
  EXPECT_EQ(val, 0xffffffffffffffffULL);

  // 4. Non-minimal encoding for 64-bit
  const char non_minimal_zero[] = "\x80\x00";
  EXPECT_EQ(GetVarint64Ptr(non_minimal_zero, non_minimal_zero + 2, &val), nullptr);

  const char non_minimal_10b[] = "\x80\x80\x80\x80\x80\x80\x80\x80\x80\x00";
  EXPECT_EQ(GetVarint64Ptr(non_minimal_10b, non_minimal_10b + 10, &val), nullptr);
}

}  // namespace minilsm

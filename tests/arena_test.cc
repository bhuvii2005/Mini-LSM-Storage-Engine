#include "src/util/arena.h"

#include <gtest/gtest.h>

#include <cstring>
#include <vector>

namespace minilsm {

TEST(ArenaTest, ZeroByteAlloc) {
  Arena arena;
  EXPECT_EQ(arena.ApproximateMemoryUsage(), 0u);

  // Allocate 0 bytes
  char* p0 = arena.Allocate(0);
  EXPECT_NE(p0, nullptr);
  EXPECT_EQ(arena.ApproximateMemoryUsage(), 0u);

  // Aligned allocate 0 bytes
  char* p_align8 = arena.AllocateAligned(0, 8);
  EXPECT_NE(p_align8, nullptr);
  EXPECT_EQ(reinterpret_cast<uintptr_t>(p_align8) % 8, 0u);
  EXPECT_EQ(arena.ApproximateMemoryUsage(), 0u);

  char* p_align16 = arena.AllocateAligned(0, 16);
  EXPECT_NE(p_align16, nullptr);
  EXPECT_EQ(reinterpret_cast<uintptr_t>(p_align16) % 16, 0u);
  EXPECT_EQ(arena.ApproximateMemoryUsage(), 0u);
}

TEST(ArenaTest, AlignedAllocations) {
  Arena arena;

  // Interleave odd-sized unaligned allocations with aligned requests
  for (int i = 0; i < 50; ++i) {
    // Unaligned allocation
    char* unaligned = arena.Allocate(3);
    ASSERT_NE(unaligned, nullptr);
    std::memset(unaligned, 0xAA, 3);

    // 8-byte aligned allocation
    char* p8 = arena.AllocateAligned(17, 8);
    ASSERT_NE(p8, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(p8) % 8, 0u);
    std::memset(p8, 0xBB, 17);

    // Another unaligned allocation
    char* unaligned2 = arena.Allocate(5);
    ASSERT_NE(unaligned2, nullptr);
    std::memset(unaligned2, 0xCC, 5);

    // 16-byte aligned allocation
    char* p16 = arena.AllocateAligned(25, 16);
    ASSERT_NE(p16, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(p16) % 16, 0u);
    std::memset(p16, 0xDD, 25);
  }
}

TEST(ArenaTest, LargeAllocationsGetDedicatedBlock) {
  Arena arena;

  // First small allocation triggers initial 4 KB block.
  char* p1 = arena.Allocate(100);
  ASSERT_NE(p1, nullptr);
  size_t initial_usage = arena.ApproximateMemoryUsage();
  EXPECT_EQ(initial_usage, 4096u);

  // Large allocation (> 4096 / 4 = 1024 bytes) gets its own dedicated block.
  const size_t large_size = 2048;
  char* p_large = arena.Allocate(large_size);
  ASSERT_NE(p_large, nullptr);
  std::memset(p_large, 'L', large_size);

  // Memory usage increases by large_size (dedicated block allocated)
  EXPECT_EQ(arena.ApproximateMemoryUsage(), initial_usage + large_size);

  // Subsequent small allocation should still fit in the initial 4 KB block.
  char* p2 = arena.Allocate(100);
  ASSERT_NE(p2, nullptr);
  std::memset(p2, 'S', 100);

  // Memory usage must remain unchanged because p2 fits into initial 4 KB block
  EXPECT_EQ(arena.ApproximateMemoryUsage(), initial_usage + large_size);
}

TEST(ArenaTest, SequentialSmallAllocations) {
  Arena arena;
  std::vector<std::pair<char*, size_t>> allocs;

  // Allocate across multiple 4 KB blocks
  for (size_t i = 1; i <= 200; ++i) {
    char* ptr = arena.Allocate(i);
    ASSERT_NE(ptr, nullptr);
    std::memset(ptr, static_cast<int>(i & 0xFF), i);
    allocs.emplace_back(ptr, i);
  }

  // Verify memory integrity
  for (const auto& [ptr, size] : allocs) {
    for (size_t j = 0; j < size; ++j) {
      EXPECT_EQ(static_cast<uint8_t>(ptr[j]), static_cast<uint8_t>(size & 0xFF));
    }
  }

  EXPECT_GT(arena.ApproximateMemoryUsage(), 4096u);
}

TEST(ArenaTest, OverAlignedAllocations) {
  Arena arena;

  // Prime with a small allocation so subsequent aligned requests hit AllocateFallback
  char* p0 = arena.Allocate(7);
  ASSERT_NE(p0, nullptr);

  const size_t alignments[] = {64, 256, 4096};
  for (size_t align : alignments) {
    // Small allocation (<= kBlockSize / 4 = 1024) -> goes through AllocateFallback
    char* small_ptr = arena.AllocateAligned(512, align);
    ASSERT_NE(small_ptr, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(small_ptr) % align, 0u);
    std::memset(small_ptr, 0x5A, 512);

    // Large allocation (> kBlockSize / 4 = 1024) -> dedicated block
    char* large_ptr = arena.AllocateAligned(2048, align);
    ASSERT_NE(large_ptr, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(large_ptr) % align, 0u);
    std::memset(large_ptr, 0xA5, 2048);
  }
}

}  // namespace minilsm

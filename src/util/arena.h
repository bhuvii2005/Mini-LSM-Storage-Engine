#pragma once

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace minilsm {

// Arena is a fast bump allocator used primarily by MemTable.
// Allocations cannot be individually freed; all memory is reclaimed upon Arena destruction.
class Arena {
 public:
  Arena();
  ~Arena() = default;

  // Non-copyable, non-movable
  Arena(const Arena&) = delete;
  Arena& operator=(const Arena&) = delete;

  // Allocate 'bytes' of memory.
  // If bytes == 0, returns a non-null valid pointer without allocating block space.
  char* Allocate(size_t bytes);

  // Allocate 'bytes' of memory aligned to 'alignment' bytes.
  // Alignment must be a power of 2.
  char* AllocateAligned(size_t bytes, size_t alignment = alignof(std::max_align_t));

  // Returns approximate memory usage in bytes (allocated blocks).
  // Thread-safe to read concurrently with a single writer.
  size_t ApproximateMemoryUsage() const { return memory_usage_.load(std::memory_order_relaxed); }

 private:
  char* AllocateFallback(size_t bytes, size_t alignment);
  char* AllocateNewBlock(size_t block_bytes, size_t alignment);

  // Allocation state in the active block
  char* alloc_ptr_ = nullptr;
  size_t alloc_bytes_remaining_ = 0;

  // Memory blocks owned by this arena
  std::vector<std::unique_ptr<char[]>> blocks_;

  // Total allocated memory across all blocks
  std::atomic<size_t> memory_usage_{0};

  static constexpr size_t kBlockSize = 4096;
};

}  // namespace minilsm

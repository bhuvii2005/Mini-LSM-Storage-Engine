#include "src/util/arena.h"

namespace minilsm {

Arena::Arena() = default;

char* Arena::Allocate(size_t bytes) {
  if (bytes == 0) {
    alignas(16) static char dummy[16] = {0};
    return dummy;
  }

  // Any allocation larger than 1/4 of a block gets its own dedicated block
  // to avoid fragmenting and exhausting active bump blocks.
  if (bytes > kBlockSize / 4) {
    return AllocateNewBlock(bytes, 1);
  }

  if (bytes <= alloc_bytes_remaining_) {
    char* result = alloc_ptr_;
    alloc_ptr_ += bytes;
    alloc_bytes_remaining_ -= bytes;
    return result;
  }

  return AllocateFallback(bytes, 1);
}

char* Arena::AllocateAligned(size_t bytes, size_t alignment) {
  if (bytes == 0) {
    alignas(16) static char dummy[16] = {0};
    return dummy;
  }

  if (alignment < sizeof(void*)) {
    alignment = sizeof(void*);
  }
  assert((alignment & (alignment - 1)) == 0);

  if (bytes > kBlockSize / 4) {
    return AllocateNewBlock(bytes, alignment);
  }

  const uintptr_t current_mod = reinterpret_cast<uintptr_t>(alloc_ptr_) & (alignment - 1);
  const size_t padding = (current_mod == 0) ? 0 : (alignment - current_mod);
  const size_t needed = bytes + padding;

  if (needed <= alloc_bytes_remaining_) {
    alloc_ptr_ += padding;
    char* result = alloc_ptr_;
    alloc_ptr_ += bytes;
    alloc_bytes_remaining_ -= needed;
    return result;
  }

  return AllocateFallback(bytes, alignment);
}

char* Arena::AllocateFallback(size_t bytes, size_t alignment) {
  // Allocate a fresh standard 4 KB block
  alloc_ptr_ = AllocateNewBlock(kBlockSize, alignof(std::max_align_t));
  alloc_bytes_remaining_ = kBlockSize;

  const uintptr_t current_mod = reinterpret_cast<uintptr_t>(alloc_ptr_) & (alignment - 1);
  const size_t padding = (current_mod == 0) ? 0 : (alignment - current_mod);
  alloc_ptr_ += padding;
  char* result = alloc_ptr_;
  alloc_ptr_ += bytes;
  alloc_bytes_remaining_ -= (bytes + padding);
  return result;
}

char* Arena::AllocateNewBlock(size_t block_bytes, size_t alignment) {
  size_t alloc_size = block_bytes;
  if (alignment > alignof(std::max_align_t)) {
    alloc_size += alignment;
  }

  auto block = std::make_unique<char[]>(alloc_size);
  char* ptr = block.get();
  memory_usage_.fetch_add(alloc_size, std::memory_order_relaxed);
  blocks_.push_back(std::move(block));

  const uintptr_t mod = reinterpret_cast<uintptr_t>(ptr) & (alignment - 1);
  if (mod != 0) {
    ptr += (alignment - mod);
  }
  return ptr;
}

}  // namespace minilsm

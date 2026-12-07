#pragma once

#include <cstdint>

namespace minilsm {

// Record types shared across WAL, MemTable, and SSTable formats.
// Entry type tag shared across WAL, MemTable, and SSTable records.
enum class ValueType : uint8_t {
  kValue = 1,
  kDeletion = 2,
};

}  // namespace minilsm

#pragma once

#include <cstdint>

namespace minilsm {

// Record types shared across WAL, MemTable, and SSTable formats.
// Matches spec section 4.3: 1 = Put, 2 = Delete.
enum class ValueType : uint8_t {
  kValue = 1,
  kDeletion = 2,
};

}  // namespace minilsm

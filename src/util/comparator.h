#pragma once

#include <algorithm>
#include <cstring>
#include <string_view>

namespace minilsm {

// Lexicographical bytewise comparator (memcmp order) for arbitrary binary keys.
// Guards against zero-length memcmp(nullptr, ..., 0) which is UB under UBSan.
inline int CompareKeys(std::string_view a, std::string_view b) {
  const size_t min_len = std::min(a.size(), b.size());
  if (min_len > 0) {
    const int cmp = std::memcmp(a.data(), b.data(), min_len);
    if (cmp != 0) {
      return cmp < 0 ? -1 : 1;
    }
  }
  if (a.size() < b.size()) {
    return -1;
  }
  if (a.size() > b.size()) {
    return 1;
  }
  return 0;
}

}  // namespace minilsm

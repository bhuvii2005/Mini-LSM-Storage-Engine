#pragma once

#include <atomic>
#include <cstddef>
#include <string>
#include <string_view>

#include "src/memtable/skiplist.h"
#include "src/util/arena.h"
#include "src/util/types.h"

namespace minilsm {

// Three-state lookup result distinguishing an explicit tombstone from a missing key.
enum class LookupResult {
  kFound,
  kDeleted,
  kNotFound,
};

// In-memory sorted write buffer backed by an Arena-allocated SkipList.
// Thread-safety: single writer (serialized by DB mutex), multiple concurrent readers.
class MemTable {
 public:
  using Iterator = SkipList::Iterator;

  MemTable();
  ~MemTable() = default;

  MemTable(const MemTable&) = delete;
  MemTable& operator=(const MemTable&) = delete;

  void Put(std::string_view key, std::string_view value);
  void Delete(std::string_view key);

  LookupResult Get(std::string_view key, std::string* value) const;

  size_t ApproximateMemoryUsage() const { return arena_.ApproximateMemoryUsage(); }
  size_t ApproximateDataSize() const { return data_bytes_.load(std::memory_order_relaxed); }
  size_t EntryCount() const { return table_.NodeCount(); }
  bool Empty() const { return table_.NodeCount() == 0; }

  Iterator NewIterator() const { return Iterator(&table_); }

 private:
  // arena_ must be declared before table_ so it outlives table_.
  Arena arena_;
  SkipList table_;
  std::atomic<size_t> data_bytes_{0};
};

}  // namespace minilsm

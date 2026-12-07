#pragma once

#include <memory>
#include <queue>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "minilsm/iterator.h"
#include "minilsm/status.h"
#include "src/db/version.h"
#include "src/memtable/memtable.h"
#include "src/sstable/sstable.h"
#include "src/util/types.h"

namespace minilsm {

// MergingIterator merges entries from active MemTable, immutable MemTable,
// L0 SSTables (newest to oldest), and L1 SSTables using a min-heap.
// Smaller 'rank' means newer source; on equal keys the newest source wins
// and older duplicates are skipped. Tombstones are hidden.
class MergingIterator : public Iterator {
 public:
  MergingIterator(std::shared_ptr<MemTable> mem, std::shared_ptr<MemTable> imm,
                  std::shared_ptr<const Version> version);

  bool Valid() const override { return valid_ && status_.ok(); }
  void SeekToFirst() override;
  void Seek(std::string_view target) override;
  void Next() override;

  std::string_view key() const override { return current_key_; }
  std::string_view value() const override { return current_value_; }
  Status status() const override { return status_; }

 private:
  struct Source {
    Source(int r, MemTable::Iterator it) : rank(r), iter(std::move(it)) {}
    Source(int r, SSTableReader::Iterator it) : rank(r), iter(std::move(it)) {}
    int rank = 0;
    std::variant<MemTable::Iterator, SSTableReader::Iterator> iter;

    bool Valid() const;
    void SeekToFirst();
    void Seek(std::string_view target);
    void Next();
    std::string_view key() const;
    std::string_view value() const;
    ValueType type() const;
    Status status() const;
  };

  struct HeapComparator {
    bool operator()(const Source* a, const Source* b) const;
  };

  void RebuildHeap();
  void AdvanceToNextLive();

  // Keep shared_ptrs alive for the lifetime of the iterator.
  std::shared_ptr<MemTable> mem_;
  std::shared_ptr<MemTable> imm_;
  std::shared_ptr<const Version> version_;

  std::vector<std::unique_ptr<Source>> sources_;
  std::priority_queue<Source*, std::vector<Source*>, HeapComparator> heap_;

  bool valid_ = false;
  Status status_;
  std::string current_key_;
  std::string current_value_;
};

}  // namespace minilsm

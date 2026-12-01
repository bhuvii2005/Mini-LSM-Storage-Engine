#pragma once

#include <cstddef>

namespace minilsm {

// Engine configuration options
struct Options {
  // Flush threshold for active memtable to immutable memtable (default 4MB)
  size_t memtable_size_bytes = 4 << 20;

  // Uncompressed data block size in SSTable (default 4KB)
  size_t block_size_bytes = 4 << 10;

  // Bits allocated per key in Bloom filter (default 10 bits -> ~1% FPR)
  int bloom_bits_per_key = 10;

  // Number of L0 files that trigger compaction into L1 (default 4)
  int l0_compaction_trigger = 4;

  // Target size when splitting newly compacted L1 SSTables (default 2MB)
  size_t target_sstable_size = 2 << 20;

  // If true, call fsync on WAL after every write operation
  bool sync_writes = false;

  // If true, create the database directory and files if they do not exist
  bool create_if_missing = true;
};

// Key and value size constraints
constexpr size_t kMaxKeySize = 64 * 1024;           // 64 KB
constexpr size_t kMaxValueSize = 16 * 1024 * 1024;  // 16 MB

}  // namespace minilsm

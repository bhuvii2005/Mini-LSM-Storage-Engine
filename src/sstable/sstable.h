#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "minilsm/options.h"
#include "minilsm/status.h"
#include "src/memtable/memtable.h"
#include "src/sstable/bloom.h"
#include "src/util/posix_file.h"
#include "src/util/types.h"

namespace minilsm {

constexpr uint64_t kSstMagicNumber = 0x4D494E494C534D31ULL;  // "MINILSM1"
constexpr size_t kSstFooterSize = 48;

struct BlockHandle {
  uint64_t offset = 0;
  uint64_t size = 0;  // Payload size excluding trailing 4-byte CRC32C
};

struct IndexEntry {
  std::string last_key;
  BlockHandle handle;
};

// Builds an immutable SSTable file:
//   [data block + crc32c]... [bloom block + crc32c] [index block + crc32c] [footer 48B]
class SSTableBuilder {
 public:
  SSTableBuilder(std::unique_ptr<WritableFile> file, const Options& options);

  SSTableBuilder(const SSTableBuilder&) = delete;
  SSTableBuilder& operator=(const SSTableBuilder&) = delete;

  // Keys must be added in strictly increasing memcmp order.
  Status Add(std::string_view key, ValueType type, std::string_view value);

  // Flushes remaining data, writes bloom/index/footer, fsyncs and closes file.
  Status Finish();

  uint64_t FileSize() const { return offset_; }
  uint64_t EntryCount() const { return entry_count_; }
  const std::string& MinKey() const { return min_key_; }
  const std::string& MaxKey() const { return last_key_; }

 private:
  Status FlushDataBlock();
  Status WriteBlockWithCrc(std::string_view payload, BlockHandle* handle_out);

  std::unique_ptr<WritableFile> file_;
  Options options_;

  std::string data_block_;
  std::string min_key_;
  std::string last_key_;
  std::vector<std::string> keys_;
  std::vector<IndexEntry> index_entries_;

  uint64_t offset_ = 0;
  uint64_t entry_count_ = 0;
  bool finished_ = false;
};

// Thread-safe SSTable reader. Keeps index and bloom filter in memory;
// reads data blocks on demand via positional pread().
class SSTableReader {
 public:
  static Status Open(const std::string& path, std::shared_ptr<SSTableReader>* out);

  // Point lookup. Sets *found = true if key exists (either kValue or kDeletion).
  // If block_reads != nullptr, increments it by 1 when a data block is read from disk.
  Status Get(std::string_view key, ValueType* type, std::string* value, bool* found,
             uint64_t* block_reads = nullptr) const;

  uint64_t FileSize() const { return file_->FileSize(); }
  uint64_t EntryCount() const { return entry_count_; }
  const std::string& MinKey() const { return min_key_; }
  const std::string& MaxKey() const { return max_key_; }
  const BloomFilter& Bloom() const { return bloom_; }
  const std::vector<IndexEntry>& Index() const { return index_; }

  struct DecodedEntry {
    ValueType type;
    std::string key;
    std::string value;
  };

  class Iterator {
   public:
    explicit Iterator(std::shared_ptr<const SSTableReader> reader);

    bool Valid() const { return valid_ && status_.ok(); }
    Status status() const { return status_; }

    void SeekToFirst();
    void Seek(std::string_view target);
    void Next();

    std::string_view key() const { return current_key_; }
    std::string_view value() const { return current_value_; }
    ValueType type() const { return current_type_; }

   private:
    bool LoadBlock(size_t block_idx);

    std::shared_ptr<const SSTableReader> reader_;
    size_t block_idx_ = 0;
    size_t entry_idx_ = 0;
    std::vector<DecodedEntry> block_entries_;

    bool valid_ = false;
    Status status_;
    std::string current_key_;
    std::string current_value_;
    ValueType current_type_ = ValueType::kValue;
  };

 private:
  SSTableReader(std::unique_ptr<RandomAccessFile> file, BloomFilter bloom,
                std::vector<IndexEntry> index, std::string min_key, std::string max_key,
                uint64_t entry_count);

  Status ReadAndVerifyBlock(const BlockHandle& handle, std::string* payload) const;
  static Status DecodeBlockEntries(std::string_view payload, std::vector<DecodedEntry>* entries);

  std::unique_ptr<RandomAccessFile> file_;
  BloomFilter bloom_;
  std::vector<IndexEntry> index_;
  std::string min_key_;
  std::string max_key_;
  uint64_t entry_count_ = 0;
};

// Flushes all entries in 'mem' to a new SSTable at 'sst_path'.
Status WriteMemTableToSst(const MemTable& mem, const std::string& sst_path, const Options& options,
                          uint64_t* file_size_out, std::string* min_key_out,
                          std::string* max_key_out);

}  // namespace minilsm

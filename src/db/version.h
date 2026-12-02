#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "minilsm/status.h"
#include "src/memtable/memtable.h"
#include "src/sstable/sstable.h"

namespace minilsm {

struct FileMetaData {
  int level = 0;  // 0 or 1
  uint64_t file_number = 0;
  uint64_t file_size = 0;
  std::string min_key;
  std::string max_key;
  std::shared_ptr<SSTableReader> reader;
};

// Immutable snapshot of all live SSTables at a point in time.
// L0 files are ordered newest-to-oldest (descending file_number).
// L1 files are ordered ascending by min_key and are non-overlapping.
class Version {
 public:
  Version() = default;
  Version(std::vector<FileMetaData> l0_files, std::vector<FileMetaData> l1_files);

  LookupResult Get(std::string_view key, std::string* value, Status* status_out,
                   uint64_t* block_reads = nullptr) const;

  const std::vector<FileMetaData>& L0Files() const { return l0_files_; }
  const std::vector<FileMetaData>& L1Files() const { return l1_files_; }

 private:
  std::vector<FileMetaData> l0_files_;
  std::vector<FileMetaData> l1_files_;
};

}  // namespace minilsm

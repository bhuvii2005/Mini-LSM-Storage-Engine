#include "src/db/version.h"

#include <algorithm>

#include "src/util/comparator.h"

namespace minilsm {

Version::Version(std::vector<FileMetaData> l0_files, std::vector<FileMetaData> l1_files)
    : l0_files_(std::move(l0_files)), l1_files_(std::move(l1_files)) {
  // Ensure L0 is newest-to-oldest (highest file_number first).
  std::sort(l0_files_.begin(), l0_files_.end(), [](const FileMetaData& a, const FileMetaData& b) {
    return a.file_number > b.file_number;
  });
  // Ensure L1 is sorted ascending by min_key.
  std::sort(l1_files_.begin(), l1_files_.end(), [](const FileMetaData& a, const FileMetaData& b) {
    return CompareKeys(a.min_key, b.min_key) < 0;
  });
}

LookupResult Version::Get(std::string_view key, std::string* value, Status* status_out,
                          uint64_t* block_reads) const {
  *status_out = Status::OK();

  // 1. Search L0 newest to oldest
  for (const auto& f : l0_files_) {
    if (CompareKeys(key, f.min_key) < 0 || CompareKeys(key, f.max_key) > 0) {
      continue;
    }
    ValueType type = ValueType::kValue;
    bool found = false;
    Status s = f.reader->Get(key, &type, value, &found, block_reads);
    if (!s.ok()) {
      *status_out = s;
      return LookupResult::kNotFound;
    }
    if (found) {
      return (type == ValueType::kDeletion) ? LookupResult::kDeleted : LookupResult::kFound;
    }
  }

  // 2. Search at most one L1 file via binary search on min_key
  if (!l1_files_.empty()) {
    auto it = std::upper_bound(l1_files_.begin(), l1_files_.end(), key,
                               [](std::string_view target, const FileMetaData& f) {
                                 return CompareKeys(target, f.min_key) < 0;
                               });
    if (it != l1_files_.begin()) {
      --it;
      if (CompareKeys(key, it->max_key) <= 0) {
        ValueType type = ValueType::kValue;
        bool found = false;
        Status s = it->reader->Get(key, &type, value, &found, block_reads);
        if (!s.ok()) {
          *status_out = s;
          return LookupResult::kNotFound;
        }
        if (found) {
          return (type == ValueType::kDeletion) ? LookupResult::kDeleted : LookupResult::kFound;
        }
      }
    }
  }

  return LookupResult::kNotFound;
}

}  // namespace minilsm

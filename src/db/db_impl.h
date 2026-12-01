#pragma once

#include <memory>
#include <mutex>
#include <string>
#include <string_view>

#include "minilsm/options.h"
#include "minilsm/status.h"
#include "src/memtable/memtable.h"
#include "src/util/posix_file.h"
#include "src/wal/wal.h"

namespace minilsm {

class DBImpl {
 public:
  DBImpl(const Options& options, std::string db_path, std::unique_ptr<FileLock> lock);
  ~DBImpl();

  DBImpl(const DBImpl&) = delete;
  DBImpl& operator=(const DBImpl&) = delete;

  Status Recover();

  Status Put(std::string_view key, std::string_view value);
  Status Delete(std::string_view key);
  Status Get(std::string_view key, std::string* value);

 private:
  Status WriteRecord(ValueType type, std::string_view key, std::string_view value);

  const Options options_;
  const std::string db_path_;
  std::unique_ptr<FileLock> lock_;

  // write_mutex_ serializes writers and WAL I/O.
  // mu_ protects in-memory metadata (mem_, fatal_status_) and is never held during disk I/O.
  std::mutex write_mutex_;
  std::mutex mu_;

  std::shared_ptr<MemTable> mem_;
  std::unique_ptr<WalWriter> wal_;
  uint64_t next_file_number_ = 1;
  Status fatal_status_;
};

}  // namespace minilsm

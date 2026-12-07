#pragma once

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

#include "minilsm/iterator.h"
#include "minilsm/options.h"
#include "minilsm/status.h"
#include "src/db/manifest.h"
#include "src/db/version.h"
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
  std::unique_ptr<Iterator> NewIterator();
  void GetStats(uint64_t* bytes_written, uint64_t* block_reads) const;

 private:
  Status WriteRecord(ValueType type, std::string_view key, std::string_view value);
  void BackgroundLoop();
  Status FlushMemTable(const std::shared_ptr<MemTable>& mem, uint64_t old_wal_num);
  Status CompactL0ToL1();

  // Reads next_file_number_ under mu_ and atomically writes MANIFEST.
  // Caller must serialize concurrent MANIFEST updates (background thread or Recover).
  Status PersistManifest(uint64_t current_wal_num, const std::shared_ptr<const Version>& ver);

  const Options options_;
  const std::string db_path_;
  std::unique_ptr<FileLock> lock_;

  // write_mutex_ serializes writers and WAL I/O.
  // mu_ protects in-memory metadata (mem_, imm_, version_, fatal_status_, shutting_down_)
  // and is never held during disk I/O.
  std::mutex write_mutex_;
  std::mutex mu_;
  std::condition_variable bg_cv_;
  std::condition_variable stall_cv_;

  std::shared_ptr<MemTable> mem_;
  std::shared_ptr<MemTable> imm_;
  uint64_t imm_wal_number_ = 0;
  std::shared_ptr<const Version> version_;
  std::unique_ptr<WalWriter> wal_;

  uint64_t current_wal_number_ = 1;
  uint64_t manifest_wal_number_ = 1;
  uint64_t next_file_number_ = 1;
  Status fatal_status_;
  bool shutting_down_ = false;
  std::atomic<uint64_t> bytes_written_{0};
  mutable std::atomic<uint64_t> block_reads_{0};
  std::thread bg_thread_;
};

}  // namespace minilsm

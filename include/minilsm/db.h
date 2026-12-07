#pragma once

#include <memory>
#include <string>
#include <string_view>

#include "minilsm/iterator.h"
#include "minilsm/options.h"
#include "minilsm/status.h"

namespace minilsm {

class DBImpl;

class DB {
 public:
  static Status Open(const Options& options, const std::string& path, std::unique_ptr<DB>* db);

  ~DB();

  DB(const DB&) = delete;
  DB& operator=(const DB&) = delete;

  Status Put(std::string_view key, std::string_view value);
  Status Delete(std::string_view key);
  Status Get(std::string_view key, std::string* value);
  std::unique_ptr<Iterator> NewIterator();

  // Internal/benchmark statistics
  void GetStats(uint64_t* bytes_written, uint64_t* block_reads) const;

 private:
  explicit DB(std::unique_ptr<DBImpl> impl);
  std::unique_ptr<DBImpl> impl_;
};

}  // namespace minilsm

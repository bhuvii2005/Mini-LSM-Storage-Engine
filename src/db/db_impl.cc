#include "src/db/db_impl.h"

#include <algorithm>
#include <vector>

#include "minilsm/db.h"

namespace minilsm {

namespace {

Status ValidateKey(std::string_view key) {
  if (key.empty()) {
    return Status::InvalidArgument("key must not be empty");
  }
  if (key.size() > kMaxKeySize) {
    return Status::InvalidArgument("key exceeds maximum size of 64 KB");
  }
  return Status::OK();
}

}  // namespace

DB::DB(std::unique_ptr<DBImpl> impl) : impl_(std::move(impl)) {}

DB::~DB() = default;

Status DB::Open(const Options& options, const std::string& path, std::unique_ptr<DB>* db) {
  if (db == nullptr) {
    return Status::InvalidArgument("db output pointer must not be null");
  }
  db->reset();

  if (!env::DirExists(path)) {
    if (!options.create_if_missing) {
      return Status::InvalidArgument("database directory does not exist: " + path);
    }
    Status s = env::CreateDirIfMissing(path);
    if (!s.ok()) {
      return s;
    }
  }

  std::unique_ptr<FileLock> lock;
  Status s = FileLock::Acquire(env::LockFileName(path), &lock);
  if (!s.ok()) {
    return s;
  }

  auto impl = std::make_unique<DBImpl>(options, path, std::move(lock));
  s = impl->Recover();
  if (!s.ok()) {
    return s;
  }

  *db = std::unique_ptr<DB>(new DB(std::move(impl)));
  return Status::OK();
}

Status DB::Put(std::string_view key, std::string_view value) {
  return impl_->Put(key, value);
}

Status DB::Delete(std::string_view key) {
  return impl_->Delete(key);
}

Status DB::Get(std::string_view key, std::string* value) {
  return impl_->Get(key, value);
}

// ---------------- DBImpl ----------------

DBImpl::DBImpl(const Options& options, std::string db_path, std::unique_ptr<FileLock> lock)
    : options_(options),
      db_path_(std::move(db_path)),
      lock_(std::move(lock)),
      mem_(std::make_shared<MemTable>()) {}

DBImpl::~DBImpl() {
  if (wal_) {
    (void)wal_->Close();
    wal_.reset();
  }
}

Status DBImpl::Recover() {
  std::vector<std::string> entries;
  Status s = env::ListDir(db_path_, &entries);
  if (!s.ok()) {
    return s;
  }

  std::vector<uint64_t> wal_numbers;
  uint64_t max_file_num = 0;
  for (const auto& name : entries) {
    uint64_t num = 0;
    env::FileType type = env::FileType::kUnknown;
    if (env::ParseFileName(name, &num, &type)) {
      max_file_num = std::max(max_file_num, num);
      if (type == env::FileType::kWal) {
        wal_numbers.push_back(num);
      }
    }
  }

  std::sort(wal_numbers.begin(), wal_numbers.end());

  for (size_t i = 0; i < wal_numbers.size(); ++i) {
    const bool is_last_wal = (i + 1 == wal_numbers.size());
    const std::string wal_path = env::WalFileName(db_path_, wal_numbers[i]);
    s = WalReader::Replay(wal_path, is_last_wal,
                          [this](ValueType type, std::string_view key, std::string_view value) {
                            if (type == ValueType::kValue) {
                              mem_->Put(key, value);
                            } else {
                              mem_->Delete(key);
                            }
                          });
    if (!s.ok()) {
      return s;
    }
  }

  next_file_number_ = max_file_num + 1;
  const uint64_t new_wal_num = next_file_number_++;
  std::unique_ptr<WritableFile> wal_file;
  s = WritableFile::OpenAppend(env::WalFileName(db_path_, new_wal_num), &wal_file);
  if (!s.ok()) {
    return s;
  }
  s = env::SyncDirectory(db_path_);
  if (!s.ok()) {
    return s;
  }

  wal_ = std::make_unique<WalWriter>(std::move(wal_file), options_.sync_writes);
  return Status::OK();
}

Status DBImpl::Put(std::string_view key, std::string_view value) {
  Status s = ValidateKey(key);
  if (!s.ok()) {
    return s;
  }
  if (value.size() > kMaxValueSize) {
    return Status::InvalidArgument("value exceeds maximum size of 16 MB");
  }
  return WriteRecord(ValueType::kValue, key, value);
}

Status DBImpl::Delete(std::string_view key) {
  Status s = ValidateKey(key);
  if (!s.ok()) {
    return s;
  }
  return WriteRecord(ValueType::kDeletion, key, "");
}

Status DBImpl::WriteRecord(ValueType type, std::string_view key, std::string_view value) {
  std::lock_guard<std::mutex> write_lock(write_mutex_);

  std::shared_ptr<MemTable> target_mem;
  {
    std::lock_guard<std::mutex> meta_lock(mu_);
    if (!fatal_status_.ok()) {
      return fatal_status_;
    }
    target_mem = mem_;
  }

  // Append (and optionally fsync) to WAL without holding mu_.
  Status s = wal_->Append(type, key, value);
  if (!s.ok()) {
    // I/O or fsync failure is fatal for this DB handle.
    std::lock_guard<std::mutex> meta_lock(mu_);
    fatal_status_ = s;
    return s;
  }

  if (type == ValueType::kValue) {
    target_mem->Put(key, value);
  } else {
    target_mem->Delete(key);
  }

  return Status::OK();
}

Status DBImpl::Get(std::string_view key, std::string* value) {
  Status s = ValidateKey(key);
  if (!s.ok()) {
    return s;
  }
  if (value == nullptr) {
    return Status::InvalidArgument("value output pointer must not be null");
  }

  std::shared_ptr<MemTable> mem;
  {
    std::lock_guard<std::mutex> meta_lock(mu_);
    mem = mem_;
  }

  LookupResult res = mem->Get(key, value);
  if (res == LookupResult::kFound) {
    return Status::OK();
  }
  return Status::NotFound();
}

}  // namespace minilsm

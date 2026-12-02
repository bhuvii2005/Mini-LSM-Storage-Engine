#include "src/db/db_impl.h"

#include <algorithm>
#include <unordered_set>
#include <vector>

#include "minilsm/db.h"
#include "src/sstable/sstable.h"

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

  // Recovery step 1: flock LOCK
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
      mem_(std::make_shared<MemTable>()),
      version_(std::make_shared<Version>()) {}

DBImpl::~DBImpl() {
  if (wal_) {
    (void)wal_->Close();
    wal_.reset();
  }
}

Status DBImpl::Recover() {
  // Recovery step 2: Delete MANIFEST.tmp if present
  const std::string manifest_tmp = env::ManifestTmpFileName(db_path_);
  if (env::FileExists(manifest_tmp)) {
    Status s = env::DeleteFile(manifest_tmp);
    if (!s.ok()) {
      return s;
    }
  }

  // Recovery step 3: Read MANIFEST (or create fresh DB if absent)
  const std::string manifest_path = env::ManifestFileName(db_path_);
  ManifestState state;
  if (!env::FileExists(manifest_path)) {
    if (!options_.create_if_missing) {
      return Status::InvalidArgument("MANIFEST missing and create_if_missing is false");
    }
    state.current_wal_number = 1;
    state.next_file_number = 2;
    Status s = Manifest::Write(db_path_, state);
    if (!s.ok()) {
      return s;
    }
  } else {
    Status s = Manifest::Read(db_path_, &state);
    if (!s.ok()) {
      return s;
    }
  }

  // Recovery step 4: Verify referenced SSTables exist and have valid footers/blocks
  std::vector<FileMetaData> l0_files;
  std::vector<FileMetaData> l1_files;
  std::unordered_set<uint64_t> live_ssts;

  for (auto& f : state.files) {
    const std::string sst_path = env::SstFileName(db_path_, f.file_number);
    Status s = SSTableReader::Open(sst_path, &f.reader);
    if (!s.ok()) {
      return s;
    }
    live_ssts.insert(f.file_number);
    if (f.level == 0) {
      l0_files.push_back(std::move(f));
    } else {
      l1_files.push_back(std::move(f));
    }
  }

  version_ = std::make_shared<Version>(std::move(l0_files), std::move(l1_files));
  next_file_number_ = state.next_file_number;
  current_wal_number_ = state.current_wal_number;

  // Recovery step 5: Delete .sst files not listed in the MANIFEST (orphans)
  std::vector<std::string> entries;
  Status s = env::ListDir(db_path_, &entries);
  if (!s.ok()) {
    return s;
  }

  std::vector<uint64_t> wal_numbers;
  for (const auto& name : entries) {
    uint64_t num = 0;
    env::FileType type = env::FileType::kUnknown;
    if (!env::ParseFileName(name, &num, &type)) {
      continue;
    }
    if (type == env::FileType::kSst && live_ssts.find(num) == live_ssts.end()) {
      s = env::DeleteFile(env::SstFileName(db_path_, num));
      if (!s.ok()) {
        return s;
      }
    } else if (type == env::FileType::kWal && num >= state.current_wal_number) {
      wal_numbers.push_back(num);
    }
  }

  // Recovery step 6: Replay WALs numbered >= MANIFEST's WAL number, in order
  std::sort(wal_numbers.begin(), wal_numbers.end());
  auto replayed_mem = std::make_shared<MemTable>();
  for (size_t i = 0; i < wal_numbers.size(); ++i) {
    const bool is_last_wal = (i + 1 == wal_numbers.size());
    const std::string wal_path = env::WalFileName(db_path_, wal_numbers[i]);
    s = WalReader::Replay(wal_path, is_last_wal,
                          [&](ValueType type, std::string_view key, std::string_view value) {
                            if (type == ValueType::kValue) {
                              replayed_mem->Put(key, value);
                            } else {
                              replayed_mem->Delete(key);
                            }
                          });
    if (!s.ok()) {
      return s;
    }
  }

  // Recovery step 7: Flush replayed MemTable to L0 if non-empty, start fresh WAL
  if (!replayed_mem->Empty()) {
    const uint64_t sst_num = next_file_number_++;
    const std::string sst_path = env::SstFileName(db_path_, sst_num);
    uint64_t file_size = 0;
    std::string min_key, max_key;
    s = WriteMemTableToSst(*replayed_mem, sst_path, options_, &file_size, &min_key, &max_key);
    if (!s.ok()) {
      return s;
    }

    std::shared_ptr<SSTableReader> reader;
    s = SSTableReader::Open(sst_path, &reader);
    if (!s.ok()) {
      return s;
    }

    std::vector<FileMetaData> new_l0 = version_->L0Files();
    new_l0.push_back({0, sst_num, file_size, std::move(min_key), std::move(max_key), reader});
    version_ = std::make_shared<Version>(std::move(new_l0), version_->L1Files());

    current_wal_number_ = next_file_number_++;
    s = PersistManifest(current_wal_number_, version_);
    if (!s.ok()) {
      return s;
    }

    for (uint64_t wal_num : wal_numbers) {
      (void)env::DeleteFile(env::WalFileName(db_path_, wal_num));
    }
  } else if (!wal_numbers.empty()) {
    current_wal_number_ = next_file_number_++;
    s = PersistManifest(current_wal_number_, version_);
    if (!s.ok()) {
      return s;
    }
    for (uint64_t wal_num : wal_numbers) {
      (void)env::DeleteFile(env::WalFileName(db_path_, wal_num));
    }
  }

  std::unique_ptr<WritableFile> wal_file;
  s = WritableFile::OpenAppend(env::WalFileName(db_path_, current_wal_number_), &wal_file);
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

Status DBImpl::PersistManifest(uint64_t current_wal_num,
                               const std::shared_ptr<const Version>& ver) {
  ManifestState state;
  {
    std::lock_guard<std::mutex> meta_lock(mu_);
    state.next_file_number = next_file_number_;
  }
  state.current_wal_number = current_wal_num;
  for (const auto& f : ver->L0Files()) {
    state.files.push_back(f);
  }
  for (const auto& f : ver->L1Files()) {
    state.files.push_back(f);
  }
  return Manifest::Write(db_path_, state);
}

Status DBImpl::FlushMemTable(const std::shared_ptr<MemTable>& mem, uint64_t old_wal_num) {
  // Crash-safety ordering (spec section 4.7):
  //   1. Write SSTable -> fsync it (WriteMemTableToSst calls Sync+Close).
  //   2. Install new Version and atomically update MANIFEST.
  //   3. Only then delete the old WAL.
  uint64_t sst_num = 0;
  {
    std::lock_guard<std::mutex> meta_lock(mu_);
    sst_num = next_file_number_++;
  }

  const std::string sst_path = env::SstFileName(db_path_, sst_num);
  uint64_t file_size = 0;
  std::string min_key, max_key;
  Status s = WriteMemTableToSst(*mem, sst_path, options_, &file_size, &min_key, &max_key);
  if (!s.ok()) {
    return s;
  }

  std::shared_ptr<SSTableReader> reader;
  s = SSTableReader::Open(sst_path, &reader);
  if (!s.ok()) {
    return s;
  }

  std::shared_ptr<const Version> new_ver;
  uint64_t wal_num_for_manifest = 0;
  {
    std::lock_guard<std::mutex> meta_lock(mu_);
    std::vector<FileMetaData> new_l0 = version_->L0Files();
    new_l0.push_back({0, sst_num, file_size, std::move(min_key), std::move(max_key), reader});
    new_ver = std::make_shared<Version>(std::move(new_l0), version_->L1Files());
    wal_num_for_manifest = current_wal_number_;
  }

  s = PersistManifest(wal_num_for_manifest, new_ver);
  if (!s.ok()) {
    return s;
  }

  {
    std::lock_guard<std::mutex> meta_lock(mu_);
    version_ = new_ver;
    imm_.reset();
  }

  (void)env::DeleteFile(env::WalFileName(db_path_, old_wal_num));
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

  Status s = wal_->Append(type, key, value);
  if (!s.ok()) {
    std::lock_guard<std::mutex> meta_lock(mu_);
    fatal_status_ = s;
    return s;
  }

  if (type == ValueType::kValue) {
    target_mem->Put(key, value);
  } else {
    target_mem->Delete(key);
  }

  if (target_mem->ApproximateMemoryUsage() >= options_.memtable_size_bytes) {
    // Freeze active MemTable, open new MemTable + new WAL, then flush.
    s = wal_->Close();
    if (!s.ok()) {
      std::lock_guard<std::mutex> meta_lock(mu_);
      fatal_status_ = s;
      return s;
    }

    const uint64_t old_wal_num = current_wal_number_;
    uint64_t new_wal_num = 0;
    {
      std::lock_guard<std::mutex> meta_lock(mu_);
      imm_ = target_mem;
      mem_ = std::make_shared<MemTable>();
      new_wal_num = next_file_number_++;
      current_wal_number_ = new_wal_num;
    }

    std::unique_ptr<WritableFile> new_wal_file;
    s = WritableFile::OpenAppend(env::WalFileName(db_path_, new_wal_num), &new_wal_file);
    if (!s.ok()) {
      std::lock_guard<std::mutex> meta_lock(mu_);
      fatal_status_ = s;
      return s;
    }
    s = env::SyncDirectory(db_path_);
    if (!s.ok()) {
      std::lock_guard<std::mutex> meta_lock(mu_);
      fatal_status_ = s;
      return s;
    }
    wal_ = std::make_unique<WalWriter>(std::move(new_wal_file), options_.sync_writes);

    s = FlushMemTable(target_mem, old_wal_num);
    if (!s.ok()) {
      std::lock_guard<std::mutex> meta_lock(mu_);
      fatal_status_ = s;
      return s;
    }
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
  std::shared_ptr<MemTable> imm;
  std::shared_ptr<const Version> ver;
  {
    std::lock_guard<std::mutex> meta_lock(mu_);
    mem = mem_;
    imm = imm_;
    ver = version_;
  }

  // Read path (newest wins): active MemTable -> imm -> L0 -> L1
  LookupResult res = mem->Get(key, value);
  if (res == LookupResult::kFound) {
    return Status::OK();
  }
  if (res == LookupResult::kDeleted) {
    return Status::NotFound();
  }

  if (imm != nullptr) {
    res = imm->Get(key, value);
    if (res == LookupResult::kFound) {
      return Status::OK();
    }
    if (res == LookupResult::kDeleted) {
      return Status::NotFound();
    }
  }

  Status ver_status;
  res = ver->Get(key, value, &ver_status);
  if (!ver_status.ok()) {
    return ver_status;
  }
  if (res == LookupResult::kFound) {
    return Status::OK();
  }
  return Status::NotFound();
}

}  // namespace minilsm

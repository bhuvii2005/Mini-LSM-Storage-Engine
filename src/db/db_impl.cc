#include "src/db/db_impl.h"

#include <algorithm>
#include <queue>
#include <unordered_set>
#include <vector>

#include "minilsm/db.h"
#include "src/db/merging_iterator.h"
#include "src/sstable/sstable.h"
#include "src/util/comparator.h"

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

struct CompactionSource {
  int rank = 0;
  SSTableReader::Iterator iter;
};

struct CompactionHeapCmp {
  bool operator()(const CompactionSource* a, const CompactionSource* b) const {
    const int cmp = CompareKeys(a->iter.key(), b->iter.key());
    if (cmp != 0) {
      return cmp > 0;
    }
    return a->rank > b->rank;
  }
};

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

  // Acquire exclusive process lock before touching any database files.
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

std::unique_ptr<Iterator> DB::NewIterator() {
  return impl_->NewIterator();
}

void DB::GetStats(uint64_t* bytes_written, uint64_t* block_reads) const {
  impl_->GetStats(bytes_written, block_reads);
}

DBImpl::DBImpl(const Options& options, std::string db_path, std::unique_ptr<FileLock> lock)
    : options_(options),
      db_path_(std::move(db_path)),
      lock_(std::move(lock)),
      mem_(std::make_shared<MemTable>()),
      version_(std::make_shared<Version>()) {}

DBImpl::~DBImpl() {
  {
    std::lock_guard<std::mutex> lock(mu_);
    shutting_down_ = true;
    bg_cv_.notify_all();
    stall_cv_.notify_all();
  }
  if (bg_thread_.joinable()) {
    bg_thread_.join();
  }
  if (wal_) {
    (void)wal_->Close();
    wal_.reset();
  }
}

Status DBImpl::Recover() {
  // Clean up any leftover temp manifest from an interrupted atomic rename.
  const std::string manifest_tmp = env::ManifestTmpFileName(db_path_);
  if (env::FileExists(manifest_tmp)) {
    Status s = env::DeleteFile(manifest_tmp);
    if (!s.ok()) {
      return s;
    }
  }

  // Load MANIFEST or initialize a fresh one for a new database.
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

  // Open and verify all SSTables referenced by MANIFEST.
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
  manifest_wal_number_ = state.current_wal_number;

  // Purge orphan .sst files and stale .wal files (< current_wal_number).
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
    } else if (type == env::FileType::kWal) {
      if (num < state.current_wal_number) {
        s = env::DeleteFile(env::WalFileName(db_path_, num));
        if (!s.ok()) {
          return s;
        }
      } else {
        wal_numbers.push_back(num);
      }
    }
  }

  // Replay any WALs at or above MANIFEST's current_wal_number in order.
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

  // Flush recovered MemTable entries to L0 and open a fresh active WAL.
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
    manifest_wal_number_ = current_wal_number_;
    s = PersistManifest(manifest_wal_number_, version_);
    if (!s.ok()) {
      return s;
    }

    for (uint64_t wal_num : wal_numbers) {
      (void)env::DeleteFile(env::WalFileName(db_path_, wal_num));
    }
  } else if (!wal_numbers.empty()) {
    current_wal_number_ = next_file_number_++;
    manifest_wal_number_ = current_wal_number_;
    s = PersistManifest(manifest_wal_number_, version_);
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

  bg_thread_ = std::thread(&DBImpl::BackgroundLoop, this);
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

void DBImpl::BackgroundLoop() {
  while (true) {
    std::shared_ptr<MemTable> mem_to_flush;
    uint64_t old_wal_num = 0;
    bool do_compact = false;

    {
      std::unique_lock<std::mutex> lock(mu_);
      bg_cv_.wait(lock, [this]() {
        return shutting_down_ || !fatal_status_.ok() || imm_ != nullptr ||
               static_cast<int>(version_->L0Files().size()) >= options_.l0_compaction_trigger;
      });
      if (shutting_down_ || !fatal_status_.ok()) {
        break;
      }
      // Flush has priority over compaction
      if (imm_ != nullptr) {
        mem_to_flush = imm_;
        old_wal_num = imm_wal_number_;
      } else if (static_cast<int>(version_->L0Files().size()) >= options_.l0_compaction_trigger) {
        do_compact = true;
      }
    }

    if (mem_to_flush != nullptr) {
      Status s = FlushMemTable(mem_to_flush, old_wal_num);
      if (!s.ok()) {
        std::lock_guard<std::mutex> lock(mu_);
        fatal_status_ = s;
        stall_cv_.notify_all();
        break;
      }
    } else if (do_compact) {
      Status s = CompactL0ToL1();
      if (!s.ok()) {
        std::lock_guard<std::mutex> lock(mu_);
        fatal_status_ = s;
        stall_cv_.notify_all();
        break;
      }
    }
  }
}

Status DBImpl::FlushMemTable(const std::shared_ptr<MemTable>& mem, uint64_t old_wal_num) {
  // Write and fsync the SSTable, atomically update MANIFEST, and only then unlink the old WAL.
  uint64_t sst_num = 0;
  {
    std::lock_guard<std::mutex> meta_lock(mu_);
    sst_num = next_file_number_++;
  }

  const std::string sst_path = env::SstFileName(db_path_, sst_num);
  uint64_t file_size = 0;
  std::string min_key, max_key;
  Status s = WriteMemTableToSst(*mem, sst_path, options_, &file_size, &min_key, &max_key);
  if (s.ok()) {
    bytes_written_.fetch_add(file_size, std::memory_order_relaxed);
  }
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
    manifest_wal_number_ = current_wal_number_;
    wal_num_for_manifest = manifest_wal_number_;
  }

  s = PersistManifest(wal_num_for_manifest, new_ver);
  if (!s.ok()) {
    return s;
  }

  {
    std::lock_guard<std::mutex> meta_lock(mu_);
    version_ = new_ver;
    imm_.reset();
    stall_cv_.notify_all();
    bg_cv_.notify_one();  // Re-check if L0 compaction trigger is now met
  }

  (void)env::DeleteFile(env::WalFileName(db_path_, old_wal_num));
  return Status::OK();
}

Status DBImpl::CompactL0ToL1() {
  std::shared_ptr<const Version> ver;
  {
    std::lock_guard<std::mutex> meta_lock(mu_);
    ver = version_;
  }

  const auto& l0_inputs = ver->L0Files();
  if (l0_inputs.empty()) {
    return Status::OK();
  }

  // Compute overall key range across all L0 inputs
  std::string min_key = l0_inputs[0].min_key;
  std::string max_key = l0_inputs[0].max_key;
  for (size_t i = 1; i < l0_inputs.size(); ++i) {
    if (CompareKeys(l0_inputs[i].min_key, min_key) < 0) {
      min_key = l0_inputs[i].min_key;
    }
    if (CompareKeys(l0_inputs[i].max_key, max_key) > 0) {
      max_key = l0_inputs[i].max_key;
    }
  }

  // Find all overlapping L1 files
  std::vector<FileMetaData> l1_inputs;
  std::vector<FileMetaData> l1_untouched;
  for (const auto& f : ver->L1Files()) {
    if (CompareKeys(f.max_key, min_key) < 0 || CompareKeys(f.min_key, max_key) > 0) {
      l1_untouched.push_back(f);
    } else {
      l1_inputs.push_back(f);
    }
  }

  // Build min-heap over L0 (newest-to-oldest) + overlapping L1
  std::vector<std::unique_ptr<CompactionSource>> sources;
  int rank = 0;
  for (const auto& f : l0_inputs) {
    sources.push_back(std::make_unique<CompactionSource>(
        CompactionSource{rank++, SSTableReader::Iterator(f.reader)}));
  }
  for (const auto& f : l1_inputs) {
    sources.push_back(std::make_unique<CompactionSource>(
        CompactionSource{rank++, SSTableReader::Iterator(f.reader)}));
  }

  std::priority_queue<CompactionSource*, std::vector<CompactionSource*>, CompactionHeapCmp> heap;
  for (auto& src : sources) {
    src->iter.SeekToFirst();
    if (!src->iter.status().ok()) {
      return src->iter.status();
    }
    if (src->iter.Valid()) {
      heap.push(src.get());
    }
  }

  std::vector<FileMetaData> l1_outputs;
  std::unique_ptr<SSTableBuilder> builder;
  uint64_t current_out_num = 0;

  auto finish_current_output = [&]() -> Status {
    if (!builder) {
      return Status::OK();
    }
    Status s = builder->Finish();
    if (!s.ok()) {
      return s;
    }
    const std::string path = env::SstFileName(db_path_, current_out_num);
    std::shared_ptr<SSTableReader> reader;
    s = SSTableReader::Open(path, &reader);
    if (!s.ok()) {
      return s;
    }
    bytes_written_.fetch_add(builder->FileSize(), std::memory_order_relaxed);
    l1_outputs.push_back({1, current_out_num, builder->FileSize(), builder->MinKey(),
                          builder->MaxKey(), std::move(reader)});
    builder.reset();
    return Status::OK();
  };

  while (!heap.empty()) {
    CompactionSource* top = heap.top();
    heap.pop();

    std::string key(top->iter.key());
    const ValueType type = top->iter.type();
    std::string val;
    if (type == ValueType::kValue) {
      val.assign(top->iter.value().data(), top->iter.value().size());
    }

    top->iter.Next();
    if (!top->iter.status().ok()) {
      return top->iter.status();
    }
    if (top->iter.Valid()) {
      heap.push(top);
    }

    // Skip all older sources with the same key
    while (!heap.empty() && CompareKeys(heap.top()->iter.key(), key) == 0) {
      CompactionSource* dup = heap.top();
      heap.pop();
      dup->iter.Next();
      if (!dup->iter.status().ok()) {
        return dup->iter.status();
      }
      if (dup->iter.Valid()) {
        heap.push(dup);
      }
    }

    // Drop tombstones during compaction into L1 (the bottom level)
    if (type == ValueType::kDeletion) {
      continue;
    }

    if (!builder) {
      {
        std::lock_guard<std::mutex> meta_lock(mu_);
        current_out_num = next_file_number_++;
      }
      std::unique_ptr<WritableFile> wf;
      Status s = WritableFile::OpenTruncate(env::SstFileName(db_path_, current_out_num), &wf);
      if (!s.ok()) {
        return s;
      }
      builder = std::make_unique<SSTableBuilder>(std::move(wf), options_);
    }

    Status s = builder->Add(key, ValueType::kValue, val);
    if (!s.ok()) {
      return s;
    }

    if (builder->FileSize() >= options_.target_sstable_size) {
      s = finish_current_output();
      if (!s.ok()) {
        return s;
      }
    }
  }

  Status s = finish_current_output();
  if (!s.ok()) {
    return s;
  }

  // Install new Version and atomically update MANIFEST
  std::vector<FileMetaData> new_l1 = std::move(l1_untouched);
  for (auto& out : l1_outputs) {
    new_l1.push_back(std::move(out));
  }

  std::shared_ptr<const Version> new_ver;
  uint64_t wal_num_for_manifest = 0;
  {
    std::lock_guard<std::mutex> meta_lock(mu_);
    std::unordered_set<uint64_t> compacted_l0;
    for (const auto& f : l0_inputs) {
      compacted_l0.insert(f.file_number);
    }
    std::vector<FileMetaData> remaining_l0;
    for (const auto& f : version_->L0Files()) {
      if (compacted_l0.find(f.file_number) == compacted_l0.end()) {
        remaining_l0.push_back(f);
      }
    }
    new_ver = std::make_shared<Version>(std::move(remaining_l0), std::move(new_l1));
    wal_num_for_manifest = manifest_wal_number_;
  }

  s = PersistManifest(wal_num_for_manifest, new_ver);
  if (!s.ok()) {
    return s;
  }

  {
    std::lock_guard<std::mutex> meta_lock(mu_);
    version_ = new_ver;
    stall_cv_.notify_all();
  }

  // Delete obsolete input SSTables (existing readers keep open fds via shared_ptr<Version>)
  for (const auto& f : l0_inputs) {
    (void)env::DeleteFile(env::SstFileName(db_path_, f.file_number));
  }
  for (const auto& f : l1_inputs) {
    (void)env::DeleteFile(env::SstFileName(db_path_, f.file_number));
  }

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
    std::unique_lock<std::mutex> meta_lock(mu_);
    // Stall if L0 has reached 8 files
    stall_cv_.wait(meta_lock, [this]() {
      return shutting_down_ || !fatal_status_.ok() ||
             static_cast<int>(version_->L0Files().size()) < 8;
    });
    if (!fatal_status_.ok()) {
      return fatal_status_;
    }
    if (shutting_down_) {
      return Status::IOError("DB is shutting down");
    }

    if (mem_->ApproximateDataSize() >= options_.memtable_size_bytes) {
      // Stall if an immutable MemTable is still being flushed
      stall_cv_.wait(meta_lock,
                     [this]() { return shutting_down_ || !fatal_status_.ok() || imm_ == nullptr; });
      if (!fatal_status_.ok()) {
        return fatal_status_;
      }
      if (shutting_down_) {
        return Status::IOError("DB is shutting down");
      }

      const uint64_t old_wal_num = current_wal_number_;
      const uint64_t new_wal_num = next_file_number_++;
      meta_lock.unlock();

      Status s = wal_->Close();
      if (!s.ok()) {
        std::lock_guard<std::mutex> err_lock(mu_);
        fatal_status_ = s;
        stall_cv_.notify_all();
        bg_cv_.notify_all();
        return s;
      }

      std::unique_ptr<WritableFile> new_wal_file;
      s = WritableFile::OpenAppend(env::WalFileName(db_path_, new_wal_num), &new_wal_file);
      if (!s.ok()) {
        std::lock_guard<std::mutex> err_lock(mu_);
        fatal_status_ = s;
        stall_cv_.notify_all();
        bg_cv_.notify_all();
        return s;
      }
      s = env::SyncDirectory(db_path_);
      if (!s.ok()) {
        std::lock_guard<std::mutex> err_lock(mu_);
        fatal_status_ = s;
        stall_cv_.notify_all();
        bg_cv_.notify_all();
        return s;
      }
      auto new_wal = std::make_unique<WalWriter>(std::move(new_wal_file), options_.sync_writes);

      meta_lock.lock();
      if (!fatal_status_.ok()) {
        return fatal_status_;
      }
      if (shutting_down_) {
        return Status::IOError("DB is shutting down");
      }

      wal_ = std::move(new_wal);
      imm_ = mem_;
      imm_wal_number_ = old_wal_num;
      mem_ = std::make_shared<MemTable>();
      current_wal_number_ = new_wal_num;
      bg_cv_.notify_one();
    }

    target_mem = mem_;
  }

  const uint64_t wal_bytes_before = wal_->BytesWritten();
  Status s = wal_->Append(type, key, value);
  if (s.ok()) {
    bytes_written_.fetch_add(wal_->BytesWritten() - wal_bytes_before, std::memory_order_relaxed);
  }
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
  uint64_t reads = 0;
  res = ver->Get(key, value, &ver_status, &reads);
  if (reads > 0) {
    block_reads_.fetch_add(reads, std::memory_order_relaxed);
  }
  if (!ver_status.ok()) {
    return ver_status;
  }
  if (res == LookupResult::kFound) {
    return Status::OK();
  }
  return Status::NotFound();
}

void DBImpl::GetStats(uint64_t* bytes_written, uint64_t* block_reads) const {
  if (bytes_written) *bytes_written = bytes_written_.load(std::memory_order_relaxed);
  if (block_reads) *block_reads = block_reads_.load(std::memory_order_relaxed);
}

std::unique_ptr<Iterator> DBImpl::NewIterator() {
  std::shared_ptr<MemTable> mem;
  std::shared_ptr<MemTable> imm;
  std::shared_ptr<const Version> ver;
  {
    std::lock_guard<std::mutex> meta_lock(mu_);
    mem = mem_;
    imm = imm_;
    ver = version_;
  }
  return std::make_unique<MergingIterator>(std::move(mem), std::move(imm), std::move(ver));
}

}  // namespace minilsm

#include "src/sstable/sstable.h"

#include <algorithm>
#include <cassert>

#include "src/util/coding.h"
#include "src/util/comparator.h"
#include "src/util/crc32c.h"

namespace minilsm {

namespace {
inline bool CheckBlockBounds(uint64_t off, uint64_t size, uint64_t limit) {
  return off <= limit && size <= limit - off && 4 <= limit - off - size;
}
}  // namespace

// ---------------- SSTableBuilder ----------------

SSTableBuilder::SSTableBuilder(std::unique_ptr<WritableFile> file, const Options& options)
    : file_(std::move(file)), options_(options) {}

Status SSTableBuilder::Add(std::string_view key, ValueType type, std::string_view value) {
  assert(!finished_);
  assert(entry_count_ == 0 || CompareKeys(last_key_, key) < 0);

  if (entry_count_ == 0) {
    min_key_.assign(key.data(), key.size());
  }
  last_key_.assign(key.data(), key.size());
  keys_.emplace_back(key.data(), key.size());
  ++entry_count_;

  // Data block entry: [type u8][key_len varint][val_len varint][key][value]
  data_block_.push_back(static_cast<char>(type));
  PutVarint32(&data_block_, static_cast<uint32_t>(key.size()));
  PutVarint32(&data_block_, static_cast<uint32_t>(value.size()));
  data_block_.append(key.data(), key.size());
  data_block_.append(value.data(), value.size());

  if (data_block_.size() >= options_.block_size_bytes) {
    return FlushDataBlock();
  }
  return Status::OK();
}

Status SSTableBuilder::FlushDataBlock() {
  if (data_block_.empty()) {
    return Status::OK();
  }
  BlockHandle handle;
  Status s = WriteBlockWithCrc(data_block_, &handle);
  if (!s.ok()) {
    return s;
  }
  index_entries_.push_back({last_key_, handle});
  data_block_.clear();
  return Status::OK();
}

Status SSTableBuilder::WriteBlockWithCrc(std::string_view payload, BlockHandle* handle_out) {
  handle_out->offset = offset_;
  handle_out->size = payload.size();

  Status s = file_->Append(payload);
  if (!s.ok()) {
    return s;
  }

  const uint32_t crc = crc32c::Value(payload.data(), payload.size());
  char crc_buf[4];
  EncodeFixed32(crc_buf, crc);
  s = file_->Append(std::string_view(crc_buf, 4));
  if (!s.ok()) {
    return s;
  }

  offset_ += payload.size() + 4;
  return Status::OK();
}

Status SSTableBuilder::Finish() {
  if (finished_) {
    return Status::OK();
  }
  finished_ = true;

  Status s = FlushDataBlock();
  if (!s.ok()) {
    return s;
  }

  // 1. Bloom block
  BloomFilter bloom = BloomFilter::Build(keys_, options_.bloom_bits_per_key);
  std::string bloom_bytes = bloom.Serialize();
  BlockHandle bloom_handle;
  s = WriteBlockWithCrc(bloom_bytes, &bloom_handle);
  if (!s.ok()) {
    return s;
  }

  // 2. Index block: [min_key][max_key][index entries...]
  std::string index_bytes;
  PutVarint32(&index_bytes, static_cast<uint32_t>(min_key_.size()));
  index_bytes.append(min_key_);
  PutVarint32(&index_bytes, static_cast<uint32_t>(last_key_.size()));
  index_bytes.append(last_key_);

  for (const auto& entry : index_entries_) {
    PutVarint32(&index_bytes, static_cast<uint32_t>(entry.last_key.size()));
    index_bytes.append(entry.last_key);
    PutFixed64(&index_bytes, entry.handle.offset);
    PutFixed64(&index_bytes, entry.handle.size);
  }

  BlockHandle index_handle;
  s = WriteBlockWithCrc(index_bytes, &index_handle);
  if (!s.ok()) {
    return s;
  }

  // 3. Footer (48 bytes)
  std::string footer;
  footer.reserve(kSstFooterSize);
  PutFixed64(&footer, bloom_handle.offset);
  PutFixed64(&footer, bloom_handle.size);
  PutFixed64(&footer, index_handle.offset);
  PutFixed64(&footer, index_handle.size);
  PutFixed64(&footer, entry_count_);
  PutFixed64(&footer, kSstMagicNumber);
  assert(footer.size() == kSstFooterSize);

  s = file_->Append(footer);
  if (!s.ok()) {
    return s;
  }
  offset_ += footer.size();

  s = file_->Sync();
  if (!s.ok()) {
    return s;
  }
  return file_->Close();
}

// ---------------- SSTableReader ----------------

SSTableReader::SSTableReader(std::unique_ptr<RandomAccessFile> file, BloomFilter bloom,
                             std::vector<IndexEntry> index, std::string min_key,
                             std::string max_key, uint64_t entry_count)
    : file_(std::move(file)),
      bloom_(std::move(bloom)),
      index_(std::move(index)),
      min_key_(std::move(min_key)),
      max_key_(std::move(max_key)),
      entry_count_(entry_count) {}

Status SSTableReader::ReadAndVerifyBlock(const BlockHandle& handle, std::string* payload) const {
  if (!CheckBlockBounds(handle.offset, handle.size, file_->FileSize())) {
    return Status::Corruption("SSTable block handle out of file bounds");
  }

  std::string raw;
  Status s = file_->Read(handle.offset, handle.size + 4, &raw);
  if (!s.ok()) {
    return s;
  }

  const uint32_t expected_crc = DecodeFixed32(raw.data() + handle.size);
  const uint32_t actual_crc = crc32c::Value(raw.data(), handle.size);
  if (actual_crc != expected_crc) {
    return Status::Corruption("SSTable block CRC mismatch");
  }

  raw.resize(handle.size);
  *payload = std::move(raw);
  return Status::OK();
}

Status SSTableReader::DecodeBlockEntries(std::string_view payload,
                                         std::vector<DecodedEntry>* entries) {
  entries->clear();
  while (!payload.empty()) {
    const uint8_t raw_type = static_cast<uint8_t>(payload[0]);
    payload.remove_prefix(1);
    if (raw_type != static_cast<uint8_t>(ValueType::kValue) &&
        raw_type != static_cast<uint8_t>(ValueType::kDeletion)) {
      return Status::Corruption("invalid entry type in SSTable data block");
    }

    uint32_t key_len = 0;
    uint32_t val_len = 0;
    if (!GetVarint32(&payload, &key_len) || !GetVarint32(&payload, &val_len)) {
      return Status::Corruption("corrupt varint in SSTable data block");
    }
    if (key_len > payload.size() || val_len > payload.size() - key_len) {
      return Status::Corruption("truncated key/value in SSTable data block");
    }

    std::string key(payload.substr(0, key_len));
    payload.remove_prefix(key_len);
    std::string val(payload.substr(0, val_len));
    payload.remove_prefix(val_len);

    entries->push_back({static_cast<ValueType>(raw_type), std::move(key), std::move(val)});
  }
  return Status::OK();
}

Status SSTableReader::Open(const std::string& path, std::shared_ptr<SSTableReader>* out) {
  std::unique_ptr<RandomAccessFile> file;
  Status s = RandomAccessFile::Open(path, &file);
  if (!s.ok()) {
    return s;
  }

  const uint64_t file_size = file->FileSize();
  if (file_size < kSstFooterSize) {
    return Status::Corruption("SSTable too small for footer: " + path);
  }

  std::string footer;
  s = file->Read(file_size - kSstFooterSize, kSstFooterSize, &footer);
  if (!s.ok()) {
    return s;
  }

  const uint64_t bloom_offset = DecodeFixed64(footer.data() + 0);
  const uint64_t bloom_size = DecodeFixed64(footer.data() + 8);
  const uint64_t index_offset = DecodeFixed64(footer.data() + 16);
  const uint64_t index_size = DecodeFixed64(footer.data() + 24);
  const uint64_t entry_count = DecodeFixed64(footer.data() + 32);
  const uint64_t magic = DecodeFixed64(footer.data() + 40);

  if (magic != kSstMagicNumber) {
    return Status::Corruption("invalid SSTable magic number: " + path);
  }

  const uint64_t data_limit = file_size - kSstFooterSize;
  if (!CheckBlockBounds(bloom_offset, bloom_size, data_limit) ||
      !CheckBlockBounds(index_offset, index_size, data_limit)) {
    return Status::Corruption("SSTable footer offsets out of bounds: " + path);
  }

  SSTableReader temp(std::move(file), {}, {}, "", "", entry_count);

  // Read & verify bloom block
  std::string bloom_payload;
  s = temp.ReadAndVerifyBlock({bloom_offset, bloom_size}, &bloom_payload);
  if (!s.ok()) {
    return s;
  }
  BloomFilter bloom;
  if (!BloomFilter::Deserialize(bloom_payload, &bloom)) {
    return Status::Corruption("corrupt Bloom filter block: " + path);
  }

  // Read & verify index block
  std::string index_payload;
  s = temp.ReadAndVerifyBlock({index_offset, index_size}, &index_payload);
  if (!s.ok()) {
    return s;
  }

  std::string_view sv(index_payload);
  uint32_t min_len = 0;
  if (!GetVarint32(&sv, &min_len) || min_len > sv.size()) {
    return Status::Corruption("corrupt min_key in SSTable index: " + path);
  }
  std::string min_key(sv.substr(0, min_len));
  sv.remove_prefix(min_len);

  uint32_t max_len = 0;
  if (!GetVarint32(&sv, &max_len) || max_len > sv.size()) {
    return Status::Corruption("corrupt max_key in SSTable index: " + path);
  }
  std::string max_key(sv.substr(0, max_len));
  sv.remove_prefix(max_len);

  std::vector<IndexEntry> index_entries;
  while (!sv.empty()) {
    uint32_t klen = 0;
    if (!GetVarint32(&sv, &klen) || klen > sv.size()) {
      return Status::Corruption("corrupt index key in SSTable: " + path);
    }
    std::string last_key(sv.substr(0, klen));
    sv.remove_prefix(klen);

    if (sv.size() < 16) {
      return Status::Corruption("truncated index handle in SSTable: " + path);
    }
    const uint64_t off = DecodeFixed64(sv.data());
    const uint64_t sz = DecodeFixed64(sv.data() + 8);
    sv.remove_prefix(16);

    if (!CheckBlockBounds(off, sz, bloom_offset)) {
      return Status::Corruption("data block handle out of bounds in SSTable: " + path);
    }
    index_entries.push_back({std::move(last_key), {off, sz}});
  }

  *out = std::shared_ptr<SSTableReader>(
      new SSTableReader(std::move(temp.file_), std::move(bloom), std::move(index_entries),
                        std::move(min_key), std::move(max_key), entry_count));
  return Status::OK();
}

Status SSTableReader::Get(std::string_view key, ValueType* type, std::string* value, bool* found,
                          uint64_t* block_reads) const {
  *found = false;
  if (index_.empty() || CompareKeys(key, min_key_) < 0 || CompareKeys(key, max_key_) > 0) {
    return Status::OK();
  }

  if (!bloom_.MayContain(key)) {
    return Status::OK();
  }

  auto it = std::lower_bound(index_.begin(), index_.end(), key,
                             [](const IndexEntry& entry, std::string_view target) {
                               return CompareKeys(entry.last_key, target) < 0;
                             });
  if (it == index_.end()) {
    return Status::OK();
  }

  if (block_reads != nullptr) {
    ++(*block_reads);
  }

  std::string payload;
  Status s = ReadAndVerifyBlock(it->handle, &payload);
  if (!s.ok()) {
    return s;
  }

  std::vector<DecodedEntry> entries;
  s = DecodeBlockEntries(payload, &entries);
  if (!s.ok()) {
    return s;
  }

  auto entry_it = std::lower_bound(entries.begin(), entries.end(), key,
                                   [](const DecodedEntry& e, std::string_view target) {
                                     return CompareKeys(e.key, target) < 0;
                                   });

  if (entry_it != entries.end() && CompareKeys(entry_it->key, key) == 0) {
    *found = true;
    *type = entry_it->type;
    if (entry_it->type == ValueType::kValue && value != nullptr) {
      *value = entry_it->value;
    }
  }
  return Status::OK();
}

// ---------------- SSTableReader::Iterator ----------------

SSTableReader::Iterator::Iterator(std::shared_ptr<const SSTableReader> reader)
    : reader_(std::move(reader)) {}

bool SSTableReader::Iterator::LoadBlock(size_t block_idx) {
  if (block_idx >= reader_->index_.size()) {
    valid_ = false;
    return false;
  }
  std::string payload;
  status_ = reader_->ReadAndVerifyBlock(reader_->index_[block_idx].handle, &payload);
  if (!status_.ok()) {
    valid_ = false;
    return false;
  }
  status_ = DecodeBlockEntries(payload, &block_entries_);
  if (!status_.ok()) {
    valid_ = false;
    return false;
  }
  if (block_entries_.empty()) {
    valid_ = false;
    status_ = Status::Corruption("empty data block in SSTable");
    return false;
  }
  block_idx_ = block_idx;
  return true;
}

void SSTableReader::Iterator::SeekToFirst() {
  status_ = Status::OK();
  if (reader_->index_.empty()) {
    valid_ = false;
    return;
  }
  if (!LoadBlock(0)) {
    return;
  }
  entry_idx_ = 0;
  current_key_ = block_entries_[0].key;
  current_value_ = block_entries_[0].value;
  current_type_ = block_entries_[0].type;
  valid_ = true;
}

void SSTableReader::Iterator::Seek(std::string_view target) {
  status_ = Status::OK();
  const auto& idx = reader_->index_;
  auto it = std::lower_bound(idx.begin(), idx.end(), target,
                             [](const IndexEntry& entry, std::string_view t) {
                               return CompareKeys(entry.last_key, t) < 0;
                             });
  if (it == idx.end()) {
    valid_ = false;
    return;
  }
  const size_t b_idx = static_cast<size_t>(it - idx.begin());
  if (!LoadBlock(b_idx)) {
    return;
  }
  auto e_it = std::lower_bound(
      block_entries_.begin(), block_entries_.end(), target,
      [](const DecodedEntry& e, std::string_view t) { return CompareKeys(e.key, t) < 0; });
  if (e_it == block_entries_.end()) {
    valid_ = false;
    return;
  }
  entry_idx_ = static_cast<size_t>(e_it - block_entries_.begin());
  current_key_ = e_it->key;
  current_value_ = e_it->value;
  current_type_ = e_it->type;
  valid_ = true;
}

void SSTableReader::Iterator::Next() {
  assert(Valid());
  ++entry_idx_;
  if (entry_idx_ >= block_entries_.size()) {
    if (!LoadBlock(block_idx_ + 1)) {
      return;
    }
    entry_idx_ = 0;
  }
  current_key_ = block_entries_[entry_idx_].key;
  current_value_ = block_entries_[entry_idx_].value;
  current_type_ = block_entries_[entry_idx_].type;
  valid_ = true;
}

Status WriteMemTableToSst(const MemTable& mem, const std::string& sst_path, const Options& options,
                          uint64_t* file_size_out, std::string* min_key_out,
                          std::string* max_key_out) {
  std::unique_ptr<WritableFile> file;
  Status s = WritableFile::OpenTruncate(sst_path, &file);
  if (!s.ok()) {
    return s;
  }

  SSTableBuilder builder(std::move(file), options);
  auto it = mem.NewIterator();
  for (it.SeekToFirst(); it.Valid(); it.Next()) {
    s = builder.Add(it.key(), it.type(), it.value());
    if (!s.ok()) {
      return s;
    }
  }

  s = builder.Finish();
  if (!s.ok()) {
    return s;
  }

  if (file_size_out != nullptr) {
    *file_size_out = builder.FileSize();
  }
  if (min_key_out != nullptr) {
    *min_key_out = builder.MinKey();
  }
  if (max_key_out != nullptr) {
    *max_key_out = builder.MaxKey();
  }
  return Status::OK();
}

}  // namespace minilsm

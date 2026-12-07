#include "src/wal/wal.h"

#include <algorithm>
#include <cassert>

#include "minilsm/options.h"
#include "src/util/coding.h"
#include "src/util/crc32c.h"

namespace minilsm {

namespace {

// Header is [crc32c u32][length u32]
constexpr size_t kWalHeaderSize = 8;
// Max possible payload: type(1) + key_len(5) + key(64KB) + val_len(5) + val(16MB)
constexpr uint32_t kMaxWalPayloadSize =
    1 + kMaxVarint32Length + kMaxKeySize + kMaxVarint32Length + kMaxValueSize;

}  // namespace

WalWriter::WalWriter(std::unique_ptr<WritableFile> file, bool sync_writes)
    : file_(std::move(file)), sync_writes_(sync_writes) {}

WalWriter::~WalWriter() {
  if (!closed_ && file_) {
    (void)Close();
  }
}

Status WalWriter::Append(ValueType type, std::string_view key, std::string_view value) {
  if (closed_ || !file_) {
    return Status::IOError("WAL writer is closed");
  }

  std::string payload;
  payload.reserve(1 + kMaxVarint32Length + key.size() +
                  (type == ValueType::kValue ? kMaxVarint32Length + value.size() : 0));

  payload.push_back(static_cast<char>(type));
  PutVarint32(&payload, static_cast<uint32_t>(key.size()));
  payload.append(key.data(), key.size());
  if (type == ValueType::kValue) {
    PutVarint32(&payload, static_cast<uint32_t>(value.size()));
    payload.append(value.data(), value.size());
  }

  // Build [crc32c u32][length u32][payload] in a single buffer so write() is atomic
  // for small records and avoids extra syscalls.
  std::string record;
  record.resize(kWalHeaderSize);
  EncodeFixed32(&record[4], static_cast<uint32_t>(payload.size()));
  record.append(payload);

  // CRC covers everything after the CRC field: [length u32][payload].
  const uint32_t crc = crc32c::Value(record.data() + 4, record.size() - 4);
  EncodeFixed32(&record[0], crc);

  Status s = file_->Append(record);
  if (!s.ok()) {
    return s;
  }

  if (sync_writes_) {
    s = file_->Sync();
    if (!s.ok()) {
      return s;
    }
  }
  return Status::OK();
}

Status WalWriter::Sync() {
  if (closed_ || !file_) {
    return Status::IOError("WAL writer is closed");
  }
  return file_->Sync();
}

Status WalWriter::Close() {
  if (closed_) {
    return Status::OK();
  }
  closed_ = true;
  if (!file_) {
    return Status::OK();
  }
  // Always flush to disk on close, even when per-write sync is disabled.
  Status s = file_->Sync();
  Status close_s = file_->Close();
  if (!s.ok()) {
    return s;
  }
  return close_s;
}

Status WalReader::Replay(const std::string& path, bool is_last_wal, const RecordCallback& cb) {
  std::unique_ptr<SequentialFile> file;
  Status s = SequentialFile::Open(path, &file);
  if (!s.ok()) {
    return s;
  }

  uint64_t file_size = 0;
  s = file->GetSize(&file_size);
  if (!s.ok()) {
    return s;
  }

  uint64_t offset = 0;
  while (offset < file_size) {
    std::string header;
    s = file->Read(kWalHeaderSize, &header);
    if (!s.ok()) {
      return s;
    }
    if (header.empty()) {
      break;
    }
    if (header.size() < kWalHeaderSize) {
      if (is_last_wal) {
        return env::TruncateFile(path, offset);
      }
      return Status::Corruption("truncated WAL record header in " + path);
    }

    const uint32_t expected_crc = DecodeFixed32(header.data());
    const uint32_t payload_len = DecodeFixed32(header.data() + 4);

    if (payload_len == 0) {
      if (is_last_wal) {
        bool all_zero = std::all_of(header.begin(), header.end(), [](char c) { return c == '\0'; });
        if (all_zero) {
          const uint64_t remaining_bytes = file_size - (offset + kWalHeaderSize);
          std::string rest;
          if (remaining_bytes > 0) {
            s = file->Read(remaining_bytes, &rest);
            if (!s.ok()) {
              return s;
            }
            all_zero = (rest.size() == remaining_bytes) &&
                       std::all_of(rest.begin(), rest.end(), [](char c) { return c == '\0'; });
          }
          if (all_zero) {
            return env::TruncateFile(path, offset);
          }
        }
      }
      return Status::Corruption("invalid WAL record length in " + path);
    }

    if (payload_len > kMaxWalPayloadSize) {
      if (is_last_wal && offset + kWalHeaderSize == file_size) {
        return env::TruncateFile(path, offset);
      }
      return Status::Corruption("invalid WAL record length in " + path);
    }

    const uint64_t remaining = file_size - (offset + kWalHeaderSize);
    if (payload_len > remaining) {
      if (is_last_wal) {
        return env::TruncateFile(path, offset);
      }
      return Status::Corruption("truncated WAL record payload in " + path);
    }

    std::string payload;
    s = file->Read(payload_len, &payload);
    if (!s.ok()) {
      return s;
    }
    if (payload.size() < payload_len) {
      if (is_last_wal) {
        return env::TruncateFile(path, offset);
      }
      return Status::Corruption("unexpected EOF in WAL record payload in " + path);
    }

    // Verify CRC over [length u32][payload].
    uint32_t actual_crc = crc32c::Value(header.data() + 4, 4);
    actual_crc = crc32c::Extend(actual_crc, payload.data(), payload.size());

    const uint64_t record_end = offset + kWalHeaderSize + payload_len;
    if (actual_crc != expected_crc) {
      // Only a bad-CRC record at the exact tail of the last WAL is a torn write.
      if (is_last_wal && record_end == file_size) {
        return env::TruncateFile(path, offset);
      }
      return Status::Corruption("WAL record CRC mismatch in " + path);
    }

    // Decode payload: [type u8][key_len varint][key]([val_len varint][value])
    std::string_view sv(payload);
    const uint8_t raw_type = static_cast<uint8_t>(sv[0]);
    sv.remove_prefix(1);

    if (raw_type != static_cast<uint8_t>(ValueType::kValue) &&
        raw_type != static_cast<uint8_t>(ValueType::kDeletion)) {
      return Status::Corruption("unknown WAL record type in " + path);
    }
    const ValueType type = static_cast<ValueType>(raw_type);

    uint32_t key_len = 0;
    if (!GetVarint32(&sv, &key_len) || key_len > sv.size()) {
      return Status::Corruption("corrupt WAL key length in " + path);
    }
    std::string_view key = sv.substr(0, key_len);
    sv.remove_prefix(key_len);

    std::string_view value;
    if (type == ValueType::kValue) {
      uint32_t val_len = 0;
      if (!GetVarint32(&sv, &val_len) || val_len > sv.size()) {
        return Status::Corruption("corrupt WAL value length in " + path);
      }
      value = sv.substr(0, val_len);
      sv.remove_prefix(val_len);
    }

    if (!sv.empty()) {
      return Status::Corruption("trailing bytes in WAL record in " + path);
    }

    cb(type, key, value);
    offset = record_end;
  }

  return Status::OK();
}

}  // namespace minilsm

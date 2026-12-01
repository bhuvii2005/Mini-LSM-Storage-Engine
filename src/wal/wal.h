#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include "minilsm/status.h"
#include "src/util/posix_file.h"
#include "src/util/types.h"

namespace minilsm {

// WAL record format (spec section 4.3):
//   [crc32c u32][length u32][type u8][key_len varint32][key][val_len varint32][value]
//   (Delete has no val_len/value part.)
//   'length' is the byte size of everything after [length u32].
//   'crc32c' covers [length u32] + payload.
class WalWriter {
 public:
  WalWriter(std::unique_ptr<WritableFile> file, bool sync_writes);
  ~WalWriter();

  WalWriter(const WalWriter&) = delete;
  WalWriter& operator=(const WalWriter&) = delete;

  Status Append(ValueType type, std::string_view key, std::string_view value);
  Status Sync();
  Status Close();

  uint64_t BytesWritten() const { return file_ ? file_->BytesWritten() : 0; }

 private:
  std::unique_ptr<WritableFile> file_;
  bool sync_writes_;
  bool closed_ = false;
};

class WalReader {
 public:
  using RecordCallback =
      std::function<void(ValueType type, std::string_view key, std::string_view value)>;

  // Replays all valid records in 'path', invoking 'cb' for each record in order.
  // If 'is_last_wal' is true, a short record or bad-CRC record at the exact tail
  // of the file is treated as a torn write: the file is truncated to the start of
  // that incomplete record and Status::OK() is returned.
  // Any corruption earlier in the file or in a non-last WAL returns Status::Corruption.
  static Status Replay(const std::string& path, bool is_last_wal, const RecordCallback& cb);
};

}  // namespace minilsm

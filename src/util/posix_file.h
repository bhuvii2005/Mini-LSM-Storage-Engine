#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "minilsm/status.h"

namespace minilsm {

// RAII wrapper for sequential append-only writes via POSIX open/write/fsync/close.
// Loops on EINTR and short writes.
class WritableFile {
 public:
  WritableFile(int fd, std::string path);
  ~WritableFile();

  WritableFile(const WritableFile&) = delete;
  WritableFile& operator=(const WritableFile&) = delete;

  static Status OpenAppend(const std::string& path, std::unique_ptr<WritableFile>* out);
  static Status OpenTruncate(const std::string& path, std::unique_ptr<WritableFile>* out);

  Status Append(std::string_view data);
  Status Sync();
  Status Close();

  uint64_t BytesWritten() const { return bytes_written_; }
  const std::string& Path() const { return path_; }

 private:
  int fd_;
  std::string path_;
  uint64_t bytes_written_ = 0;
  bool closed_ = false;
};

// RAII wrapper for sequential reads via POSIX open/read/close.
class SequentialFile {
 public:
  SequentialFile(int fd, std::string path);
  ~SequentialFile();

  SequentialFile(const SequentialFile&) = delete;
  SequentialFile& operator=(const SequentialFile&) = delete;

  static Status Open(const std::string& path, std::unique_ptr<SequentialFile>* out);

  // Reads up to 'n' bytes into *result (clears *result first).
  // If EOF is reached before 'n' bytes, *result will have fewer than 'n' bytes and Status::OK().
  Status Read(size_t n, std::string* result);
  Status GetSize(uint64_t* size) const;

 private:
  int fd_;
  std::string path_;
};

// RAII wrapper for positional reads via POSIX pread (thread-safe for concurrent readers).
class RandomAccessFile {
 public:
  RandomAccessFile(int fd, std::string path, uint64_t file_size);
  ~RandomAccessFile();

  RandomAccessFile(const RandomAccessFile&) = delete;
  RandomAccessFile& operator=(const RandomAccessFile&) = delete;

  static Status Open(const std::string& path, std::unique_ptr<RandomAccessFile>* out);

  // Reads exactly 'n' bytes starting at 'offset' into *result.
  // Returns IOError/Corruption if EOF is encountered before 'n' bytes.
  Status Read(uint64_t offset, size_t n, std::string* result) const;

  uint64_t FileSize() const { return file_size_; }
  const std::string& Path() const { return path_; }

 private:
  int fd_;
  std::string path_;
  uint64_t file_size_;
};

// RAII advisory exclusive lock on LOCK file using POSIX flock(LOCK_EX | LOCK_NB).
class FileLock {
 public:
  explicit FileLock(int fd);
  ~FileLock();

  FileLock(const FileLock&) = delete;
  FileLock& operator=(const FileLock&) = delete;

  static Status Acquire(const std::string& path, std::unique_ptr<FileLock>* out);

 private:
  int fd_;
};

// POSIX filesystem helpers
namespace env {

Status CreateDirIfMissing(const std::string& dir);
bool DirExists(const std::string& dir);
bool FileExists(const std::string& path);
Status DeleteFile(const std::string& path);
Status RenameFile(const std::string& src, const std::string& dst);
Status TruncateFile(const std::string& path, uint64_t size);
Status SyncDirectory(const std::string& dir);
Status GetFileSize(const std::string& path, uint64_t* size);
Status ListDir(const std::string& dir, std::vector<std::string>* entries);

// Standard DB file naming helpers
std::string LockFileName(const std::string& db_path);
std::string ManifestFileName(const std::string& db_path);
std::string ManifestTmpFileName(const std::string& db_path);
std::string WalFileName(const std::string& db_path, uint64_t number);
std::string SstFileName(const std::string& db_path, uint64_t number);

enum class FileType {
  kWal,
  kSst,
  kManifest,
  kManifestTmp,
  kLock,
  kUnknown,
};

bool ParseFileName(const std::string& filename, uint64_t* number, FileType* type);

}  // namespace env

}  // namespace minilsm

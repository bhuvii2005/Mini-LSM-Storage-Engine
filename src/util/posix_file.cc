#include "src/util/posix_file.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cctype>
#include <cstring>
#include <iomanip>
#include <sstream>

namespace minilsm {

namespace {

Status PosixError(const std::string& context, int err_number) {
  return Status::IOError(context + ": " + std::strerror(err_number));
}

Status OpenInternal(const std::string& path, int flags, mode_t mode, int* fd_out) {
  int fd = -1;
  do {
    fd = ::open(path.c_str(), flags, mode);
  } while (fd < 0 && errno == EINTR);
  if (fd < 0) {
    return PosixError("open(" + path + ")", errno);
  }
  *fd_out = fd;
  return Status::OK();
}

}  // namespace

// ---------------- WritableFile ----------------

WritableFile::WritableFile(int fd, std::string path) : fd_(fd), path_(std::move(path)) {}

WritableFile::~WritableFile() {
  if (!closed_ && fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
    closed_ = true;
  }
}

Status WritableFile::OpenAppend(const std::string& path, std::unique_ptr<WritableFile>* out) {
  int fd = -1;
  Status s = OpenInternal(path, O_WRONLY | O_CREAT | O_APPEND, 0644, &fd);
  if (!s.ok()) {
    return s;
  }
  *out = std::make_unique<WritableFile>(fd, path);
  return Status::OK();
}

Status WritableFile::OpenTruncate(const std::string& path, std::unique_ptr<WritableFile>* out) {
  int fd = -1;
  Status s = OpenInternal(path, O_WRONLY | O_CREAT | O_TRUNC, 0644, &fd);
  if (!s.ok()) {
    return s;
  }
  *out = std::make_unique<WritableFile>(fd, path);
  return Status::OK();
}

Status WritableFile::Append(std::string_view data) {
  const char* ptr = data.data();
  size_t remaining = data.size();
  while (remaining > 0) {
    ssize_t written = ::write(fd_, ptr, remaining);
    if (written < 0) {
      if (errno == EINTR) {
        continue;
      }
      return PosixError("write(" + path_ + ")", errno);
    }
    if (written == 0) {
      return Status::IOError("write(" + path_ + ") returned 0 bytes");
    }
    ptr += written;
    remaining -= static_cast<size_t>(written);
    bytes_written_ += static_cast<uint64_t>(written);
  }
  return Status::OK();
}

Status WritableFile::Sync() {
  while (::fsync(fd_) < 0) {
    if (errno == EINTR) {
      continue;
    }
    return PosixError("fsync(" + path_ + ")", errno);
  }
  return Status::OK();
}

Status WritableFile::Close() {
  if (closed_) {
    return Status::OK();
  }
  closed_ = true;
  int fd = fd_;
  fd_ = -1;
  // On Linux, close() always releases the file descriptor even if EINTR occurs;
  // retrying close() can accidentally close a reused fd in multithreaded programs.
  if (::close(fd) < 0 && errno != EINTR) {
    return PosixError("close(" + path_ + ")", errno);
  }
  return Status::OK();
}

// ---------------- SequentialFile ----------------

SequentialFile::SequentialFile(int fd, std::string path) : fd_(fd), path_(std::move(path)) {}

SequentialFile::~SequentialFile() {
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
}

Status SequentialFile::Open(const std::string& path, std::unique_ptr<SequentialFile>* out) {
  int fd = -1;
  Status s = OpenInternal(path, O_RDONLY, 0, &fd);
  if (!s.ok()) {
    return s;
  }
  *out = std::make_unique<SequentialFile>(fd, path);
  return Status::OK();
}

Status SequentialFile::Read(size_t n, std::string* result) {
  result->clear();
  if (n == 0) {
    return Status::OK();
  }
  result->resize(n);
  size_t total_read = 0;
  while (total_read < n) {
    ssize_t r = ::read(fd_, &(*result)[total_read], n - total_read);
    if (r < 0) {
      if (errno == EINTR) {
        continue;
      }
      result->clear();
      return PosixError("read(" + path_ + ")", errno);
    }
    if (r == 0) {
      break;  // EOF
    }
    total_read += static_cast<size_t>(r);
  }
  result->resize(total_read);
  return Status::OK();
}

Status SequentialFile::GetSize(uint64_t* size) const {
  struct stat st;
  if (::fstat(fd_, &st) < 0) {
    return PosixError("fstat(" + path_ + ")", errno);
  }
  *size = static_cast<uint64_t>(st.st_size);
  return Status::OK();
}

// ---------------- RandomAccessFile ----------------

RandomAccessFile::RandomAccessFile(int fd, std::string path, uint64_t file_size)
    : fd_(fd), path_(std::move(path)), file_size_(file_size) {}

RandomAccessFile::~RandomAccessFile() {
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
}

Status RandomAccessFile::Open(const std::string& path, std::unique_ptr<RandomAccessFile>* out) {
  int fd = -1;
  Status s = OpenInternal(path, O_RDONLY, 0, &fd);
  if (!s.ok()) {
    return s;
  }
  struct stat st;
  if (::fstat(fd, &st) < 0) {
    int saved = errno;
    ::close(fd);
    return PosixError("fstat(" + path + ")", saved);
  }
  *out = std::make_unique<RandomAccessFile>(fd, path, static_cast<uint64_t>(st.st_size));
  return Status::OK();
}

Status RandomAccessFile::Read(uint64_t offset, size_t n, std::string* result) const {
  result->clear();
  if (n == 0) {
    return Status::OK();
  }
  result->resize(n);
  size_t total_read = 0;
  while (total_read < n) {
    ssize_t r = ::pread(fd_, &(*result)[total_read], n - total_read,
                        static_cast<off_t>(offset + total_read));
    if (r < 0) {
      if (errno == EINTR) {
        continue;
      }
      result->clear();
      return PosixError("pread(" + path_ + ")", errno);
    }
    if (r == 0) {
      result->resize(total_read);
      return Status::Corruption("unexpected EOF reading " + path_);
    }
    total_read += static_cast<size_t>(r);
  }
  return Status::OK();
}

// ---------------- FileLock ----------------

FileLock::FileLock(int fd) : fd_(fd) {}

FileLock::~FileLock() {
  if (fd_ >= 0) {
    while (::flock(fd_, LOCK_UN) < 0 && errno == EINTR) {
    }
    ::close(fd_);
    fd_ = -1;
  }
}

Status FileLock::Acquire(const std::string& path, std::unique_ptr<FileLock>* out) {
  int fd = -1;
  Status s = OpenInternal(path, O_RDWR | O_CREAT, 0644, &fd);
  if (!s.ok()) {
    return s;
  }
  while (::flock(fd, LOCK_EX | LOCK_NB) < 0) {
    if (errno == EINTR) {
      continue;
    }
    int saved = errno;
    ::close(fd);
    return PosixError("flock(" + path + ")", saved);
  }
  *out = std::make_unique<FileLock>(fd);
  return Status::OK();
}

// ---------------- env helpers ----------------

namespace env {

Status CreateDirIfMissing(const std::string& dir) {
  if (::mkdir(dir.c_str(), 0755) == 0) {
    return Status::OK();
  }
  if (errno == EEXIST) {
    struct stat st;
    if (::stat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
      return Status::OK();
    }
    return Status::IOError("path exists but is not a directory: " + dir);
  }
  return PosixError("mkdir(" + dir + ")", errno);
}

bool DirExists(const std::string& dir) {
  struct stat st;
  return ::stat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool FileExists(const std::string& path) {
  return ::access(path.c_str(), F_OK) == 0;
}

Status DeleteFile(const std::string& path) {
  if (::unlink(path.c_str()) < 0) {
    return PosixError("unlink(" + path + ")", errno);
  }
  return Status::OK();
}

Status RenameFile(const std::string& src, const std::string& dst) {
  if (::rename(src.c_str(), dst.c_str()) < 0) {
    return PosixError("rename(" + src + " -> " + dst + ")", errno);
  }
  return Status::OK();
}

Status TruncateFile(const std::string& path, uint64_t size) {
  while (::truncate(path.c_str(), static_cast<off_t>(size)) < 0) {
    if (errno == EINTR) {
      continue;
    }
    return PosixError("truncate(" + path + ")", errno);
  }
  return Status::OK();
}

Status SyncDirectory(const std::string& dir) {
  int fd = -1;
  Status s = OpenInternal(dir, O_RDONLY, 0, &fd);
  if (!s.ok()) {
    return s;
  }
  Status sync_status = Status::OK();
  while (::fsync(fd) < 0) {
    if (errno == EINTR) {
      continue;
    }
    sync_status = PosixError("fsync(dir " + dir + ")", errno);
    break;
  }
  ::close(fd);
  return sync_status;
}

Status GetFileSize(const std::string& path, uint64_t* size) {
  struct stat st;
  if (::stat(path.c_str(), &st) < 0) {
    return PosixError("stat(" + path + ")", errno);
  }
  *size = static_cast<uint64_t>(st.st_size);
  return Status::OK();
}

Status ListDir(const std::string& dir, std::vector<std::string>* entries) {
  entries->clear();
  DIR* d = ::opendir(dir.c_str());
  if (d == nullptr) {
    return PosixError("opendir(" + dir + ")", errno);
  }
  struct dirent* ent = nullptr;
  while ((ent = ::readdir(d)) != nullptr) {
    std::string name(ent->d_name);
    if (name == "." || name == "..") {
      continue;
    }
    entries->push_back(std::move(name));
  }
  ::closedir(d);
  return Status::OK();
}

static std::string FormatNumberedFile(const std::string& db_path, uint64_t number,
                                      const char* ext) {
  std::ostringstream oss;
  oss << db_path;
  if (!db_path.empty() && db_path.back() != '/') {
    oss << '/';
  }
  oss << std::setw(6) << std::setfill('0') << number << ext;
  return oss.str();
}

std::string LockFileName(const std::string& db_path) {
  return (db_path.empty() || db_path.back() == '/') ? (db_path + "LOCK") : (db_path + "/LOCK");
}

std::string ManifestFileName(const std::string& db_path) {
  return (db_path.empty() || db_path.back() == '/') ? (db_path + "MANIFEST")
                                                    : (db_path + "/MANIFEST");
}

std::string ManifestTmpFileName(const std::string& db_path) {
  return (db_path.empty() || db_path.back() == '/') ? (db_path + "MANIFEST.tmp")
                                                    : (db_path + "/MANIFEST.tmp");
}

std::string WalFileName(const std::string& db_path, uint64_t number) {
  return FormatNumberedFile(db_path, number, ".wal");
}

std::string SstFileName(const std::string& db_path, uint64_t number) {
  return FormatNumberedFile(db_path, number, ".sst");
}

bool ParseFileName(const std::string& filename, uint64_t* number, FileType* type) {
  *number = 0;
  *type = FileType::kUnknown;

  if (filename == "LOCK") {
    *type = FileType::kLock;
    return true;
  }
  if (filename == "MANIFEST") {
    *type = FileType::kManifest;
    return true;
  }
  if (filename == "MANIFEST.tmp") {
    *type = FileType::kManifestTmp;
    return true;
  }

  auto dot = filename.rfind('.');
  if (dot == std::string::npos || dot == 0) {
    return false;
  }
  std::string_view prefix(filename.data(), dot);
  std::string_view suffix(filename.data() + dot);

  uint64_t num = 0;
  for (char c : prefix) {
    if (!std::isdigit(static_cast<unsigned char>(c))) {
      return false;
    }
    uint64_t digit = static_cast<uint64_t>(c - '0');
    if (num > (UINT64_MAX - digit) / 10) {
      return false;
    }
    num = num * 10 + digit;
  }

  if (suffix == ".wal") {
    *number = num;
    *type = FileType::kWal;
    return true;
  }
  if (suffix == ".sst") {
    *number = num;
    *type = FileType::kSst;
    return true;
  }
  return false;
}

}  // namespace env

}  // namespace minilsm

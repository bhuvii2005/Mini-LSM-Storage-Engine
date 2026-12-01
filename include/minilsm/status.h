#pragma once

#include <string>
#include <string_view>

namespace minilsm {

// Status represents the outcome of an operation.
// It is marked [[nodiscard]] to prevent callers from silently dropping errors.
class [[nodiscard]] Status {
 public:
  enum class Code {
    kOk = 0,
    kNotFound = 1,
    kCorruption = 2,
    kIOError = 3,
    kInvalidArgument = 4,
  };

  Status() : code_(Code::kOk), msg_("") {}
  Status(Code code, std::string_view msg) : code_(code), msg_(msg) {}

  // Factory methods
  static Status OK() { return Status(); }
  static Status NotFound(std::string_view msg = "") { return Status(Code::kNotFound, msg); }
  static Status Corruption(std::string_view msg = "") { return Status(Code::kCorruption, msg); }
  static Status IOError(std::string_view msg = "") { return Status(Code::kIOError, msg); }
  static Status InvalidArgument(std::string_view msg = "") {
    return Status(Code::kInvalidArgument, msg);
  }

  // State inspection
  bool ok() const { return code_ == Code::kOk; }
  bool IsNotFound() const { return code_ == Code::kNotFound; }
  bool IsCorruption() const { return code_ == Code::kCorruption; }
  bool IsIOError() const { return code_ == Code::kIOError; }
  bool IsInvalidArgument() const { return code_ == Code::kInvalidArgument; }

  Code code() const { return code_; }
  const std::string& message() const { return msg_; }

  std::string ToString() const;

  bool operator==(const Status& rhs) const { return code_ == rhs.code_ && msg_ == rhs.msg_; }
  bool operator!=(const Status& rhs) const { return !(*this == rhs); }

 private:
  Code code_;
  std::string msg_;
};

}  // namespace minilsm

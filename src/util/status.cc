#include "minilsm/status.h"

namespace minilsm {

std::string Status::ToString() const {
  if (code_ == Code::kOk) {
    return "OK";
  }

  std::string result;
  switch (code_) {
    case Code::kOk:
      result = "OK";
      break;
    case Code::kNotFound:
      result = "NotFound";
      break;
    case Code::kCorruption:
      result = "Corruption";
      break;
    case Code::kIOError:
      result = "IOError";
      break;
    case Code::kInvalidArgument:
      result = "InvalidArgument";
      break;
  }

  if (!msg_.empty()) {
    result += ": ";
    result += msg_;
  }
  return result;
}

}  // namespace minilsm

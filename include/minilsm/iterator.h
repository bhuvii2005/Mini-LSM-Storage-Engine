#pragma once

#include <string_view>

#include "minilsm/status.h"

namespace minilsm {

// Public ordered forward iterator over live key-value pairs in the database.
// Tombstones are hidden; on equal keys the newest value is returned.
class Iterator {
 public:
  virtual ~Iterator() = default;

  virtual bool Valid() const = 0;
  virtual void SeekToFirst() = 0;
  virtual void Seek(std::string_view target) = 0;
  virtual void Next() = 0;

  virtual std::string_view key() const = 0;
  virtual std::string_view value() const = 0;
  virtual Status status() const = 0;
};

}  // namespace minilsm

#include "src/memtable/memtable.h"

namespace minilsm {

MemTable::MemTable() : arena_(), table_(&arena_) {}

void MemTable::Put(std::string_view key, std::string_view value) {
  table_.Insert(key, ValueType::kValue, value);
}

void MemTable::Delete(std::string_view key) {
  table_.Insert(key, ValueType::kDeletion, "");
}

LookupResult MemTable::Get(std::string_view key, std::string* value) const {
  ValueType type = ValueType::kValue;
  if (!table_.Lookup(key, &type, value)) {
    return LookupResult::kNotFound;
  }
  return (type == ValueType::kDeletion) ? LookupResult::kDeleted : LookupResult::kFound;
}

}  // namespace minilsm

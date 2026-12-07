#include "src/db/merging_iterator.h"

#include <cassert>

#include "src/util/comparator.h"

namespace minilsm {

bool MergingIterator::Source::Valid() const {
  return std::visit([](const auto& it) { return it.Valid(); }, iter);
}

void MergingIterator::Source::SeekToFirst() {
  std::visit([](auto& it) { it.SeekToFirst(); }, iter);
}

void MergingIterator::Source::Seek(std::string_view target) {
  std::visit([&](auto& it) { it.Seek(target); }, iter);
}

void MergingIterator::Source::Next() {
  std::visit([](auto& it) { it.Next(); }, iter);
}

std::string_view MergingIterator::Source::key() const {
  return std::visit([](const auto& it) { return it.key(); }, iter);
}

std::string_view MergingIterator::Source::value() const {
  return std::visit([](const auto& it) { return it.value(); }, iter);
}

ValueType MergingIterator::Source::type() const {
  return std::visit([](const auto& it) { return it.type(); }, iter);
}

Status MergingIterator::Source::status() const {
  if (std::holds_alternative<SSTableReader::Iterator>(iter)) {
    return std::get<SSTableReader::Iterator>(iter).status();
  }
  return Status::OK();
}

bool MergingIterator::HeapComparator::operator()(const Source* a, const Source* b) const {
  // std::priority_queue is a max-heap, so return true if 'a' should come AFTER 'b'.
  const int cmp = CompareKeys(a->key(), b->key());
  if (cmp != 0) {
    return cmp > 0;
  }
  // On equal keys, smaller rank (newer source) has higher priority.
  return a->rank > b->rank;
}

MergingIterator::MergingIterator(std::shared_ptr<MemTable> mem, std::shared_ptr<MemTable> imm,
                                 std::shared_ptr<const Version> version)
    : mem_(std::move(mem)), imm_(std::move(imm)), version_(std::move(version)) {
  int rank = 0;
  if (mem_ != nullptr) {
    sources_.push_back(std::make_unique<Source>(rank++, mem_->NewIterator()));
  }
  if (imm_ != nullptr) {
    sources_.push_back(std::make_unique<Source>(rank++, imm_->NewIterator()));
  }
  if (version_ != nullptr) {
    for (const auto& f : version_->L0Files()) {
      sources_.push_back(std::make_unique<Source>(rank++, SSTableReader::Iterator(f.reader)));
    }
    for (const auto& f : version_->L1Files()) {
      sources_.push_back(std::make_unique<Source>(rank++, SSTableReader::Iterator(f.reader)));
    }
  }
}

void MergingIterator::RebuildHeap() {
  while (!heap_.empty()) {
    heap_.pop();
  }
  for (auto& s : sources_) {
    if (!s->status().ok()) {
      status_ = s->status();
      valid_ = false;
      return;
    }
    if (s->Valid()) {
      heap_.push(s.get());
    }
  }
}

void MergingIterator::SeekToFirst() {
  status_ = Status::OK();
  valid_ = false;
  for (auto& s : sources_) {
    s->SeekToFirst();
  }
  RebuildHeap();
  if (status_.ok()) {
    AdvanceToNextLive();
  }
}

void MergingIterator::Seek(std::string_view target) {
  status_ = Status::OK();
  valid_ = false;
  for (auto& s : sources_) {
    s->Seek(target);
  }
  RebuildHeap();
  if (status_.ok()) {
    AdvanceToNextLive();
  }
}

void MergingIterator::Next() {
  assert(Valid());
  AdvanceToNextLive();
}

void MergingIterator::AdvanceToNextLive() {
  while (!heap_.empty()) {
    Source* top = heap_.top();
    heap_.pop();

    current_key_.assign(top->key().data(), top->key().size());
    const ValueType type = top->type();
    if (type == ValueType::kValue) {
      current_value_.assign(top->value().data(), top->value().size());
    }

    top->Next();
    if (!top->status().ok()) {
      status_ = top->status();
      valid_ = false;
      return;
    }
    if (top->Valid()) {
      heap_.push(top);
    }

    // Skip all older sources that have the exact same key.
    while (!heap_.empty() && CompareKeys(heap_.top()->key(), current_key_) == 0) {
      Source* dup = heap_.top();
      heap_.pop();
      dup->Next();
      if (!dup->status().ok()) {
        status_ = dup->status();
        valid_ = false;
        return;
      }
      if (dup->Valid()) {
        heap_.push(dup);
      }
    }

    if (type == ValueType::kValue) {
      valid_ = true;
      return;
    }
    // Tombstone: continue loop to advance to the next distinct key.
  }

  valid_ = false;
}

}  // namespace minilsm

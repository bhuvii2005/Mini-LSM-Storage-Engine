#pragma once

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <new>
#include <string>
#include <string_view>
#include <type_traits>

#include "src/util/arena.h"
#include "src/util/comparator.h"
#include "src/util/types.h"

namespace minilsm {

// Thread-safety model:
//   Single writer, multiple concurrent lock-free readers.
//   - Structural links (next_[level]) use release/acquire ordering.
//   - Overwriting an existing key replaces the immutable ValueEntry pointer
//     on that node using release/acquire ordering (one node per key).
//   - Memory is bump-allocated in the caller-provided Arena and reclaimed
//     only when the Arena itself is destroyed.
class SkipList {
 public:
  static constexpr int kMaxHeight = 12;
  static constexpr int kBranching = 4;

  struct ValueEntry {
    ValueType type;
    uint32_t value_size;
    const char* value_data;
  };

 private:
  struct Node {
    uint32_t key_size;
    const char* key_data;
    std::atomic<const ValueEntry*> entry;
    std::atomic<Node*>* next;

    Node(uint32_t ksize, const char* kdata, const ValueEntry* e, std::atomic<Node*>* n)
        : key_size(ksize), key_data(kdata), entry(e), next(n) {}

    std::string_view Key() const { return std::string_view(key_data, key_size); }

    Node* Next(int level) const {
      assert(level >= 0);
      return next[level].load(std::memory_order_acquire);
    }

    void SetNext(int level, Node* x) {
      assert(level >= 0);
      next[level].store(x, std::memory_order_release);
    }

    Node* NoBarrierNext(int level) const {
      assert(level >= 0);
      return next[level].load(std::memory_order_relaxed);
    }

    void NoBarrierSetNext(int level, Node* x) {
      assert(level >= 0);
      next[level].store(x, std::memory_order_relaxed);
    }
  };

  static_assert(sizeof(Node) % alignof(std::atomic<Node*>) == 0,
                "Node size must preserve alignment for trailing atomic next pointers");
  static_assert(std::is_trivially_destructible_v<std::atomic<Node*>>,
                "Arena-allocated atomic Node* must be trivially destructible");
  static_assert(std::is_trivially_destructible_v<std::atomic<const ValueEntry*>>,
                "Arena-allocated atomic ValueEntry* must be trivially destructible");

 public:
  explicit SkipList(Arena* arena)
      : arena_(arena),
        head_(NewNode("", kMaxHeight, nullptr)),
        max_height_(1),
        node_count_(0),
        rng_state_(0xdeadbeefcafebabeULL) {
    assert(arena_ != nullptr);
  }

  SkipList(const SkipList&) = delete;
  SkipList& operator=(const SkipList&) = delete;

  // Insert or overwrite a key with the given ValueType and value.
  // Must be externally synchronized if multiple writers exist.
  void Insert(std::string_view key, ValueType type, std::string_view value) {
    Node* prev[kMaxHeight];
    Node* existing = FindGreaterOrEqual(key, prev);

    // One node per key: overwrite replaces the immutable ValueEntry pointer atomically.
    const ValueEntry* new_entry = NewValueEntry(type, value);
    if (existing != nullptr && CompareKeys(existing->Key(), key) == 0) {
      existing->entry.store(new_entry, std::memory_order_release);
      return;
    }

    const int height = RandomHeight();
    const int old_max = GetMaxHeight();
    if (height > old_max) {
      for (int i = old_max; i < height; ++i) {
        prev[i] = head_;
      }
    }

    Node* x = NewNode(key, height, new_entry);

    // Pre-populate all outgoing links before making x visible at any level.
    for (int i = 0; i < height; ++i) {
      x->NoBarrierSetNext(i, prev[i]->NoBarrierNext(i));
    }

    // Link bottom-up with release ordering so any reader observing x at level i
    // is guaranteed to see valid links at levels 0..i-1 and an initialized node.
    for (int i = 0; i < height; ++i) {
      prev[i]->SetNext(i, x);
    }

    // Publish increased max_height_ only after head_->Next(old_max..height-1) are set.
    if (height > old_max) {
      max_height_.store(height, std::memory_order_release);
    }

    node_count_.fetch_add(1, std::memory_order_relaxed);
  }

  // Look up 'key'. Returns true if found (either kValue or kDeletion).
  // Populates *type, and if type == kValue and value != nullptr, sets *value.
  bool Lookup(std::string_view key, ValueType* type, std::string* value) const {
    Node* x = FindGreaterOrEqual(key, nullptr);
    if (x == nullptr || CompareKeys(x->Key(), key) != 0) {
      return false;
    }
    const ValueEntry* e = x->entry.load(std::memory_order_acquire);
    assert(e != nullptr);
    *type = e->type;
    if (e->type == ValueType::kValue && value != nullptr) {
      value->assign(e->value_data, e->value_size);
    }
    return true;
  }

  size_t NodeCount() const { return node_count_.load(std::memory_order_relaxed); }

  class Iterator {
   public:
    explicit Iterator(const SkipList* list) : list_(list) {}

    bool Valid() const { return node_ != nullptr; }

    void SeekToFirst() {
      node_ = list_->head_->Next(0);
      RefreshEntry();
    }

    void Seek(std::string_view target) {
      node_ = list_->FindGreaterOrEqual(target, nullptr);
      RefreshEntry();
    }

    void Next() {
      assert(Valid());
      node_ = node_->Next(0);
      RefreshEntry();
    }

    std::string_view key() const {
      assert(Valid());
      return node_->Key();
    }

    std::string_view value() const {
      assert(Valid());
      return std::string_view(entry_->value_data, entry_->value_size);
    }

    ValueType type() const {
      assert(Valid());
      return entry_->type;
    }

   private:
    void RefreshEntry() {
      entry_ = (node_ != nullptr) ? node_->entry.load(std::memory_order_acquire) : nullptr;
    }

    const SkipList* list_;
    Node* node_ = nullptr;
    const ValueEntry* entry_ = nullptr;
  };

 private:
  int GetMaxHeight() const { return max_height_.load(std::memory_order_acquire); }

  uint32_t NextRandom() {
    rng_state_ ^= rng_state_ >> 12;
    rng_state_ ^= rng_state_ << 25;
    rng_state_ ^= rng_state_ >> 27;
    return static_cast<uint32_t>((rng_state_ * 0x2545F4914F6CDD1DULL) >> 32);
  }

  int RandomHeight() {
    int height = 1;
    while (height < kMaxHeight && (NextRandom() % kBranching) == 0) {
      ++height;
    }
    return height;
  }

  Node* FindGreaterOrEqual(std::string_view key, Node** prev) const {
    Node* x = head_;
    int level = GetMaxHeight() - 1;
    while (true) {
      Node* next = x->Next(level);
      if (next != nullptr && CompareKeys(next->Key(), key) < 0) {
        x = next;
      } else {
        if (prev != nullptr) {
          prev[level] = x;
        }
        if (level == 0) {
          return next;
        }
        --level;
      }
    }
  }

  const ValueEntry* NewValueEntry(ValueType type, std::string_view value) {
    const size_t total = sizeof(ValueEntry) + value.size();
    char* mem = arena_->AllocateAligned(total, alignof(ValueEntry));
    char* vbuf = mem + sizeof(ValueEntry);
    if (!value.empty()) {
      std::memcpy(vbuf, value.data(), value.size());
    }
    return new (mem)
        ValueEntry{type, static_cast<uint32_t>(value.size()), value.empty() ? nullptr : vbuf};
  }

  Node* NewNode(std::string_view key, int height, const ValueEntry* entry) {
    const size_t links_bytes = static_cast<size_t>(height) * sizeof(std::atomic<Node*>);
    const size_t total = sizeof(Node) + links_bytes + key.size();
    char* mem = arena_->AllocateAligned(total, alignof(Node));

    auto* links = reinterpret_cast<std::atomic<Node*>*>(mem + sizeof(Node));
    for (int i = 0; i < height; ++i) {
      new (&links[i]) std::atomic<Node*>(nullptr);
    }

    char* kbuf = mem + sizeof(Node) + links_bytes;
    if (!key.empty()) {
      std::memcpy(kbuf, key.data(), key.size());
    }

    return new (mem)
        Node(static_cast<uint32_t>(key.size()), key.empty() ? nullptr : kbuf, entry, links);
  }

  Arena* arena_;
  Node* head_;
  std::atomic<int> max_height_;
  std::atomic<size_t> node_count_;
  uint64_t rng_state_;
};

}  // namespace minilsm

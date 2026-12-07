#include "src/memtable/skiplist.h"

#include <gtest/gtest.h>

#include <atomic>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace minilsm {

TEST(SkipListTest, Empty) {
  Arena arena;
  SkipList list(&arena);

  ValueType type = ValueType::kValue;
  std::string val;
  EXPECT_FALSE(list.Lookup("missing", &type, &val));
  EXPECT_EQ(list.NodeCount(), 0u);

  SkipList::Iterator it(&list);
  EXPECT_FALSE(it.Valid());
  it.SeekToFirst();
  EXPECT_FALSE(it.Valid());
  it.Seek("a");
  EXPECT_FALSE(it.Valid());
}

TEST(SkipListTest, InsertOverwriteAndOneNodePerKey) {
  Arena arena;
  SkipList list(&arena);

  list.Insert("k1", ValueType::kValue, "v1");
  list.Insert("k2", ValueType::kValue, "v2");
  list.Insert("k3", ValueType::kValue, "v3");
  EXPECT_EQ(list.NodeCount(), 3u);

  // Overwrite existing key: node count must remain 3.
  list.Insert("k2", ValueType::kValue, "v2_updated");
  EXPECT_EQ(list.NodeCount(), 3u);

  // Overwrite with tombstone: node count must remain 3.
  list.Insert("k2", ValueType::kDeletion, "");
  EXPECT_EQ(list.NodeCount(), 3u);

  ValueType type = ValueType::kValue;
  std::string val;
  ASSERT_TRUE(list.Lookup("k2", &type, &val));
  EXPECT_EQ(type, ValueType::kDeletion);

  // Re-insert value over tombstone.
  list.Insert("k2", ValueType::kValue, "v2_revived");
  EXPECT_EQ(list.NodeCount(), 3u);
  ASSERT_TRUE(list.Lookup("k2", &type, &val));
  EXPECT_EQ(type, ValueType::kValue);
  EXPECT_EQ(val, "v2_revived");
}

TEST(SkipListTest, BinaryKeysWithNullBytes) {
  Arena arena;
  SkipList list(&arena);

  std::string k1("a", 1);
  std::string k2("a\0", 2);
  std::string k3("a\0b", 3);
  std::string k4("a\0c", 3);
  std::string k5("b", 1);

  // Insert out of order
  list.Insert(k4, ValueType::kValue, "v4");
  list.Insert(k2, ValueType::kValue, "v2");
  list.Insert(k5, ValueType::kValue, "v5");
  list.Insert(k1, ValueType::kValue, "v1");
  list.Insert(k3, ValueType::kValue, "v3");

  EXPECT_EQ(list.NodeCount(), 5u);

  SkipList::Iterator it(&list);
  it.SeekToFirst();
  std::vector<std::pair<std::string, std::string>> expected = {
      {k1, "v1"}, {k2, "v2"}, {k3, "v3"}, {k4, "v4"}, {k5, "v5"}};
  for (const auto& [ek, ev] : expected) {
    ASSERT_TRUE(it.Valid());
    EXPECT_EQ(it.key(), ek);
    EXPECT_EQ(it.value(), ev);
    it.Next();
  }
  EXPECT_FALSE(it.Valid());
}

TEST(SkipListTest, IteratorSeekAndBounds) {
  Arena arena;
  SkipList list(&arena);

  list.Insert("b", ValueType::kValue, "1");
  list.Insert("d", ValueType::kValue, "2");
  list.Insert("f", ValueType::kValue, "3");

  SkipList::Iterator it(&list);

  // Seek before first
  it.Seek("a");
  ASSERT_TRUE(it.Valid());
  EXPECT_EQ(it.key(), "b");

  // Exact match
  it.Seek("d");
  ASSERT_TRUE(it.Valid());
  EXPECT_EQ(it.key(), "d");
  EXPECT_EQ(it.value(), "2");

  // Between keys
  it.Seek("e");
  ASSERT_TRUE(it.Valid());
  EXPECT_EQ(it.key(), "f");

  // Past last key
  it.Seek("z");
  EXPECT_FALSE(it.Valid());
}

TEST(SkipListTest, RandomizedAgainstStdMap) {
  constexpr uint32_t kSeed = 20261201;
  std::mt19937 rng(kSeed);

  Arena arena;
  SkipList list(&arena);
  std::map<std::string, std::pair<ValueType, std::string>> oracle;

  auto random_key = [&]() {
    int len = rng() % 12 + 1;
    std::string k(len, '\0');
    for (int i = 0; i < len; ++i) {
      k[i] = static_cast<char>('a' + (rng() % 6));
    }
    if (rng() % 10 == 0) {
      k[len / 2] = '\0';  // Include embedded null bytes
    }
    return k;
  };

  auto random_val = [&]() {
    int len = rng() % 64;
    std::string v(len, '\0');
    for (int i = 0; i < len; ++i) {
      v[i] = static_cast<char>('A' + (rng() % 26));
    }
    return v;
  };

  for (int step = 0; step < 5000; ++step) {
    int op = rng() % 10;
    std::string key = random_key();
    if (op < 5) {
      std::string val = random_val();
      list.Insert(key, ValueType::kValue, val);
      oracle[key] = {ValueType::kValue, val};
    } else if (op < 7) {
      list.Insert(key, ValueType::kDeletion, "");
      oracle[key] = {ValueType::kDeletion, ""};
    } else {
      ValueType type = ValueType::kValue;
      std::string val;
      bool found = list.Lookup(key, &type, &val);
      auto it = oracle.find(key);
      ASSERT_EQ(found, it != oracle.end()) << "seed=" << kSeed << " step=" << step;
      if (found) {
        ASSERT_EQ(type, it->second.first) << "seed=" << kSeed << " step=" << step;
        if (type == ValueType::kValue) {
          ASSERT_EQ(val, it->second.second) << "seed=" << kSeed << " step=" << step;
        }
      }
    }
  }

  EXPECT_EQ(list.NodeCount(), oracle.size());

  // Full ordered scan check
  SkipList::Iterator it(&list);
  it.SeekToFirst();
  for (const auto& [k, entry] : oracle) {
    ASSERT_TRUE(it.Valid());
    EXPECT_EQ(it.key(), k);
    EXPECT_EQ(it.type(), entry.first);
    if (entry.first == ValueType::kValue) {
      EXPECT_EQ(it.value(), entry.second);
    }
    it.Next();
  }
  EXPECT_FALSE(it.Valid());
}

TEST(SkipListTest, ConcurrentSingleWriterMultipleReaders) {
  Arena arena;
  SkipList list(&arena);
  std::atomic<bool> done{false};
  constexpr int kNumKeys = 500;

  // Pre-seed some keys
  for (int i = 0; i < 50; ++i) {
    list.Insert("key_" + std::to_string(i), ValueType::kValue, "init_" + std::to_string(i));
  }

  std::vector<std::thread> readers;
  for (int r = 0; r < 4; ++r) {
    readers.emplace_back([&, r]() {
      std::mt19937 rng(100 + r);
      while (!done.load(std::memory_order_acquire)) {
        std::string key = "key_" + std::to_string(rng() % kNumKeys);
        ValueType type = ValueType::kValue;
        std::string val;
        if (list.Lookup(key, &type, &val)) {
          if (type == ValueType::kValue) {
            EXPECT_FALSE(val.empty());
          }
        }

        // Also do partial iterator scan
        SkipList::Iterator it(&list);
        it.Seek(key);
        int steps = 0;
        std::string prev_key;
        while (it.Valid() && steps < 5) {
          if (steps > 0) {
            EXPECT_LT(CompareKeys(prev_key, it.key()), 0);
          }
          prev_key = std::string(it.key());
          it.Next();
          ++steps;
        }
      }
    });
  }

  // Single writer performs inserts and overwrites
  for (int round = 0; round < 3; ++round) {
    for (int i = 0; i < kNumKeys; ++i) {
      std::string k = "key_" + std::to_string(i);
      if ((i + round) % 4 == 0) {
        list.Insert(k, ValueType::kDeletion, "");
      } else {
        list.Insert(k, ValueType::kValue, "val_" + std::to_string(round) + "_" + std::to_string(i));
      }
    }
  }

  done.store(true, std::memory_order_release);
  for (auto& t : readers) {
    t.join();
  }
}

}  // namespace minilsm

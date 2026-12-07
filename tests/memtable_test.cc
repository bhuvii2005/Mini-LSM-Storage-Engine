#include "src/memtable/memtable.h"

#include <gtest/gtest.h>

#include <map>
#include <optional>
#include <random>
#include <string>

namespace minilsm {

TEST(MemTableTest, ThreeStateLookup) {
  MemTable mem;
  std::string val;

  // Missing key
  EXPECT_EQ(mem.Get("k1", &val), LookupResult::kNotFound);

  // Put -> Found
  mem.Put("k1", "value1");
  EXPECT_EQ(mem.Get("k1", &val), LookupResult::kFound);
  EXPECT_EQ(val, "value1");

  // Overwrite -> Found with new value
  mem.Put("k1", "value2");
  EXPECT_EQ(mem.Get("k1", &val), LookupResult::kFound);
  EXPECT_EQ(val, "value2");

  // Delete -> Deleted (tombstone)
  mem.Delete("k1");
  EXPECT_EQ(mem.Get("k1", &val), LookupResult::kDeleted);

  // Delete of missing key -> Deleted (tombstone)
  mem.Delete("never_existed");
  EXPECT_EQ(mem.Get("never_existed", &val), LookupResult::kDeleted);

  // Put after Delete -> Found again
  mem.Put("k1", "value3");
  EXPECT_EQ(mem.Get("k1", &val), LookupResult::kFound);
  EXPECT_EQ(val, "value3");
}

TEST(MemTableTest, EmptyValueAndBinaryData) {
  MemTable mem;
  std::string binary_key("\x00\x01\xff\x00", 4);
  std::string binary_val("\xde\xad\x00\xbe\xef", 5);

  mem.Put("empty_val", "");
  mem.Put(binary_key, binary_val);

  std::string out;
  EXPECT_EQ(mem.Get("empty_val", &out), LookupResult::kFound);
  EXPECT_TRUE(out.empty());

  EXPECT_EQ(mem.Get(binary_key, &out), LookupResult::kFound);
  EXPECT_EQ(out, binary_val);
}

TEST(MemTableTest, ApproximateMemoryUsageGrows) {
  MemTable mem;
  EXPECT_GT(mem.ApproximateMemoryUsage(), 0u);  // Head node already allocated
  size_t initial = mem.ApproximateMemoryUsage();

  for (int i = 0; i < 200; ++i) {
    mem.Put("key_" + std::to_string(i), std::string(128, 'x'));
  }

  EXPECT_GT(mem.ApproximateMemoryUsage(), initial + 200 * 128);
  EXPECT_EQ(mem.EntryCount(), 200u);
  EXPECT_GT(mem.ApproximateDataSize(), 200u * (4u + 128u + 32u));
}

TEST(MemTableTest, RandomizedOracleTest) {
  constexpr uint32_t kSeed = 987654321;
  std::mt19937 rng(kSeed);

  MemTable mem;
  // std::nullopt represents a tombstone (Deleted). Key absent from map is NotFound.
  std::map<std::string, std::optional<std::string>> oracle;

  auto make_key = [&]() {
    int id = rng() % 500;
    std::string k = "k_" + std::to_string(id);
    if (id % 13 == 0) {
      k.push_back('\0');
      k.push_back(static_cast<char>(id & 0xFF));
    }
    return k;
  };

  auto make_val = [&]() {
    size_t len = rng() % 256;
    std::string v(len, '\0');
    for (size_t i = 0; i < len; ++i) {
      v[i] = static_cast<char>(rng() & 0xFF);
    }
    return v;
  };

  for (int i = 0; i < 10000; ++i) {
    int op = rng() % 10;
    std::string k = make_key();
    if (op < 5) {
      std::string v = make_val();
      mem.Put(k, v);
      oracle[k] = v;
    } else if (op < 7) {
      mem.Delete(k);
      oracle[k] = std::nullopt;
    } else {
      std::string got;
      LookupResult res = mem.Get(k, &got);
      auto it = oracle.find(k);
      if (it == oracle.end()) {
        ASSERT_EQ(res, LookupResult::kNotFound) << "seed=" << kSeed << " iter=" << i;
      } else if (!it->second.has_value()) {
        ASSERT_EQ(res, LookupResult::kDeleted) << "seed=" << kSeed << " iter=" << i;
      } else {
        ASSERT_EQ(res, LookupResult::kFound) << "seed=" << kSeed << " iter=" << i;
        ASSERT_EQ(got, *it->second) << "seed=" << kSeed << " iter=" << i;
      }
    }
  }

  // Verify full iteration matches oracle
  auto it = mem.NewIterator();
  it.SeekToFirst();
  for (const auto& [k, opt_val] : oracle) {
    ASSERT_TRUE(it.Valid());
    EXPECT_EQ(it.key(), k);
    if (opt_val.has_value()) {
      EXPECT_EQ(it.type(), ValueType::kValue);
      EXPECT_EQ(it.value(), *opt_val);
    } else {
      EXPECT_EQ(it.type(), ValueType::kDeletion);
    }
    it.Next();
  }
  EXPECT_FALSE(it.Valid());
}

}  // namespace minilsm

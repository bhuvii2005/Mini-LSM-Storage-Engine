#include <gtest/gtest.h>
#include <unistd.h>

#include <map>
#include <random>
#include <string>
#include <vector>

#include "minilsm/db.h"
#include "src/util/posix_file.h"

namespace minilsm {

namespace {

void RemoveDirRecursive(const std::string& dir) {
  std::vector<std::string> entries;
  if (env::ListDir(dir, &entries).ok()) {
    for (const auto& e : entries) {
      (void)env::DeleteFile(dir + "/" + e);
    }
  }
  ::rmdir(dir.c_str());
}

}  // namespace

TEST(ModelTest, RandomPutDeleteGetScanAndReopen) {
  constexpr uint32_t kSeed = 20261202;
  std::mt19937 rng(kSeed);

  const std::string dir = "/tmp/minilsm_model_test_" + std::to_string(::getpid());
  RemoveDirRecursive(dir);

  Options opts;
  opts.memtable_size_bytes = 2048;  // Frequent flushes
  opts.block_size_bytes = 256;      // Multiple blocks per SSTable
  opts.l0_compaction_trigger = 2;   // Frequent compactions
  opts.target_sstable_size = 4096;

  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(opts, dir, &db).ok());

  std::map<std::string, std::string> oracle;

  auto make_key = [&]() {
    int id = rng() % 300;
    std::string k = "key_" + std::to_string(id);
    if (id % 11 == 0) {
      k.push_back('\0');
      k.push_back(static_cast<char>(id & 0xFF));
    }
    return k;
  };

  auto make_val = [&]() {
    size_t len = rng() % 180;
    std::string v(len, '\0');
    for (size_t i = 0; i < len; ++i) {
      v[i] = static_cast<char>('a' + (rng() % 26));
    }
    return v;
  };

  auto verify_full_scan = [&](int step) {
    auto it = db->NewIterator();
    it->SeekToFirst();
    for (const auto& [ek, ev] : oracle) {
      ASSERT_TRUE(it->Valid()) << "seed=" << kSeed << " step=" << step << " missing=" << ek;
      ASSERT_EQ(it->key(), ek) << "seed=" << kSeed << " step=" << step;
      ASSERT_EQ(it->value(), ev) << "seed=" << kSeed << " step=" << step;
      it->Next();
    }
    ASSERT_FALSE(it->Valid()) << "seed=" << kSeed << " step=" << step;
    ASSERT_TRUE(it->status().ok()) << it->status().ToString();
  };

  for (int step = 0; step < 3000; ++step) {
    int op = rng() % 100;
    if (op < 45) {
      std::string k = make_key();
      std::string v = make_val();
      ASSERT_TRUE(db->Put(k, v).ok()) << "seed=" << kSeed << " step=" << step;
      oracle[k] = v;
    } else if (op < 65) {
      std::string k = make_key();
      ASSERT_TRUE(db->Delete(k).ok()) << "seed=" << kSeed << " step=" << step;
      oracle.erase(k);
    } else if (op < 85) {
      std::string k = make_key();
      std::string got;
      Status s = db->Get(k, &got);
      auto it = oracle.find(k);
      if (it == oracle.end()) {
        ASSERT_TRUE(s.IsNotFound()) << "seed=" << kSeed << " step=" << step;
      } else {
        ASSERT_TRUE(s.ok()) << "seed=" << kSeed << " step=" << step << " " << s.ToString();
        ASSERT_EQ(got, it->second) << "seed=" << kSeed << " step=" << step;
      }
    } else if (op < 95) {
      // Random Seek + partial scan
      std::string target = make_key();
      auto db_it = db->NewIterator();
      db_it->Seek(target);
      auto map_it = oracle.lower_bound(target);
      for (int count = 0; count < 10; ++count) {
        if (map_it == oracle.end()) {
          ASSERT_FALSE(db_it->Valid()) << "seed=" << kSeed << " step=" << step;
          break;
        }
        ASSERT_TRUE(db_it->Valid()) << "seed=" << kSeed << " step=" << step;
        ASSERT_EQ(db_it->key(), map_it->first) << "seed=" << kSeed << " step=" << step;
        ASSERT_EQ(db_it->value(), map_it->second) << "seed=" << kSeed << " step=" << step;
        db_it->Next();
        ++map_it;
      }
      ASSERT_TRUE(db_it->status().ok());
    } else if (op < 98) {
      verify_full_scan(step);
    } else {
      // Reopen DB
      db.reset();
      ASSERT_TRUE(DB::Open(opts, dir, &db).ok()) << "seed=" << kSeed << " step=" << step;
      verify_full_scan(step);
    }
  }

  verify_full_scan(3000);

  // Seek past last key
  {
    auto it = db->NewIterator();
    it->Seek("\xff\xff\xff\xff");
    EXPECT_FALSE(it->Valid());
    EXPECT_TRUE(it->status().ok());
  }

  db.reset();
  RemoveDirRecursive(dir);
}

TEST(ModelTest, AllKeysDeletedCompactsToEmpty) {
  const std::string dir = "/tmp/minilsm_empty_compact_" + std::to_string(::getpid());
  RemoveDirRecursive(dir);

  Options opts;
  opts.memtable_size_bytes = 1024;
  opts.l0_compaction_trigger = 2;

  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(opts, dir, &db).ok());

  for (int i = 0; i < 100; ++i) {
    ASSERT_TRUE(db->Put("k_" + std::to_string(i), std::string(64, 'v')).ok());
  }
  for (int i = 0; i < 100; ++i) {
    ASSERT_TRUE(db->Delete("k_" + std::to_string(i)).ok());
  }
  // Force extra flushes to trigger compaction
  for (int i = 0; i < 40; ++i) {
    ASSERT_TRUE(db->Delete("extra_" + std::to_string(i)).ok());
  }

  auto it = db->NewIterator();
  it->SeekToFirst();
  EXPECT_FALSE(it->Valid());
  EXPECT_TRUE(it->status().ok());

  db.reset();
  ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
  it = db->NewIterator();
  it->SeekToFirst();
  EXPECT_FALSE(it->Valid());
  EXPECT_TRUE(it->status().ok());

  db.reset();
  RemoveDirRecursive(dir);
}

}  // namespace minilsm

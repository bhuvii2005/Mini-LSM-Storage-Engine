#include <gtest/gtest.h>
#include <unistd.h>

#include <atomic>
#include <random>
#include <string>
#include <thread>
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

TEST(ConcurrencyTest, MultiReadersSingleWriterDuringCompaction) {
  const std::string dir = "/tmp/minilsm_concurrency_test_" + std::to_string(::getpid());
  RemoveDirRecursive(dir);

  Options opts;
  opts.memtable_size_bytes = 2048;
  opts.l0_compaction_trigger = 2;
  opts.target_sstable_size = 4096;

  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(opts, dir, &db).ok());

  std::atomic<bool> done{false};
  constexpr int kNumKeys = 400;

  std::vector<std::thread> readers;
  for (int r = 0; r < 4; ++r) {
    readers.emplace_back([&, r]() {
      std::mt19937 rng(1000 + r);
      while (!done.load(std::memory_order_acquire)) {
        std::string key = "ckey_" + std::to_string(rng() % kNumKeys);
        std::string val;
        Status s = db->Get(key, &val);
        ASSERT_TRUE(s.ok() || s.IsNotFound()) << s.ToString();

        // Also hold an iterator open while compaction may be running
        auto it = db->NewIterator();
        it->Seek(key);
        int steps = 0;
        while (it->Valid() && steps < 10) {
          it->Next();
          ++steps;
        }
        ASSERT_TRUE(it->status().ok()) << it->status().ToString();
      }
    });
  }

  // Single writer triggers multiple flushes and compactions
  std::mt19937 wrng(42);
  for (int i = 0; i < 1500; ++i) {
    std::string k = "ckey_" + std::to_string(wrng() % kNumKeys);
    if (i % 5 == 0) {
      ASSERT_TRUE(db->Delete(k).ok());
    } else {
      ASSERT_TRUE(db->Put(k, std::string(64, 'a' + (i % 26))).ok());
    }
  }

  done.store(true, std::memory_order_release);
  for (auto& t : readers) {
    t.join();
  }

  db.reset();
  RemoveDirRecursive(dir);
}

}  // namespace minilsm

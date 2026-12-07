#include <gtest/gtest.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <random>
#include <string>
#include <vector>

#include "minilsm/db.h"
#include "src/memtable/memtable.h"
#include "src/sstable/sstable.h"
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

TEST(CrashTest, SigkillWithSyncWrites500Iterations) {
  const std::string dir = "/tmp/minilsm_crash_500_" + std::to_string(::getpid());
  RemoveDirRecursive(dir);

  constexpr int kIterations = 500;
  std::mt19937 rng(20261202);
  int total_verified = 0;

  for (int iter = 0; iter < kIterations; ++iter) {
    int pipefd[2];
    ASSERT_EQ(::pipe(pipefd), 0);

    const int target_acks = static_cast<int>((rng() % 5) + 1);
    pid_t pid = ::fork();
    ASSERT_GE(pid, 0);

    if (pid == 0) {
      ::close(pipefd[0]);
      Options opts;
      opts.sync_writes = true;
      opts.memtable_size_bytes = 4096;
      std::unique_ptr<DB> db;
      Status s = DB::Open(opts, dir, &db);
      if (!s.ok()) {
        _exit(1);
      }

      int idx = iter * 10;
      while (true) {
        std::string key = "key_" + std::to_string(idx);
        std::string val = "val_" + std::to_string(idx);
        s = db->Put(key, val);
        if (!s.ok()) {
          _exit(2);
        }
        ssize_t w = ::write(pipefd[1], &idx, sizeof(idx));
        if (w != sizeof(idx)) {
          _exit(3);
        }
        ++idx;
      }
    }

    ::close(pipefd[1]);
    std::vector<int> acked;
    int idx = 0;
    while (static_cast<int>(acked.size()) < target_acks) {
      ssize_t r = ::read(pipefd[0], &idx, sizeof(idx));
      if (r == sizeof(idx)) {
        acked.push_back(idx);
      } else if (r <= 0) {
        break;
      }
    }

    ::kill(pid, SIGKILL);
    int status = 0;
    ::waitpid(pid, &status, 0);
    ::close(pipefd[0]);

    ASSERT_FALSE(acked.empty()) << "iter=" << iter;

    Options opts;
    opts.sync_writes = true;
    opts.memtable_size_bytes = 4096;
    std::unique_ptr<DB> db;
    Status s = DB::Open(opts, dir, &db);
    ASSERT_TRUE(s.ok()) << "Reopen failed at iter " << iter << ": " << s.ToString();

    for (int k : acked) {
      std::string val;
      Status gs = db->Get("key_" + std::to_string(k), &val);
      ASSERT_TRUE(gs.ok()) << "Missing key_" << k << " at iter " << iter;
      ASSERT_EQ(val, "val_" + std::to_string(k));
      ++total_verified;
    }
  }

  EXPECT_GE(total_verified, kIterations);
  RemoveDirRecursive(dir);
}

TEST(CrashTest, FaultInjectionAbortAfterSstWriteBeforeManifestUpdate) {
  const std::string dir = "/tmp/minilsm_fi_flush_" + std::to_string(::getpid());
  RemoveDirRecursive(dir);

  Options opts;
  opts.sync_writes = true;
  {
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
    ASSERT_TRUE(db->Put("k1", "v1").ok());
    ASSERT_TRUE(db->Put("k2", "v2").ok());
  }

  // Simulate crash after writing a new SSTable (e.g. 000900.sst) before MANIFEST update
  const std::string uncommitted_sst = env::SstFileName(dir, 900);
  MemTable mem;
  mem.Put("k1", "v1_uncommitted");
  ASSERT_TRUE(WriteMemTableToSst(mem, uncommitted_sst, opts, nullptr, nullptr, nullptr).ok());
  ASSERT_TRUE(env::FileExists(uncommitted_sst));

  // Reopen must clean up the uncommitted orphan SSTable and preserve committed state
  {
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
    EXPECT_FALSE(env::FileExists(uncommitted_sst));

    std::string val;
    ASSERT_TRUE(db->Get("k1", &val).ok());
    EXPECT_EQ(val, "v1");
    ASSERT_TRUE(db->Get("k2", &val).ok());
    EXPECT_EQ(val, "v2");
  }

  RemoveDirRecursive(dir);
}

TEST(CrashTest, FaultInjectionAbortMidCompactionBeforeManifestUpdate) {
  const std::string dir = "/tmp/minilsm_fi_compact_" + std::to_string(::getpid());
  RemoveDirRecursive(dir);

  Options opts;
  opts.memtable_size_bytes = 512;
  opts.l0_compaction_trigger = 10;  // Keep in L0
  {
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
    for (int i = 0; i < 30; ++i) {
      ASSERT_TRUE(db->Put("ck_" + std::to_string(i), std::string(40, 'a' + (i % 26))).ok());
    }
  }

  // Simulate crash after writing a partial L1 compaction output before MANIFEST update
  const std::string partial_l1 = env::SstFileName(dir, 950);
  MemTable mem;
  mem.Put("ck_0", "corrupt_partial");
  ASSERT_TRUE(WriteMemTableToSst(mem, partial_l1, opts, nullptr, nullptr, nullptr).ok());
  ASSERT_TRUE(env::FileExists(partial_l1));

  {
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
    EXPECT_FALSE(env::FileExists(partial_l1));

    for (int i = 0; i < 30; ++i) {
      std::string val;
      ASSERT_TRUE(db->Get("ck_" + std::to_string(i), &val).ok());
      EXPECT_EQ(val, std::string(40, 'a' + (i % 26)));
    }
  }

  RemoveDirRecursive(dir);
}

}  // namespace minilsm

#include <gtest/gtest.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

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

TEST(CrashTest, SigkillWithSyncWritesPreservesAllAcknowledgedKeys) {
  const std::string dir = "/tmp/minilsm_crash_test_" + std::to_string(::getpid());
  RemoveDirRecursive(dir);

  constexpr int kIterations = 10;
  int total_verified = 0;

  for (int iter = 0; iter < kIterations; ++iter) {
    int pipefd[2];
    ASSERT_EQ(::pipe(pipefd), 0);

    pid_t pid = ::fork();
    ASSERT_GE(pid, 0);

    if (pid == 0) {
      // Child process
      ::close(pipefd[0]);
      Options opts;
      opts.sync_writes = true;
      std::unique_ptr<DB> db;
      Status s = DB::Open(opts, dir, &db);
      if (!s.ok()) {
        _exit(1);
      }

      int idx = iter * 100;
      while (true) {
        std::string key = "key_" + std::to_string(idx);
        std::string val = "val_" + std::to_string(idx);
        s = db->Put(key, val);
        if (!s.ok()) {
          _exit(2);
        }
        // Notify parent only after Put with sync_writes=true returned OK.
        ssize_t w = ::write(pipefd[1], &idx, sizeof(idx));
        if (w != sizeof(idx)) {
          _exit(3);
        }
        ++idx;
      }
    }

    // Parent process
    ::close(pipefd[1]);
    std::vector<int> acked;
    int idx = 0;
    while (acked.size() < 15) {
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

    ASSERT_FALSE(acked.empty());

    // Reopen DB and verify every acknowledged key is present.
    Options opts;
    opts.sync_writes = true;
    std::unique_ptr<DB> db;
    Status s = DB::Open(opts, dir, &db);
    ASSERT_TRUE(s.ok()) << "Reopen failed at iter " << iter << ": " << s.ToString();

    for (int k : acked) {
      std::string val;
      Status gs = db->Get("key_" + std::to_string(k), &val);
      ASSERT_TRUE(gs.ok()) << "Missing acknowledged key_" << k << " at iter " << iter;
      ASSERT_EQ(val, "val_" + std::to_string(k));
      ++total_verified;
    }
  }

  EXPECT_GT(total_verified, 0);
  RemoveDirRecursive(dir);
}

}  // namespace minilsm

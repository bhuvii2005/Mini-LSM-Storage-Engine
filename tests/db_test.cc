#include "minilsm/db.h"

#include <gtest/gtest.h>
#include <unistd.h>

#include <string>
#include <vector>

#include "src/util/posix_file.h"

namespace minilsm {

namespace {

std::string TempDbDir(const std::string& name) {
  return "/tmp/minilsm_db_test_" + std::to_string(::getpid()) + "_" + name;
}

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

TEST(DBTest, OpenCreateIfMissingFalse) {
  const std::string dir = TempDbDir("no_create");
  RemoveDirRecursive(dir);

  Options opts;
  opts.create_if_missing = false;
  std::unique_ptr<DB> db;
  Status s = DB::Open(opts, dir, &db);
  EXPECT_TRUE(s.IsInvalidArgument()) << s.ToString();
  EXPECT_EQ(db, nullptr);
}

TEST(DBTest, ExclusiveLockPreventsSecondOpen) {
  const std::string dir = TempDbDir("lock");
  RemoveDirRecursive(dir);

  Options opts;
  std::unique_ptr<DB> db1;
  ASSERT_TRUE(DB::Open(opts, dir, &db1).ok());

  std::unique_ptr<DB> db2;
  Status s = DB::Open(opts, dir, &db2);
  EXPECT_TRUE(s.IsIOError()) << s.ToString();
  EXPECT_EQ(db2, nullptr);

  db1.reset();
  // After closing db1, opening db2 succeeds.
  ASSERT_TRUE(DB::Open(opts, dir, &db2).ok());
  db2.reset();
  RemoveDirRecursive(dir);
}

TEST(DBTest, PutGetDeleteAndLimits) {
  const std::string dir = TempDbDir("basic");
  RemoveDirRecursive(dir);

  Options opts;
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(opts, dir, &db).ok());

  // Limits
  EXPECT_TRUE(db->Put("", "v").IsInvalidArgument());
  EXPECT_TRUE(db->Delete("").IsInvalidArgument());
  std::string val;
  EXPECT_TRUE(db->Get("", &val).IsInvalidArgument());
  EXPECT_TRUE(db->Put(std::string(kMaxKeySize + 1, 'a'), "v").IsInvalidArgument());
  EXPECT_TRUE(db->Put("k", std::string(kMaxValueSize + 1, 'v')).IsInvalidArgument());

  // Delete missing key is OK
  EXPECT_TRUE(db->Delete("missing").ok());
  EXPECT_TRUE(db->Get("missing", &val).IsNotFound());

  // Put, Get, Overwrite, Delete, Binary keys
  ASSERT_TRUE(db->Put("k1", "v1").ok());
  ASSERT_TRUE(db->Get("k1", &val).ok());
  EXPECT_EQ(val, "v1");

  ASSERT_TRUE(db->Put("k1", "v2").ok());
  ASSERT_TRUE(db->Get("k1", &val).ok());
  EXPECT_EQ(val, "v2");

  ASSERT_TRUE(db->Delete("k1").ok());
  EXPECT_TRUE(db->Get("k1", &val).IsNotFound());

  std::string bin_key("a\0b\xff", 4);
  std::string bin_val("x\0y\x01", 4);
  ASSERT_TRUE(db->Put(bin_key, bin_val).ok());
  ASSERT_TRUE(db->Get(bin_key, &val).ok());
  EXPECT_EQ(val, bin_val);

  db.reset();
  RemoveDirRecursive(dir);
}

TEST(DBTest, ReopenReplaysWalInOrder) {
  const std::string dir = TempDbDir("reopen");
  RemoveDirRecursive(dir);

  Options opts;
  {
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
    ASSERT_TRUE(db->Put("k1", "v1").ok());
    ASSERT_TRUE(db->Put("k2", "v2").ok());
    ASSERT_TRUE(db->Delete("k1").ok());
  }

  {
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
    std::string val;
    EXPECT_TRUE(db->Get("k1", &val).IsNotFound());
    ASSERT_TRUE(db->Get("k2", &val).ok());
    EXPECT_EQ(val, "v2");

    ASSERT_TRUE(db->Put("k1", "v1_revived").ok());
    ASSERT_TRUE(db->Put("k3", "v3").ok());
  }

  {
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
    std::string val;
    ASSERT_TRUE(db->Get("k1", &val).ok());
    EXPECT_EQ(val, "v1_revived");
    ASSERT_TRUE(db->Get("k2", &val).ok());
    EXPECT_EQ(val, "v2");
    ASSERT_TRUE(db->Get("k3", &val).ok());
    EXPECT_EQ(val, "v3");
  }

  RemoveDirRecursive(dir);
}

TEST(DBTest, SmallWritesDoNotTriggerPrematureFlush) {
  const std::string dir = TempDbDir("no_premature_flush");
  RemoveDirRecursive(dir);

  Options opts;
  opts.memtable_size_bytes = 4096;
  {
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
    for (int i = 0; i < 10; ++i) {
      ASSERT_TRUE(db->Put("sk_" + std::to_string(i), "sv_" + std::to_string(i)).ok());
    }
  }

  std::vector<std::string> entries;
  ASSERT_TRUE(env::ListDir(dir, &entries).ok());
  int sst_count = 0;
  for (const auto& e : entries) {
    uint64_t num = 0;
    env::FileType ft = env::FileType::kUnknown;
    if (env::ParseFileName(e, &num, &ft) && ft == env::FileType::kSst) {
      ++sst_count;
    }
  }
  EXPECT_EQ(sst_count, 0);
  RemoveDirRecursive(dir);
}

TEST(DBTest, RestartWithDataInSSTablesAndWal) {
  const std::string dir = TempDbDir("sst_and_wal");
  RemoveDirRecursive(dir);

  Options opts;
  opts.memtable_size_bytes = 4096;

  {
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());

    for (int i = 0; i < 150; ++i) {
      ASSERT_TRUE(db->Put("k_" + std::to_string(i), std::string(100, 'a' + (i % 26))).ok());
    }
    // Leave 3 small mutations in the active MemTable / WAL
    ASSERT_TRUE(db->Put("k_0", "updated_0").ok());
    ASSERT_TRUE(db->Delete("k_1").ok());
    ASSERT_TRUE(db->Put("wal_only_1", "w1").ok());
    ASSERT_TRUE(db->Put("wal_only_2", "w2").ok());
    ASSERT_TRUE(db->Put("wal_only_3", "w3").ok());
  }

  // Verify at least one .sst existed before reopen
  {
    std::vector<std::string> entries;
    ASSERT_TRUE(env::ListDir(dir, &entries).ok());
    int sst_count = 0;
    for (const auto& e : entries) {
      uint64_t num = 0;
      env::FileType ft = env::FileType::kUnknown;
      if (env::ParseFileName(e, &num, &ft) && ft == env::FileType::kSst) {
        ++sst_count;
      }
    }
    ASSERT_GT(sst_count, 0);
  }

  {
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
    std::string val;
    ASSERT_TRUE(db->Get("k_0", &val).ok());
    EXPECT_EQ(val, "updated_0");
    EXPECT_TRUE(db->Get("k_1", &val).IsNotFound());

    for (int i = 2; i < 150; ++i) {
      ASSERT_TRUE(db->Get("k_" + std::to_string(i), &val).ok()) << "missing k_" << i;
      EXPECT_EQ(val, std::string(100, 'a' + (i % 26)));
    }
    for (int i = 1; i <= 3; ++i) {
      ASSERT_TRUE(db->Get("wal_only_" + std::to_string(i), &val).ok());
      EXPECT_EQ(val, "w" + std::to_string(i));
    }
  }

  RemoveDirRecursive(dir);
}

TEST(DBTest, OrphanSstAndManifestTmpCleanedOnOpen) {
  const std::string dir = TempDbDir("orphan_cleanup");
  RemoveDirRecursive(dir);

  Options opts;
  {
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
    ASSERT_TRUE(db->Put("k1", "v1").ok());
  }

  const std::string orphan_sst = env::SstFileName(dir, 9999);
  const std::string manifest_tmp = env::ManifestTmpFileName(dir);
  {
    std::unique_ptr<WritableFile> wf;
    ASSERT_TRUE(WritableFile::OpenTruncate(orphan_sst, &wf).ok());
    ASSERT_TRUE(wf->Append("garbage_orphan_sst").ok());
    ASSERT_TRUE(wf->Close().ok());
  }
  {
    std::unique_ptr<WritableFile> wf;
    ASSERT_TRUE(WritableFile::OpenTruncate(manifest_tmp, &wf).ok());
    ASSERT_TRUE(wf->Append("garbage_manifest_tmp").ok());
    ASSERT_TRUE(wf->Close().ok());
  }

  ASSERT_TRUE(env::FileExists(orphan_sst));
  ASSERT_TRUE(env::FileExists(manifest_tmp));

  {
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
    std::string val;
    ASSERT_TRUE(db->Get("k1", &val).ok());
    EXPECT_EQ(val, "v1");
  }

  EXPECT_FALSE(env::FileExists(orphan_sst));
  EXPECT_FALSE(env::FileExists(manifest_tmp));

  RemoveDirRecursive(dir);
}

TEST(DBTest, OpenRejectsCorruptManifest) {
  const std::string dir = TempDbDir("corrupt_manifest");
  RemoveDirRecursive(dir);

  Options opts;
  {
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
    ASSERT_TRUE(db->Put("k1", "v1").ok());
  }

  const std::string mpath = env::ManifestFileName(dir);
  std::string raw;
  {
    std::unique_ptr<SequentialFile> sf;
    ASSERT_TRUE(SequentialFile::Open(mpath, &sf).ok());
    uint64_t sz = 0;
    ASSERT_TRUE(sf->GetSize(&sz).ok());
    ASSERT_TRUE(sf->Read(sz, &raw).ok());
  }
  raw[2] ^= 0xFF;
  {
    std::unique_ptr<WritableFile> wf;
    ASSERT_TRUE(WritableFile::OpenTruncate(mpath, &wf).ok());
    ASSERT_TRUE(wf->Append(raw).ok());
    ASSERT_TRUE(wf->Close().ok());
  }

  std::unique_ptr<DB> db;
  EXPECT_TRUE(DB::Open(opts, dir, &db).IsCorruption());
  RemoveDirRecursive(dir);
}

TEST(DBTest, OpenRejectsCorruptSst) {
  const std::string dir = TempDbDir("corrupt_sst");
  RemoveDirRecursive(dir);

  Options opts;
  opts.memtable_size_bytes = 1024;
  {
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
    for (int i = 0; i < 40; ++i) {
      ASSERT_TRUE(db->Put("k_" + std::to_string(i), std::string(64, 'x')).ok());
    }
  }

  std::vector<std::string> entries;
  ASSERT_TRUE(env::ListDir(dir, &entries).ok());
  std::string sst_path;
  for (const auto& e : entries) {
    uint64_t num = 0;
    env::FileType ft = env::FileType::kUnknown;
    if (env::ParseFileName(e, &num, &ft) && ft == env::FileType::kSst) {
      sst_path = dir + "/" + e;
      break;
    }
  }
  ASSERT_FALSE(sst_path.empty());

  std::string raw;
  {
    std::unique_ptr<SequentialFile> sf;
    ASSERT_TRUE(SequentialFile::Open(sst_path, &sf).ok());
    uint64_t sz = 0;
    ASSERT_TRUE(sf->GetSize(&sz).ok());
    ASSERT_TRUE(sf->Read(sz, &raw).ok());
  }
  raw[raw.size() - 1] ^= 0xFF;  // Corrupt footer magic
  {
    std::unique_ptr<WritableFile> wf;
    ASSERT_TRUE(WritableFile::OpenTruncate(sst_path, &wf).ok());
    ASSERT_TRUE(wf->Append(raw).ok());
    ASSERT_TRUE(wf->Close().ok());
  }

  std::unique_ptr<DB> db;
  EXPECT_TRUE(DB::Open(opts, dir, &db).IsCorruption());
  RemoveDirRecursive(dir);
}

TEST(DBTest, OpenRejectsCorruptMiddleWalAndTruncatesTornTail) {
  const std::string dir = TempDbDir("corrupt_wal");
  RemoveDirRecursive(dir);

  Options opts;
  {
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
    ASSERT_TRUE(db->Put("k1", "v1").ok());
    ASSERT_TRUE(db->Put("k2", "v2").ok());
    ASSERT_TRUE(db->Put("k3", "v3").ok());
  }

  std::vector<std::string> entries;
  ASSERT_TRUE(env::ListDir(dir, &entries).ok());
  std::string wal_path;
  for (const auto& e : entries) {
    uint64_t num = 0;
    env::FileType ft = env::FileType::kUnknown;
    if (env::ParseFileName(e, &num, &ft) && ft == env::FileType::kWal) {
      wal_path = dir + "/" + e;
      break;
    }
  }
  ASSERT_FALSE(wal_path.empty());

  std::string orig_wal;
  {
    std::unique_ptr<SequentialFile> sf;
    ASSERT_TRUE(SequentialFile::Open(wal_path, &sf).ok());
    uint64_t sz = 0;
    ASSERT_TRUE(sf->GetSize(&sz).ok());
    ASSERT_TRUE(sf->Read(sz, &orig_wal).ok());
  }

  // Corrupt first record (middle of WAL) -> DB::Open must return Corruption
  std::string bad_mid = orig_wal;
  bad_mid[0] ^= 0xFF;
  {
    std::unique_ptr<WritableFile> wf;
    ASSERT_TRUE(WritableFile::OpenTruncate(wal_path, &wf).ok());
    ASSERT_TRUE(wf->Append(bad_mid).ok());
    ASSERT_TRUE(wf->Close().ok());
  }
  {
    std::unique_ptr<DB> db;
    EXPECT_TRUE(DB::Open(opts, dir, &db).IsCorruption());
  }

  // Restore valid WAL and truncate last 3 bytes (torn tail) -> DB::Open succeeds
  {
    std::unique_ptr<WritableFile> wf;
    ASSERT_TRUE(WritableFile::OpenTruncate(wal_path, &wf).ok());
    ASSERT_TRUE(wf->Append(std::string_view(orig_wal.data(), orig_wal.size() - 3)).ok());
    ASSERT_TRUE(wf->Close().ok());
  }
  {
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
    std::string val;
    ASSERT_TRUE(db->Get("k1", &val).ok());
    EXPECT_EQ(val, "v1");
    ASSERT_TRUE(db->Get("k2", &val).ok());
    EXPECT_EQ(val, "v2");
    EXPECT_TRUE(db->Get("k3", &val).IsNotFound());
  }

  RemoveDirRecursive(dir);
}

TEST(DBTest, OpenDeletesStaleWalFiles) {
  const std::string dir = TempDbDir("stale_wal");
  RemoveDirRecursive(dir);

  Options opts;
  opts.memtable_size_bytes = 512;
  {
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
    for (int i = 0; i < 20; ++i) {
      ASSERT_TRUE(db->Put("key_" + std::to_string(i), std::string(64, 'a')).ok());
    }
  }

  // Create a stale WAL file with number 0 (< current_wal_number >= 1)
  const std::string stale_wal = env::WalFileName(dir, 0);
  {
    std::unique_ptr<WritableFile> wf;
    ASSERT_TRUE(WritableFile::OpenTruncate(stale_wal, &wf).ok());
    ASSERT_TRUE(wf->Append("stale_wal_bytes").ok());
    ASSERT_TRUE(wf->Close().ok());
  }
  ASSERT_TRUE(env::FileExists(stale_wal));

  {
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
    for (int i = 0; i < 20; ++i) {
      std::string val;
      ASSERT_TRUE(db->Get("key_" + std::to_string(i), &val).ok());
      EXPECT_EQ(val, std::string(64, 'a'));
    }
  }

  EXPECT_FALSE(env::FileExists(stale_wal));
  RemoveDirRecursive(dir);
}

}  // namespace minilsm

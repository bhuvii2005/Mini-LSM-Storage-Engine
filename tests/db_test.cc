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

}  // namespace minilsm

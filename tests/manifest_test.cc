#include "src/db/manifest.h"

#include <gtest/gtest.h>
#include <unistd.h>

#include <string>
#include <vector>

#include "src/util/coding.h"
#include "src/util/crc32c.h"
#include "src/util/posix_file.h"

namespace minilsm {

namespace {

void RemoveDir(const std::string& dir) {
  std::vector<std::string> entries;
  if (env::ListDir(dir, &entries).ok()) {
    for (const auto& e : entries) {
      (void)env::DeleteFile(dir + "/" + e);
    }
  }
  ::rmdir(dir.c_str());
}

}  // namespace

TEST(ManifestTest, WriteAndReadRoundTrip) {
  const std::string dir = "/tmp/minilsm_manifest_test_" + std::to_string(::getpid());
  RemoveDir(dir);
  ASSERT_TRUE(env::CreateDirIfMissing(dir).ok());

  ManifestState out;
  out.next_file_number = 42;
  out.current_wal_number = 41;
  out.files.push_back({0, 10, 1234, "a", "m", nullptr});
  out.files.push_back({1, 5, 5678, "a", "z", nullptr});

  ASSERT_TRUE(Manifest::Write(dir, out).ok());
  EXPECT_FALSE(env::FileExists(env::ManifestTmpFileName(dir)));
  EXPECT_TRUE(env::FileExists(env::ManifestFileName(dir)));

  ManifestState in;
  ASSERT_TRUE(Manifest::Read(dir, &in).ok());
  EXPECT_EQ(in.next_file_number, 42u);
  EXPECT_EQ(in.current_wal_number, 41u);
  ASSERT_EQ(in.files.size(), 2u);
  EXPECT_EQ(in.files[0].level, 0);
  EXPECT_EQ(in.files[0].file_number, 10u);
  EXPECT_EQ(in.files[0].min_key, "a");
  EXPECT_EQ(in.files[0].max_key, "m");
  EXPECT_EQ(in.files[1].level, 1);
  EXPECT_EQ(in.files[1].file_number, 5u);

  RemoveDir(dir);
}

TEST(ManifestTest, CorruptManifestRejected) {
  const std::string dir = "/tmp/minilsm_manifest_corrupt_" + std::to_string(::getpid());
  RemoveDir(dir);
  ASSERT_TRUE(env::CreateDirIfMissing(dir).ok());

  ManifestState out;
  out.next_file_number = 3;
  out.current_wal_number = 2;
  ASSERT_TRUE(Manifest::Write(dir, out).ok());

  const std::string path = env::ManifestFileName(dir);
  std::string raw;
  {
    std::unique_ptr<SequentialFile> sf;
    ASSERT_TRUE(SequentialFile::Open(path, &sf).ok());
    uint64_t sz = 0;
    ASSERT_TRUE(sf->GetSize(&sz).ok());
    ASSERT_TRUE(sf->Read(sz, &raw).ok());
  }

  // Flip a byte in the middle
  raw[10] ^= 0xFF;
  {
    std::unique_ptr<WritableFile> wf;
    ASSERT_TRUE(WritableFile::OpenTruncate(path, &wf).ok());
    ASSERT_TRUE(wf->Append(raw).ok());
    ASSERT_TRUE(wf->Close().ok());
  }

  ManifestState in;
  EXPECT_TRUE(Manifest::Read(dir, &in).IsCorruption());

  RemoveDir(dir);
}

TEST(ManifestTest, RejectsExcessiveNumFilesAndInvalidLevel) {
  const std::string dir = "/tmp/minilsm_manifest_hardening_" + std::to_string(::getpid());
  RemoveDir(dir);
  ASSERT_TRUE(env::CreateDirIfMissing(dir).ok());

  // 1. Excessive num_files (0xFFFFFFFF)
  {
    std::string buf;
    PutFixed64(&buf, kManifestMagicNumber);
    PutFixed64(&buf, 2);
    PutFixed64(&buf, 1);
    PutFixed32(&buf, 0xFFFFFFFFu);
    PutFixed32(&buf, crc32c::Value(buf.data(), buf.size()));

    std::unique_ptr<WritableFile> wf;
    ASSERT_TRUE(WritableFile::OpenTruncate(env::ManifestFileName(dir), &wf).ok());
    ASSERT_TRUE(wf->Append(buf).ok());
    ASSERT_TRUE(wf->Close().ok());

    ManifestState in;
    EXPECT_TRUE(Manifest::Read(dir, &in).IsCorruption());
  }

  // 2. Invalid level (level = 2)
  {
    ManifestState out;
    out.next_file_number = 3;
    out.current_wal_number = 2;
    out.files.push_back({2, 1, 100, "a", "b", nullptr});
    ASSERT_TRUE(Manifest::Write(dir, out).ok());

    ManifestState in;
    EXPECT_TRUE(Manifest::Read(dir, &in).IsCorruption());
  }

  RemoveDir(dir);
}

}  // namespace minilsm

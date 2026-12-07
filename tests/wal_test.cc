#include "src/wal/wal.h"

#include <gtest/gtest.h>
#include <unistd.h>

#include <string>
#include <vector>

#include "src/util/posix_file.h"

namespace minilsm {

namespace {

std::string TempWalPath(const std::string& name) {
  return "/tmp/minilsm_wal_test_" + std::to_string(::getpid()) + "_" + name + ".wal";
}

struct ReplayedRecord {
  ValueType type;
  std::string key;
  std::string value;
};

}  // namespace

TEST(WalTest, WriteAndReplayRoundTrip) {
  const std::string path = TempWalPath("roundtrip");
  (void)env::DeleteFile(path);

  {
    std::unique_ptr<WritableFile> wf;
    ASSERT_TRUE(WritableFile::OpenTruncate(path, &wf).ok());
    WalWriter writer(std::move(wf), false);

    ASSERT_TRUE(writer.Append(ValueType::kValue, "k1", "v1").ok());
    ASSERT_TRUE(
        writer.Append(ValueType::kValue, std::string("k\0 2", 4), std::string("v\0 2", 4)).ok());
    ASSERT_TRUE(writer.Append(ValueType::kDeletion, "k1", "").ok());
    ASSERT_TRUE(writer.Close().ok());
  }

  std::vector<ReplayedRecord> records;
  Status s = WalReader::Replay(path, true,
                               [&](ValueType type, std::string_view key, std::string_view value) {
                                 records.push_back({type, std::string(key), std::string(value)});
                               });
  ASSERT_TRUE(s.ok()) << s.ToString();
  ASSERT_EQ(records.size(), 3u);

  EXPECT_EQ(records[0].type, ValueType::kValue);
  EXPECT_EQ(records[0].key, "k1");
  EXPECT_EQ(records[0].value, "v1");

  EXPECT_EQ(records[1].type, ValueType::kValue);
  EXPECT_EQ(records[1].key, std::string("k\0 2", 4));
  EXPECT_EQ(records[1].value, std::string("v\0 2", 4));

  EXPECT_EQ(records[2].type, ValueType::kDeletion);
  EXPECT_EQ(records[2].key, "k1");

  (void)env::DeleteFile(path);
}

TEST(WalTest, TornTailTruncatedOnLastWal) {
  const std::string path = TempWalPath("torn_tail");
  (void)env::DeleteFile(path);

  uint64_t size_after_two = 0;
  {
    std::unique_ptr<WritableFile> wf;
    ASSERT_TRUE(WritableFile::OpenTruncate(path, &wf).ok());
    WalWriter writer(std::move(wf), false);
    ASSERT_TRUE(writer.Append(ValueType::kValue, "k1", "v1").ok());
    ASSERT_TRUE(writer.Append(ValueType::kValue, "k2", "v2").ok());
    size_after_two = writer.BytesWritten();
    ASSERT_TRUE(writer.Append(ValueType::kValue, "k3", "long_value_that_gets_torn").ok());
    ASSERT_TRUE(writer.Close().ok());
  }

  // Case A: Truncate mid-payload of 3rd record
  ASSERT_TRUE(env::TruncateFile(path, size_after_two + 12).ok());
  std::vector<ReplayedRecord> records;
  Status s = WalReader::Replay(path, true,
                               [&](ValueType type, std::string_view key, std::string_view value) {
                                 records.push_back({type, std::string(key), std::string(value)});
                               });
  ASSERT_TRUE(s.ok()) << s.ToString();
  ASSERT_EQ(records.size(), 2u);
  EXPECT_EQ(records[0].key, "k1");
  EXPECT_EQ(records[1].key, "k2");

  uint64_t new_size = 0;
  ASSERT_TRUE(env::GetFileSize(path, &new_size).ok());
  EXPECT_EQ(new_size, size_after_two);

  // Case B: Short header (3 trailing garbage bytes)
  {
    std::unique_ptr<WritableFile> wf;
    ASSERT_TRUE(WritableFile::OpenAppend(path, &wf).ok());
    ASSERT_TRUE(wf->Append("abc").ok());
    ASSERT_TRUE(wf->Close().ok());
  }
  records.clear();
  s = WalReader::Replay(path, true,
                        [&](ValueType type, std::string_view key, std::string_view value) {
                          records.push_back({type, std::string(key), std::string(value)});
                        });
  ASSERT_TRUE(s.ok()) << s.ToString();
  ASSERT_EQ(records.size(), 2u);

  (void)env::DeleteFile(path);
}

TEST(WalTest, BadCrcInMiddleReturnsCorruption) {
  const std::string path = TempWalPath("middle_corrupt");
  (void)env::DeleteFile(path);

  {
    std::unique_ptr<WritableFile> wf;
    ASSERT_TRUE(WritableFile::OpenTruncate(path, &wf).ok());
    WalWriter writer(std::move(wf), false);
    ASSERT_TRUE(writer.Append(ValueType::kValue, "k1", "v1").ok());
    ASSERT_TRUE(writer.Append(ValueType::kValue, "k2", "v2").ok());
    ASSERT_TRUE(writer.Append(ValueType::kValue, "k3", "v3").ok());
    ASSERT_TRUE(writer.Close().ok());
  }

  // Flip a byte in the first record's CRC (byte 0)
  std::string contents;
  {
    std::unique_ptr<SequentialFile> sf;
    ASSERT_TRUE(SequentialFile::Open(path, &sf).ok());
    uint64_t sz = 0;
    ASSERT_TRUE(sf->GetSize(&sz).ok());
    ASSERT_TRUE(sf->Read(sz, &contents).ok());
  }
  contents[0] ^= 0xFF;
  {
    std::unique_ptr<WritableFile> wf;
    ASSERT_TRUE(WritableFile::OpenTruncate(path, &wf).ok());
    ASSERT_TRUE(wf->Append(contents).ok());
    ASSERT_TRUE(wf->Close().ok());
  }

  Status s = WalReader::Replay(path, true, [](ValueType, std::string_view, std::string_view) {});
  EXPECT_TRUE(s.IsCorruption()) << s.ToString();

  (void)env::DeleteFile(path);
}

TEST(WalTest, TornTailInNonLastWalReturnsCorruption) {
  const std::string path = TempWalPath("non_last_torn");
  (void)env::DeleteFile(path);

  {
    std::unique_ptr<WritableFile> wf;
    ASSERT_TRUE(WritableFile::OpenTruncate(path, &wf).ok());
    WalWriter writer(std::move(wf), false);
    ASSERT_TRUE(writer.Append(ValueType::kValue, "k1", "v1").ok());
    ASSERT_TRUE(writer.Close().ok());
  }

  uint64_t sz = 0;
  ASSERT_TRUE(env::GetFileSize(path, &sz).ok());
  ASSERT_TRUE(env::TruncateFile(path, sz - 2).ok());

  Status s = WalReader::Replay(path, false, [](ValueType, std::string_view, std::string_view) {});
  EXPECT_TRUE(s.IsCorruption()) << s.ToString();

  (void)env::DeleteFile(path);
}

TEST(WalTest, TrailingZeroFilledBytesTruncatedOnLastWal) {
  const std::string path = TempWalPath("zero_tail_last");
  (void)env::DeleteFile(path);

  {
    std::unique_ptr<WritableFile> wf;
    ASSERT_TRUE(WritableFile::OpenTruncate(path, &wf).ok());
    WalWriter writer(std::move(wf), false);
    ASSERT_TRUE(writer.Append(ValueType::kValue, "k1", "v1").ok());
    ASSERT_TRUE(writer.Append(ValueType::kValue, "k2", "v2").ok());
    ASSERT_TRUE(writer.Close().ok());
  }

  uint64_t orig_size = 0;
  ASSERT_TRUE(env::GetFileSize(path, &orig_size).ok());

  {
    std::unique_ptr<WritableFile> wf;
    ASSERT_TRUE(WritableFile::OpenAppend(path, &wf).ok());
    ASSERT_TRUE(wf->Append(std::string(64, '\0')).ok());
    ASSERT_TRUE(wf->Close().ok());
  }

  std::vector<std::pair<std::string, std::string>> records;
  Status s =
      WalReader::Replay(path, true, [&](ValueType type, std::string_view k, std::string_view v) {
        ASSERT_EQ(type, ValueType::kValue);
        records.emplace_back(std::string(k), std::string(v));
      });
  ASSERT_TRUE(s.ok()) << s.ToString();
  ASSERT_EQ(records.size(), 2u);
  EXPECT_EQ(records[0].first, "k1");
  EXPECT_EQ(records[1].first, "k2");

  uint64_t new_size = 0;
  ASSERT_TRUE(env::GetFileSize(path, &new_size).ok());
  EXPECT_EQ(new_size, orig_size);

  (void)env::DeleteFile(path);
}

TEST(WalTest, ZeroFilledHeaderInMiddleOfWalReturnsCorruption) {
  const std::string path = TempWalPath("zero_middle");
  (void)env::DeleteFile(path);

  {
    std::unique_ptr<WritableFile> wf;
    ASSERT_TRUE(WritableFile::OpenTruncate(path, &wf).ok());
    WalWriter writer(std::move(wf), false);
    ASSERT_TRUE(writer.Append(ValueType::kValue, "k1", "v1").ok());
    ASSERT_TRUE(writer.Close().ok());
  }
  {
    std::unique_ptr<WritableFile> wf;
    ASSERT_TRUE(WritableFile::OpenAppend(path, &wf).ok());
    ASSERT_TRUE(wf->Append(std::string(8, '\0')).ok());
    WalWriter writer(std::move(wf), false);
    ASSERT_TRUE(writer.Append(ValueType::kValue, "k2", "v2").ok());
    ASSERT_TRUE(writer.Close().ok());
  }

  Status s = WalReader::Replay(path, true, [](ValueType, std::string_view, std::string_view) {});
  EXPECT_TRUE(s.IsCorruption()) << s.ToString();

  (void)env::DeleteFile(path);
}

TEST(WalTest, TrailingZeroFilledBytesInNonLastWalReturnsCorruption) {
  const std::string path = TempWalPath("zero_tail_non_last");
  (void)env::DeleteFile(path);

  {
    std::unique_ptr<WritableFile> wf;
    ASSERT_TRUE(WritableFile::OpenTruncate(path, &wf).ok());
    WalWriter writer(std::move(wf), false);
    ASSERT_TRUE(writer.Append(ValueType::kValue, "k1", "v1").ok());
    ASSERT_TRUE(writer.Close().ok());
  }
  {
    std::unique_ptr<WritableFile> wf;
    ASSERT_TRUE(WritableFile::OpenAppend(path, &wf).ok());
    ASSERT_TRUE(wf->Append(std::string(64, '\0')).ok());
    ASSERT_TRUE(wf->Close().ok());
  }

  Status s = WalReader::Replay(path, false, [](ValueType, std::string_view, std::string_view) {});
  EXPECT_TRUE(s.IsCorruption()) << s.ToString();

  (void)env::DeleteFile(path);
}

}  // namespace minilsm

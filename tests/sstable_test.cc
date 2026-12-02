#include "src/sstable/sstable.h"

#include <gtest/gtest.h>
#include <unistd.h>

#include <iomanip>
#include <sstream>
#include <string>

#include "src/memtable/memtable.h"
#include "src/util/coding.h"
#include "src/util/posix_file.h"

namespace minilsm {

namespace {

std::string TempSstPath(const std::string& name) {
  return "/tmp/minilsm_sst_test_" + std::to_string(::getpid()) + "_" + name + ".sst";
}

std::string FormatKey(int i) {
  std::ostringstream oss;
  oss << "key_" << std::setw(6) << std::setfill('0') << i;
  return oss.str();
}

}  // namespace

TEST(SSTableTest, RoundTrip100kEntries) {
  const std::string path = TempSstPath("100k");
  (void)env::DeleteFile(path);

  MemTable mem;
  constexpr int kCount = 100000;
  for (int i = 0; i < kCount; ++i) {
    if (i % 10 == 0) {
      mem.Delete(FormatKey(i));
    } else {
      mem.Put(FormatKey(i), "val_" + std::to_string(i));
    }
  }

  Options opts;
  uint64_t file_size = 0;
  std::string min_key, max_key;
  ASSERT_TRUE(WriteMemTableToSst(mem, path, opts, &file_size, &min_key, &max_key).ok());
  EXPECT_GT(file_size, kSstFooterSize);
  EXPECT_EQ(min_key, FormatKey(0));
  EXPECT_EQ(max_key, FormatKey(kCount - 1));

  std::shared_ptr<SSTableReader> reader;
  ASSERT_TRUE(SSTableReader::Open(path, &reader).ok());
  EXPECT_EQ(reader->EntryCount(), static_cast<uint64_t>(kCount));
  EXPECT_EQ(reader->MinKey(), min_key);
  EXPECT_EQ(reader->MaxKey(), max_key);

  // Point lookups
  for (int i = 0; i < kCount; i += 97) {
    ValueType type = ValueType::kValue;
    std::string val;
    bool found = false;
    ASSERT_TRUE(reader->Get(FormatKey(i), &type, &val, &found).ok());
    ASSERT_TRUE(found);
    if (i % 10 == 0) {
      EXPECT_EQ(type, ValueType::kDeletion);
    } else {
      EXPECT_EQ(type, ValueType::kValue);
      EXPECT_EQ(val, "val_" + std::to_string(i));
    }
  }

  // Missing key
  {
    ValueType type = ValueType::kValue;
    std::string val;
    bool found = true;
    ASSERT_TRUE(reader->Get("missing_key", &type, &val, &found).ok());
    EXPECT_FALSE(found);
  }

  // Full iterator scan
  SSTableReader::Iterator it(reader);
  it.SeekToFirst();
  for (int i = 0; i < kCount; ++i) {
    ASSERT_TRUE(it.Valid()) << "at i=" << i;
    EXPECT_EQ(it.key(), FormatKey(i));
    if (i % 10 == 0) {
      EXPECT_EQ(it.type(), ValueType::kDeletion);
    } else {
      EXPECT_EQ(it.type(), ValueType::kValue);
      EXPECT_EQ(it.value(), "val_" + std::to_string(i));
    }
    it.Next();
  }
  EXPECT_FALSE(it.Valid());
  EXPECT_TRUE(it.status().ok());

  // Seek test
  it.Seek(FormatKey(50000));
  ASSERT_TRUE(it.Valid());
  EXPECT_EQ(it.key(), FormatKey(50000));
  it.Seek("zzz");
  EXPECT_FALSE(it.Valid());

  (void)env::DeleteFile(path);
}

TEST(SSTableTest, CorruptAndTruncatedFilesRejected) {
  const std::string path = TempSstPath("corrupt");
  (void)env::DeleteFile(path);

  MemTable mem;
  for (int i = 0; i < 100; ++i) {
    mem.Put(FormatKey(i), "value_" + std::to_string(i));
  }
  Options opts;
  uint64_t file_size = 0;
  ASSERT_TRUE(WriteMemTableToSst(mem, path, opts, &file_size, nullptr, nullptr).ok());

  std::string original;
  {
    std::unique_ptr<SequentialFile> sf;
    ASSERT_TRUE(SequentialFile::Open(path, &sf).ok());
    ASSERT_TRUE(sf->Read(file_size, &original).ok());
  }

  // 1. Truncated footer
  {
    ASSERT_TRUE(env::TruncateFile(path, 20).ok());
    std::shared_ptr<SSTableReader> reader;
    EXPECT_TRUE(SSTableReader::Open(path, &reader).IsCorruption());
  }

  // 2. Bad magic
  {
    std::string bad = original;
    bad.back() ^= 0xFF;
    std::unique_ptr<WritableFile> wf;
    ASSERT_TRUE(WritableFile::OpenTruncate(path, &wf).ok());
    ASSERT_TRUE(wf->Append(bad).ok());
    ASSERT_TRUE(wf->Close().ok());

    std::shared_ptr<SSTableReader> reader;
    EXPECT_TRUE(SSTableReader::Open(path, &reader).IsCorruption());
  }

  // 3. Corrupted data block byte
  {
    std::string bad = original;
    bad[5] ^= 0xFF;
    std::unique_ptr<WritableFile> wf;
    ASSERT_TRUE(WritableFile::OpenTruncate(path, &wf).ok());
    ASSERT_TRUE(wf->Append(bad).ok());
    ASSERT_TRUE(wf->Close().ok());

    std::shared_ptr<SSTableReader> reader;
    ASSERT_TRUE(SSTableReader::Open(path, &reader).ok());
    ValueType type = ValueType::kValue;
    std::string val;
    bool found = false;
    Status s = reader->Get(FormatKey(0), &type, &val, &found);
    EXPECT_TRUE(s.IsCorruption()) << s.ToString();
  }

  (void)env::DeleteFile(path);
}

TEST(SSTableTest, ByteFlipAndTruncationSweepNeverCrashes) {
  const std::string path = TempSstPath("sweep");
  (void)env::DeleteFile(path);

  MemTable mem;
  for (int i = 0; i < 20; ++i) {
    mem.Put(FormatKey(i), "val_" + std::to_string(i));
  }
  Options opts;
  opts.block_size_bytes = 128;  // Multiple small blocks
  uint64_t file_size = 0;
  ASSERT_TRUE(WriteMemTableToSst(mem, path, opts, &file_size, nullptr, nullptr).ok());

  std::string original;
  {
    std::unique_ptr<SequentialFile> sf;
    ASSERT_TRUE(SequentialFile::Open(path, &sf).ok());
    ASSERT_TRUE(sf->Read(file_size, &original).ok());
  }

  // Flip every byte one at a time
  for (size_t pos = 0; pos < original.size(); ++pos) {
    std::string mutated = original;
    mutated[pos] ^= 0x5A;
    {
      std::unique_ptr<WritableFile> wf;
      ASSERT_TRUE(WritableFile::OpenTruncate(path, &wf).ok());
      ASSERT_TRUE(wf->Append(mutated).ok());
      ASSERT_TRUE(wf->Close().ok());
    }

    std::shared_ptr<SSTableReader> reader;
    Status open_s = SSTableReader::Open(path, &reader);
    if (open_s.ok()) {
      for (int i = 0; i < 20; ++i) {
        ValueType t = ValueType::kValue;
        std::string v;
        bool found = false;
        (void)reader->Get(FormatKey(i), &t, &v, &found);
      }
      SSTableReader::Iterator it(reader);
      for (it.SeekToFirst(); it.Valid(); it.Next()) {
      }
    }
  }

  // Truncate at every length 0..file_size-1
  for (size_t len = 0; len < original.size(); ++len) {
    {
      std::unique_ptr<WritableFile> wf;
      ASSERT_TRUE(WritableFile::OpenTruncate(path, &wf).ok());
      ASSERT_TRUE(wf->Append(std::string_view(original.data(), len)).ok());
      ASSERT_TRUE(wf->Close().ok());
    }
    std::shared_ptr<SSTableReader> reader;
    EXPECT_FALSE(SSTableReader::Open(path, &reader).ok()) << "len=" << len;
  }

  (void)env::DeleteFile(path);
}

TEST(SSTableTest, OverflowSizeInFooterRejected) {
  const std::string path = TempSstPath("overflow_footer");
  (void)env::DeleteFile(path);

  std::string buf(64, '\0');
  // Put a 48-byte footer at offset 16 with bloom_size = 0xFFFFFFFFFFFFFFFE
  const uint64_t huge_size = 0xFFFFFFFFFFFFFFFEULL;
  EncodeFixed64(&buf[16 + 0], 0);                 // bloom_offset
  EncodeFixed64(&buf[16 + 8], huge_size);         // bloom_size (overflows size + 4!)
  EncodeFixed64(&buf[16 + 16], 0);                // index_offset
  EncodeFixed64(&buf[16 + 24], 0);                // index_size
  EncodeFixed64(&buf[16 + 32], 0);                // entry_count
  EncodeFixed64(&buf[16 + 40], kSstMagicNumber);  // magic

  {
    std::unique_ptr<WritableFile> wf;
    ASSERT_TRUE(WritableFile::OpenTruncate(path, &wf).ok());
    ASSERT_TRUE(wf->Append(buf).ok());
    ASSERT_TRUE(wf->Close().ok());
  }

  std::shared_ptr<SSTableReader> reader;
  Status s = SSTableReader::Open(path, &reader);
  EXPECT_TRUE(s.IsCorruption()) << s.ToString();

  (void)env::DeleteFile(path);
}

}  // namespace minilsm

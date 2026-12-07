#include "src/db/manifest.h"

#include "src/util/coding.h"
#include "src/util/crc32c.h"
#include "src/util/posix_file.h"

namespace minilsm {

Status Manifest::Write(const std::string& db_path, const ManifestState& state) {
  std::string buf;
  PutFixed64(&buf, kManifestMagicNumber);
  PutFixed64(&buf, state.next_file_number);
  PutFixed64(&buf, state.current_wal_number);
  PutFixed32(&buf, static_cast<uint32_t>(state.files.size()));

  for (const auto& f : state.files) {
    buf.push_back(static_cast<char>(f.level));
    PutFixed64(&buf, f.file_number);
    PutFixed64(&buf, f.file_size);
    PutVarint32(&buf, static_cast<uint32_t>(f.min_key.size()));
    buf.append(f.min_key);
    PutVarint32(&buf, static_cast<uint32_t>(f.max_key.size()));
    buf.append(f.max_key);
  }

  const uint32_t crc = crc32c::Value(buf.data(), buf.size());
  PutFixed32(&buf, crc);

  const std::string tmp_path = env::ManifestTmpFileName(db_path);
  const std::string final_path = env::ManifestFileName(db_path);

  std::unique_ptr<WritableFile> file;
  Status s = WritableFile::OpenTruncate(tmp_path, &file);
  if (!s.ok()) {
    return s;
  }
  s = file->Append(buf);
  if (!s.ok()) {
    return s;
  }
  s = file->Sync();
  if (!s.ok()) {
    return s;
  }
  s = file->Close();
  if (!s.ok()) {
    return s;
  }

  s = env::RenameFile(tmp_path, final_path);
  if (!s.ok()) {
    return s;
  }
  return env::SyncDirectory(db_path);
}

Status Manifest::Read(const std::string& db_path, ManifestState* state) {
  const std::string path = env::ManifestFileName(db_path);
  std::unique_ptr<SequentialFile> file;
  Status s = SequentialFile::Open(path, &file);
  if (!s.ok()) {
    return s;
  }

  uint64_t file_size = 0;
  s = file->GetSize(&file_size);
  if (!s.ok()) {
    return s;
  }
  // Minimum: magic(8) + next_file(8) + wal(8) + count(4) + crc(4) = 32 bytes
  if (file_size < 32) {
    return Status::Corruption("MANIFEST file too small");
  }

  std::string data;
  s = file->Read(file_size, &data);
  if (!s.ok()) {
    return s;
  }
  if (data.size() != file_size) {
    return Status::Corruption("unexpected EOF reading MANIFEST");
  }

  const uint32_t expected_crc = DecodeFixed32(data.data() + data.size() - 4);
  const uint32_t actual_crc = crc32c::Value(data.data(), data.size() - 4);
  if (actual_crc != expected_crc) {
    return Status::Corruption("MANIFEST CRC mismatch");
  }

  std::string_view sv(data.data(), data.size() - 4);
  const uint64_t magic = DecodeFixed64(sv.data());
  if (magic != kManifestMagicNumber) {
    return Status::Corruption("invalid MANIFEST magic number");
  }
  sv.remove_prefix(8);

  state->next_file_number = DecodeFixed64(sv.data());
  sv.remove_prefix(8);
  state->current_wal_number = DecodeFixed64(sv.data());
  sv.remove_prefix(8);
  const uint32_t num_files = DecodeFixed32(sv.data());
  sv.remove_prefix(4);

  // Each file entry is at least 19 bytes: level(1) + file_number(8) + file_size(8) + 2
  // varints(>=2).
  if (num_files > sv.size() / 19) {
    return Status::Corruption("MANIFEST num_files exceeds remaining bytes");
  }
  state->files.clear();
  state->files.reserve(num_files);
  for (uint32_t i = 0; i < num_files; ++i) {
    if (sv.size() < 1 + 8 + 8) {
      return Status::Corruption("truncated file entry in MANIFEST");
    }
    FileMetaData meta;
    meta.level = static_cast<uint8_t>(sv[0]);
    if (meta.level != 0 && meta.level != 1) {
      return Status::Corruption("invalid level in MANIFEST");
    }
    sv.remove_prefix(1);
    meta.file_number = DecodeFixed64(sv.data());
    sv.remove_prefix(8);
    meta.file_size = DecodeFixed64(sv.data());
    sv.remove_prefix(8);

    uint32_t min_len = 0;
    if (!GetVarint32(&sv, &min_len) || min_len > sv.size()) {
      return Status::Corruption("corrupt min_key in MANIFEST");
    }
    meta.min_key.assign(sv.substr(0, min_len));
    sv.remove_prefix(min_len);

    uint32_t max_len = 0;
    if (!GetVarint32(&sv, &max_len) || max_len > sv.size()) {
      return Status::Corruption("corrupt max_key in MANIFEST");
    }
    meta.max_key.assign(sv.substr(0, max_len));
    sv.remove_prefix(max_len);

    state->files.push_back(std::move(meta));
  }

  if (!sv.empty()) {
    return Status::Corruption("trailing bytes in MANIFEST");
  }

  return Status::OK();
}

}  // namespace minilsm

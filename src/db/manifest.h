#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "minilsm/status.h"
#include "src/db/version.h"

namespace minilsm {

constexpr uint64_t kManifestMagicNumber = 0x4D4E465354303031ULL;  // "MNFST001"

struct ManifestState {
  uint64_t next_file_number = 1;
  uint64_t current_wal_number = 1;
  std::vector<FileMetaData> files;
};

class Manifest {
 public:
  // Atomically writes MANIFEST via:
  //   write MANIFEST.tmp -> fsync -> rename to MANIFEST -> fsync directory.
  static Status Write(const std::string& db_path, const ManifestState& state);

  // Reads and verifies MANIFEST (magic + trailing CRC32C).
  static Status Read(const std::string& db_path, ManifestState* state);
};

}  // namespace minilsm

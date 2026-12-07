# `minilsm` Interview Preparation & Complete Codebase Guide (Milestones 1–5)

This document is a complete, interview-ready reference for `minilsm`. It covers the system architecture, why each technology/algorithm was chosen over alternatives, a file-by-file breakdown with the core code explained, and high-yield interview Q&A.

---

## 1. High-Level Architecture & Tech Stack

### 1.1 What is `minilsm`?
`minilsm` is an embedded, crash-safe Log-Structured Merge-tree (LSM-tree) key-value storage engine written in **C++17** for **Linux (POSIX)**, modeled after LevelDB.

### 1.2 Why This Tech Stack?
- **C++17:** Zero-cost abstractions (`std::string_view` for zero-copy key/value slices, `std::unique_ptr`/`std::shared_ptr` for deterministic RAII memory & file lifetime management, `constexpr` compile-time CRC tables, `std::atomic` for lock-free skip list reads).
- **Direct POSIX Syscalls (`open`, `pread`, `write`, `fsync`, `rename`, `flock`) instead of `std::fstream`:**
  - `std::fstream` buffers in userspace and does **not** expose `fsync()` or `pread()`. Without `fsync()`, you cannot guarantee crash durability; without `pread()`, concurrent readers sharing an `SSTableReader` would contend on a single file offset (`lseek` + `read` race).
- **Zero Third-Party Runtime Dependencies (except GoogleTest for tests):**
  - Implementing CRC32C, Varint, MurmurHash64A, Arena, SkipList, and BloomFilter from scratch demonstrates systems fundamentals and keeps the binary tiny and auditable.
- **No Exceptions Across Public API (`[[nodiscard]] Status`):**
  - Storage engines must make every I/O or corruption failure explicit. `[[nodiscard]]` prevents callers from silently ignoring disk/corruption errors.

### 1.3 Write Path & Read Path (Current State: M1–M5)
- **Write Path:**
  1. `Put(k, v)` / `Delete(k)` acquires `write_mutex_` (serializing writers).
  2. Appends record `[crc32c][len][type][key_len][key]([val_len][val])` to the active WAL (and `fsync`s if `sync_writes=true`).
  3. Inserts/overwrites in the active `MemTable` (SkipList) and increments `data_bytes_`.
  4. When `ApproximateDataSize() >= memtable_size_bytes`: freezes active `MemTable` (`imm_`), opens a new `MemTable` + new WAL, flushes `imm_` to an L0 SSTable (`fsync`), atomically updates `MANIFEST`, and deletes the old WAL.
- **Read Path (Newest Wins):**
  1. Under `mu_` (held for nanoseconds, never during I/O), grab `shared_ptr`s to `mem_`, `imm_`, and `version_`.
  2. Check `mem_` → `imm_` → L0 SSTables (newest to oldest, checking `[min_key, max_key]` then Bloom filter, then `pread` data block) → L1 SSTables (binary search on `min_key`, at most 1 file).
  3. First hit wins; a tombstone (`ValueType::kDeletion`) immediately returns `Status::NotFound`.

---

## 2. File-by-File Code & Design Breakdown

### 2.1 Public Headers (`include/minilsm/`)
- **`include/minilsm/status.h` & `src/util/status.cc`**
  - **What it does:** Defines `class [[nodiscard]] Status` with codes `kOk`, `kNotFound`, `kCorruption`, `kIOError`, `kInvalidArgument`.
  - **Key detail:** `[[nodiscard]]` ensures callers never ignore errors.
- **`include/minilsm/options.h`**
  - **What it does:** Defines `Options` (`memtable_size_bytes = 4MB`, `block_size_bytes = 4KB`, `bloom_bits_per_key = 10`, `l0_compaction_trigger = 4`, `target_sstable_size = 2MB`, `sync_writes = false`, `create_if_missing = true`) and limits (`kMaxKeySize = 64KB`, `kMaxValueSize = 16MB`).
- **`include/minilsm/db.h`**
  - **What it does:** Public `DB` class using PIMPL (`std::unique_ptr<DBImpl> impl_`) to hide internal headers (`skiplist.h`, `wal.h`, `sstable.h`, `version.h`) from users.

---

### 2.2 Utilities (`src/util/`)
- **`src/util/types.h`**
  - **What it does:** Defines `enum class ValueType : uint8_t { kValue = 1, kDeletion = 2 }` shared across WAL, MemTable, and SSTables.
- **`src/util/comparator.h`**
  - **What it does:** `CompareKeys(std::string_view a, std::string_view b)` using `std::memcmp`.
  - **Why:** Keys are arbitrary binary bytes (can contain `\0`), so `strcmp` is forbidden. Guards `if (min_len > 0)` before `std::memcmp` to avoid UBSan `nonnull-attribute` UB on empty `string_view`s.
- **`src/util/coding.h` & `src/util/coding.cc`**
  - **What it does:** Little-endian `EncodeFixed32/64`, `DecodeFixed32/64`, and 7-bit `PutVarint32/64`, `GetVarint32/64`.
  - **Key code:** `GetVarint32Ptr` / `GetVarint64Ptr` reject:
    1. Truncated input (`p >= limit`).
    2. Over-long encodings (`> 5` bytes for 32-bit, `> 10` bytes for 64-bit).
    3. Overflow bits on the final byte (`b & 0x70` for 32-bit, `b & 0x7E` for 64-bit).
    4. Non-minimal encodings (trailing `0x00` byte on multi-byte varints).
- **`src/util/crc32c.h` & `src/util/crc32c.cc`**
  - **What it does:** Compile-time (`constexpr`) 256-entry Castagnoli (`0x82F63B78`) CRC32C table, `Value()`, `Extend()`, and `Mask()`/`Unmask()`.
  - **Why CRC32C?** Better Hamming distance for 4 KB–8 KB blocks than IEEE CRC32, and hardware-accelerated (`CRC32` instruction) on modern x86/ARM. On-disk records store unmasked `crc32c::Value` per the spec.
- **`src/util/hash.h` & `src/util/hash.cc`**
  - **What it does:** `Hash64` (MurmurHash64A) with seed support.
  - **Key detail:** Uses `std::memcpy` for 8-byte chunks instead of pointer casts, avoiding strict-aliasing and unaligned-access UB under UBSan.
- **`src/util/arena.h` & `src/util/arena.cc`**
  - **What it does:** Bump allocator acquiring 4 KB blocks (`std::vector<std::unique_ptr<char[]>>`).
  - **Why:** SkipLists allocate many small nodes; `malloc` adds 16B metadata per node and requires traversing all nodes to `free()`. `Arena` allocates via a pointer bump and frees everything in one shot when the `MemTable` is destroyed.
  - **Key detail:** Allocations `> 1024` bytes (`kBlockSize / 4`) get a dedicated block so they don't waste space in the current 4 KB block. `memory_usage_` is `std::atomic<size_t>` (`relaxed`).
- **`src/util/posix_file.h` & `src/util/posix_file.cc`**
  - **What it does:** RAII wrappers `WritableFile`, `SequentialFile`, `RandomAccessFile` (`pread`), `FileLock` (`flock(LOCK_EX | LOCK_NB)`), plus `env::` helpers (`SyncDirectory`, `RenameFile`, `TruncateFile`, `ListDir`, filename formatters/parsers).
  - **Key detail:** Loops on `EINTR` for `open`/`read`/`pread`/`write`/`fsync`/`truncate`/`flock`, and loops on short `write()`s. Does **not** retry `close()` on `EINTR` (Linux releases the fd regardless).

---

### 2.3 MemTable & SkipList (`src/memtable/`)
- **`src/memtable/skiplist.h`**
  - **What it does:** Ordered map (`kMaxHeight = 12`, `kBranching = 4`) backed by `Arena`.
  - **Why SkipList over `std::map` or `std::unordered_map`?**
    - Hash tables don't support sorted iteration/range scans (`Seek`) or sorted SSTable flushes.
    - Red-black trees (`std::map`) do rotations that mutate multiple pointers, making lock-free concurrent reads very hard. SkipLists link nodes **bottom-up** (`level 0` to `height - 1`) with `memory_order_release`, allowing lock-free concurrent readers (`memory_order_acquire`) with a single writer.
  - **Key code:**
    - Avoids C-style `next_[1]` struct hack (which triggers UBSan `-fsanitize=bounds`) by placement-newing a `std::atomic<Node*>*` array adjacent to `Node` in the `Arena`.
    - **One node per key:** Overwriting an existing key allocates a new immutable `ValueEntry` in the `Arena` and atomically swaps `node->entry` (`release`/`acquire`), keeping `NodeCount()` at 1 per key and avoiding data races with concurrent readers.
- **`src/memtable/memtable.h` & `src/memtable/memtable.cc`**
  - **What it does:** Wraps `Arena` + `SkipList` (with `arena_` declared before `table_` so `arena_` outlives `table_`).
  - **Key detail:** `Get()` returns 3 states (`kFound`, `kDeleted`, `kNotFound`) so tombstones stop the read path instead of falling through to older SSTables. Tracks `data_bytes_` (`key.size() + value.size() + 32` for `Put`, `key.size() + 32` for `Delete`) for `ApproximateDataSize()`, preventing premature flushes when `memtable_size_bytes` is small (e.g., 4 KB in tests).

---

### 2.4 Write-Ahead Log (`src/wal/`)
- **`src/wal/wal.h` & `src/wal/wal.cc`**
  - **What it does:** `WalWriter` and `WalReader::Replay`.
  - **Format:** `[crc32c u32][length u32][type u8][key_len varint32][key]([val_len varint32][value])`. `crc32c` covers `[length u32][payload]`.
  - **Key detail (Torn-Tail vs. Corruption):**
    - On `is_last_wal == true`, a short header (`< 8B`), short payload, bad CRC at the **exact tail** (`record_end == file_size`), oversized length header at the exact tail (`offset + 8 == file_size`), or a purely zero-filled power-loss tail (`payload_len == 0` with all `0x00` bytes to EOF) is treated as a torn write → `env::TruncateFile(path, offset)` and return `OK`.
    - Any bad record or zero-filled header in the middle of a WAL (followed by more bytes/records) or in a non-last WAL returns `Status::Corruption`.

---

### 2.5 SSTable & Bloom Filter (`src/sstable/` & `tools/dump_sst.cc`)
- **`src/sstable/bloom.h` & `src/sstable/bloom.cc`**
  - **What it does:** Space-efficient probabilistic set membership filter (`k = round(bits_per_key * 0.69)` = 7 at 10 bits/key).
  - **Key detail:** Uses Kirsch-Mitzenmacher double hashing (`h1 + i * h2` from a single `Hash64` call) to get `< 2%` false-positive rate with zero false negatives.
- **`src/sstable/sstable.h` & `src/sstable/sstable.cc`**
  - **Format:** `[data block + crc32c]... [bloom block + crc32c] [index block + crc32c] [footer 48B]`.
  - **Key detail:**
    - `SSTableReader::Open` reads the 48-byte footer, validates `magic` (`0x4D494E494C534D31ULL`), uses overflow-safe `CheckBlockBounds` (`off <= limit && size <= limit - off && 4 <= limit - off - size`), and loads + CRC-verifies the Bloom filter and Index block into memory.
    - `SSTableReader::Get` checks `[min_key, max_key]` → `bloom_.MayContain(key)` → binary search `index_` → `pread()` single data block → verify CRC32C → binary search entries.
    - `SSTableReader::Iterator` provides a two-level iterator (index → data block) with `Status` error propagation.
- **`tools/dump_sst.cc`**
  - **What it does:** CLI inspection tool printing SSTable metadata and optionally dumping all `[PUT]`/`[DEL]` entries.

---

### 2.6 Version, MANIFEST & DB (`src/db/`)
- **`src/db/version.h` & `src/db/version.cc`**
  - **What it does:** Immutable snapshot of live `l0_files` (sorted descending by `file_number`, newest-to-oldest) and `l1_files` (sorted ascending by `min_key`, non-overlapping).
- **`src/db/manifest.h` & `src/db/manifest.cc`**
  - **What it does:** Persists `next_file_number`, `current_wal_number`, and all live SSTable metadata with trailing `crc32c`.
  - **Crash-safety:** `Manifest::Write` writes `MANIFEST.tmp` → `fsync` → `close` → `rename("MANIFEST.tmp", "MANIFEST")` → `fsync(dir)`.
  - **Hardening:** `Manifest::Read` caps `num_files <= remaining / 19` before `reserve()` (preventing `bad_alloc` on corrupt counts) and rejects `level` outside `{0, 1}`.
- **`src/db/db_impl.h` & `src/db/db_impl.cc`**
  - **Recovery (`Recover`):**
    1. `flock(LOCK)`
    2. Delete stale `MANIFEST.tmp`
    3. Read `MANIFEST` (or initialize fresh DB if `create_if_missing=true`)
    4. Open & verify all referenced SSTables
    5. Delete orphan `.sst` files not in `MANIFEST` and stale `.wal` files (`num < current_wal_number`)
    6. Replay WALs `>= current_wal_number` in ascending order
    7. Flush non-empty replayed `MemTable` to L0, update `MANIFEST`, delete replayed WALs, open fresh WAL
  - **Flush Ordering (`FlushMemTable`):** Write SSTable → `fsync` → install `Version` & atomically update `MANIFEST` (`PersistManifest` reads `next_file_number_` under `mu_`) → delete old WAL.

---

## 3. High-Yield Interview Q&A

1. **Why two mutexes (`write_mutex_` and `mu_`)?**
   - `write_mutex_` serializes writers and WAL `write()`/`fsync()` I/O. `mu_` only protects in-memory metadata (`mem_`, `imm_`, `version_`, `fatal_status_`) and is **never** held during disk I/O, so concurrent `Get()` readers never block on `fsync()`.
2. **What happens if the process crashes (`SIGKILL`) at any point during a flush?**
   - Before `MANIFEST` is updated: the new `.sst` is an orphan (deleted on next `Open`), and the old WAL is still intact and replayed.
   - After `MANIFEST` is updated but before old WAL is deleted: `MANIFEST` already points to the new `.sst` and has `current_wal_number > old_wal_num`, so the old WAL is ignored during replay.
3. **Why does `Open()` use `flock(LOCK_EX | LOCK_NB)`?**
   - Ensures only one process opens a DB directory at a time; otherwise two processes would overwrite each other's `MANIFEST` and reuse file numbers.
4. **How do you prevent corrupt files from crashing the engine?**
   - Every on-disk structure (WAL records, SSTable blocks, SSTable footer, MANIFEST) is protected by CRC32C, magic numbers, strict varint bounds/overflow checks, and overflow-safe offset/size checks (`CheckBlockBounds`).

---

## 4. Milestone 6: `MergingIterator` & `DB::NewIterator()`

### 4.1 Files Added / Updated
- **`include/minilsm/iterator.h`:** Public `Iterator` interface (`Valid`, `SeekToFirst`, `Seek`, `Next`, `key`, `value`, `status`).
- **`src/db/merging_iterator.h` & `src/db/merging_iterator.cc`:**
  - Holds `shared_ptr<MemTable>` (`mem_`, `imm_`) and `shared_ptr<const Version>` (`version_`) so no memory or SSTable file is freed while an iterator is active.
  - Uses `std::priority_queue` over `Source`s (each tagged with `rank`, where smaller `rank` = newer source).
  - On equal keys, the smallest `rank` wins, all older duplicates are popped and advanced, and tombstones (`ValueType::kDeletion`) are skipped.
- **`tests/model_test.cc`:** 3,000-step randomized `Put`/`Delete`/`Get`/`Seek`/`Scan`/`Reopen` test against `std::map` with small `memtable_size_bytes` (2 KB) and binary keys containing `\0`.

### 4.2 Interview Q&A (Milestone 6)
- **How does `MergingIterator` handle `Delete` followed by `Put` (or `Put` followed by `Delete`) across SSTables?**
  - Because `HeapComparator` breaks key ties by `rank` (newest source first), the newest version is always popped first. If it is a tombstone, `AdvanceToNextLive()` still skips all older duplicates for that key and then loops to the next distinct key, hiding the deleted key completely.

---

## 5. Milestone 7: Background Flush, Write Stalls & L0→L1 Compaction

### 5.1 What Was Built
- **`DBImpl::BackgroundLoop` (`src/db/db_impl.cc`):** Single background thread woken by `bg_cv_`, prioritizing `FlushMemTable` over `CompactL0ToL1`, joined cleanly in `~DBImpl()`.
- **Write Stalls & WAL-Rotation Ordering (`DBImpl::WriteRecord`):** Writers wait on `stall_cv_` when L0 reaches 8 files or when `imm_` is still flushing, checking `shutting_down_` explicitly after waking. During WAL rotation, `WriteRecord` closes the old WAL, creates the new WAL, and calls `SyncDirectory()` while `mu_` is unlocked (under `write_mutex_`) **before** publishing `imm_`, `mem_`, and `current_wal_number_` under `mu_`, preventing `bg_thread_` from flushing and unlinking the old WAL prematurely. Exact WAL byte deltas (`wal_->BytesWritten() - wal_bytes_before`) are recorded for `bytes_written_`.
- **`DBImpl::CompactL0ToL1`:** Computes `[min_key, max_key]` across all L0 files, selects overlapping L1 files, merges via min-heap (newest wins), drops tombstones, splits outputs at `target_sstable_size`, atomically updates `MANIFEST`, and deletes obsolete input SSTables.
- **`tests/concurrency_test.cc`:** 4 concurrent reader threads (`Get` + `NewIterator` scans) + 1 writer thread under active flush/compaction.

### 5.2 Interview Q&A (Milestone 7)
- **Why must `CompactL0ToL1` never advance `MANIFEST.current_wal_number`?**
  - If `WriteRecord` freezes `mem_` into `imm_` and opens a new WAL while `CompactL0ToL1` is running, writing `current_wal_number_` to `MANIFEST` during compaction would cause recovery to skip the still-unflushed `imm_` WAL on a crash. Tracking `manifest_wal_number_` separately ensures `MANIFEST` only advances `current_wal_number` when `FlushMemTable` finishes.
- **Why is it safe to `unlink()` obsolete SSTables while readers are still using them?**
  - Readers hold `shared_ptr<const Version>` → `shared_ptr<SSTableReader>` → open `RandomAccessFile` fd. On POSIX, `unlink()` removes the directory entry, while the kernel keeps the inode alive until the last open fd is closed.

---

## 6. Milestone 8 & 9: Benchmarks, 500-Iteration Crash Tests & Documentation

- **`tools/db_bench.cc`:** Benchmarks `fillseq`, `readseq`, `readrandom`, `readmissing`, `fillrandom`, `overwrite`, and `deleterandom`, reporting ops/s, p50/p99 latency, write amplification, and `blk_reads/get`. Inserts even key IDs (`i * 2`) and probes odd IDs (`rng() % num * 2 + 1`) in `readmissing` so missing lookups fall inside `[min_key, max_key]` and genuinely exercise Bloom filters (`0.005 blk_reads/get` at 1,721,607 ops/s with `--bloom_bits=10` vs `0.565 blk_reads/get` at 104,182 ops/s with `--bloom_bits=0`).
- **`tests/crash_test.cc`:** 500 `fork()` + `SIGKILL` iterations with `sync_writes=true`, plus fault-injection tests for crashes after SSTable write / mid-compaction before `MANIFEST` update.
- **`README.md` & `docs/BENCHMARKS.md`:** Complete project documentation, architecture diagram, durability table, and Release benchmark results.

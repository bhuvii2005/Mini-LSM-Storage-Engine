# minilsm Design Document

## 1. Overview
`minilsm` is an embedded key-value storage engine in C++17 based on the Log-Structured Merge-tree (LSM-tree) architecture. It is designed for simplicity, correctness, high write throughput, and crash safety on POSIX/Linux systems.

## 2. Invariants & Architecture

### 2.1 Write Path
- `Put` / `Delete` writes an operation record to the current Write-Ahead Log (WAL).
- Upon successful WAL write (and optional `fsync`), the entry is inserted into the active in-memory `MemTable` (a skip list).
- When the active `MemTable` reaches `memtable_size_bytes` (default 4MB), it is frozen into an immutable `MemTable`, a fresh `MemTable` and a new WAL are opened, and a background thread flushes the immutable `MemTable` to a Level 0 (L0) SSTable.
- Writers stall if an immutable `MemTable` is still flushing when the next one fills up, or if L0 files reach 8 files.

### 2.2 Read Path
Reads search newest to oldest state:
1. Active `MemTable`
2. Immutable `MemTable`
3. L0 SSTables (newest to oldest file number; check key range, then Bloom filter, then index)
4. L1 SSTables (at most one file via binary search of sorted non-overlapping key ranges)
The first key match wins. If a tombstone is found, `Status::NotFound` is returned immediately.

### 2.3 Compaction
- Triggered when L0 has $\ge$ `l0_compaction_trigger` (default 4) files.
- Merges all L0 files plus all overlapping L1 files into newly split L1 files (target size 2MB).
- Newest key-value pairs win; tombstones are purged during compaction into L1.

---

## 3. Milestone 1 Design Decisions

Where the specification left implementation details open, we made the simplest and most robust choices:

### 3.1 Status & Error Handling
- Marked `[[nodiscard]]` on the class definition to ensure callers never drop errors silently.
- Encapsulates `Code` enum (`kOk`, `kNotFound`, `kCorruption`, `kIOError`, `kInvalidArgument`) and an informative `std::string` message.
- Zero exceptions across the public API; all failures are returned explicitly.

### 3.2 Integer Coding (Fixed & Varint)
- **Endianness:** Little-endian encoding across all fixed32 and fixed64 values (`buffer[0] = v & 0xFF`, etc.). This matches x86-64 native architecture and simplifies zero-copy block parsing.
- **Varint Encoding:** Standard 7-bit variable length encoding. The most significant bit (MSB 0x80) indicates continuation.
- **Strict Decoding Invariants:**
  - **Truncation:** If input ends before continuation bit is 0, decoders return `nullptr` / `false`.
  - **Over-long encodings:** Varint32 is strictly capped at 5 bytes; Varint64 is strictly capped at 10 bytes. Any 5th byte (32-bit) or 10th byte (64-bit) with the continuation bit set is rejected.
  - **Overflow bits:** In Varint32, the 5th byte can only contribute 4 bits ($4 \times 7 = 28$, $32 - 28 = 4$). Bits 4..6 are verified to be zero (`b & 0x70 == 0`). In Varint64, the 10th byte can only contribute 1 bit ($9 \times 7 = 63$, $64 - 63 = 1$). Bits 1..6 are verified to be zero (`b & 0x7E == 0`).
  - **Non-minimal encodings:** For multi-byte encodings, a trailing byte of `0x00` represents redundant padding (e.g., `0x80 0x00` for 0) and is strictly rejected.

### 3.3 CRC32C Checksums
- **Polynomial:** Standard Castagnoli polynomial `0x1EDC6F41` (reflected: `0x82F63B78`).
- **Implementation:** Precomputed 256-entry table generated at compile time (`constexpr std::array<uint32_t, 256>`).
- **Incremental extension:** `Extend(crc, data, len)` supports incremental streaming verification without reallocating buffers.
- **Checksum Masking:** `Mask(crc)` and `Unmask(crc)` utilities are provided, but on-disk records (WAL, SSTable blocks, MANIFEST) store unmasked `crc32c::Value` directly per the specification.

### 3.4 64-bit Hash
- Implemented MurmurHash64A with seed support.
- Reads 8-byte blocks via `memcpy` to strictly avoid undefined behavior from unaligned pointer dereferencing on non-x86 platforms and to pass UndefinedBehaviorSanitizer clean.
- Provides uniform bit distribution and avalanche characteristics required for Bloom filter double hashing ($h_1 + i \times h_2$).

### 3.5 Arena Memory Allocator
- **Block size:** 4096 bytes (4 KB), matching page boundaries.
- **Bump Allocation:** Fast sequential pointer bump without lock contention or malloc overhead for `MemTable` skip list nodes.
- **Large Allocation Strategy:** Requests larger than `kBlockSize / 4` (1024 bytes) bypass the active block bump pointer and receive a dedicated `std::unique_ptr<char[]>` block. This prevents large values from fragmenting or leaving wasted gaps in 4 KB blocks.
- **Alignment:** `AllocateAligned(bytes, alignment)` pads `alloc_ptr_` to satisfy arbitrary power-of-2 alignments (e.g., 8-byte or 16-byte pointers). When a new block is needed, `AllocateFallback(bytes, alignment)` passes `alignment` directly to `AllocateNewBlock(kBlockSize, alignment)` so over-aligned requests (`> alignof(std::max_align_t)`) start aligned with `padding == 0` and never underflow `alloc_bytes_remaining_`.
- **Zero-byte Allocations:** Handled safely by returning a pointer to a static 16-byte aligned dummy buffer without allocating memory or bumping pointers.
- **Memory Safety:** RAII ownership of all blocks via `std::vector<std::unique_ptr<char[]>>`. Destructor reclaims all allocated memory deterministically with 0 leaks under AddressSanitizer.

---

## 4. Milestone 2 Design Decisions (SkipList & MemTable)

### 4.1 Bytewise Key Comparator (`CompareKeys`)
- Keys and values are arbitrary binary byte sequences (`std::string_view`), never C strings.
- `CompareKeys` uses `std::memcmp` over `min(a.size(), b.size())` and breaks ties by length.
- Guarded with `if (min_len > 0)` before calling `std::memcmp` so empty `string_view` instances with `data() == nullptr` never trigger UBSan `nonnull-attribute` errors.

### 4.2 SkipList Parameters & Layout
- **Constants:** `kMaxHeight = 12`, `kBranching = 4` (probability $1/4$ per height promotion, supporting $> 4^{11} \approx 4.19\text{M}$ entries efficiently).
- **PRNG:** Deterministic 64-bit xorshift64* PRNG (`0xdeadbeefcafebabeULL`) rather than `std::rand()`, ensuring reproducible skip list structures across runs without global state.
- **Zero-UB Node Allocation:** Instead of the C-style `next_[1]` flexible-array idiom (which triggers `-fsanitize=bounds` in UBSan), `Node` holds a `std::atomic<Node*>* next` pointer to an adjacent `Arena`-allocated array whose elements are initialized via placement `new`.

### 4.3 One-Node-Per-Key Overwrites & Lock-Free Reads
- Each key occupies a single `Node` in the skip list.
- Overwriting an existing key (whether `Put` or `Delete` tombstone) allocates an immutable `ValueEntry{ValueType, size, data}` in the `Arena` and swaps `node->entry` via `std::atomic::store(..., std::memory_order_release)`.
- Structural links (`next[level]`) are initialized before publication, linked bottom-up (`level 0` to `height - 1`) with `memory_order_release`, and `max_height_` is raised last.
- Concurrent readers read `GetMaxHeight()`, `Next(level)`, and `node->entry` with `memory_order_acquire`, providing lock-free single-writer, multi-reader concurrency without data races.

### 4.4 MemTable Three-State Lookup
- `MemTable::Get` returns `LookupResult::{kFound, kDeleted, kNotFound}`:
  - `kFound`: key present with `ValueType::kValue`; `*value` is populated.
  - `kDeleted`: key present with `ValueType::kDeletion` tombstone; caller must stop searching older SSTables and report `Status::NotFound`.
  - `kNotFound`: key absent from this MemTable; caller continues searching older layers.

---

## 5. Milestone 3 Design Decisions (POSIX Files, WAL & Basic DB)

### 5.1 POSIX File Wrappers & `EINTR` Handling
- All file descriptors are owned by RAII wrappers (`WritableFile`, `SequentialFile`, `RandomAccessFile`, `FileLock`).
- `open`, `read`, `pread`, `write`, `fsync`, `truncate`, and `flock` loop on `EINTR`.
- `WritableFile::Append` loops until all bytes are written, handling POSIX short writes.
- `WritableFile::Close` does not retry on `EINTR` (on Linux, `close()` always releases the descriptor).
- `DB::Open` acquires an exclusive non-blocking `flock(LOCK_EX | LOCK_NB)` on `LOCK`. If `create_if_missing == false` and the directory does not exist, `DB::Open` returns `Status::InvalidArgument`.

### 5.2 WAL Record Format & Checksums
- Record layout: `[crc32c u32][length u32][type u8][key_len varint32][key]([val_len varint32][value])`.
- `length` is the byte length of the payload after `[length u32]`.
- `crc32c` is unmasked `crc32c::Value` covering `[length u32][payload]`.
- `WalWriter::Append` serializes the entire record into one contiguous buffer before calling `write()`, minimizing partial writes.
- `WalWriter::Close` always calls `fsync()` before closing (even when `sync_writes = false`).
- Any `write()` or `fsync()` failure sets `fatal_status_` on `DBImpl`, rejecting all subsequent writes on that DB handle.

### 5.3 WAL Recovery & Torn-Tail Handling
- On `DB::Open`, existing `NNNNNN.wal` files are replayed in ascending numerical order.
- Only the last WAL file is passed `is_last_wal = true`.
- A short header (`< 8` bytes), short payload, bad-CRC record at the exact tail (`record_end == file_size`), oversized length header at the exact tail (`offset + 8 == file_size`), or a purely zero-filled power-loss tail (`payload_len == 0` with all `0x00` bytes to EOF) on the last WAL is treated as a torn write: the file is truncated to `offset` and recovery continues.
- Any bad record or zero-filled header in the middle of a WAL (followed by more bytes/records) or in a non-last WAL returns `Status::Corruption`.

### 5.4 Writer/Metadata Lock Separation
- `write_mutex_` serializes writers (`Put`/`Delete`) and WAL disk I/O.
- `mu_` protects in-memory metadata (`mem_`, `fatal_status_`) and is never held during disk I/O; readers grab `shared_ptr<MemTable>` under `mu_` and read lock-free.

---

## 6. Milestone 4 Design Decisions (SSTable & Bloom Filter)

### 6.1 SSTable Layout & Footer
- Layout: `[data block + crc32c]... [bloom block + crc32c] [index block + crc32c] [footer 48 bytes]`.
- Footer (48 bytes): `bloom_offset (u64)`, `bloom_size (u64)`, `index_offset (u64)`, `index_size (u64)`, `entry_count (u64)`, `magic (u64 = 0x4D494E494C534D31ULL)`.
- `min_key` and `max_key` are stored at the start of the index block (length-prefixed varint32 + raw bytes), keeping the footer fixed at 48 bytes while supporting arbitrary-length binary keys.
- Every block (data, bloom, index) is followed by a 4-byte unmasked `crc32c::Value` verified on every read.

### 6.2 Bloom Filter
- Uses `k = round(bits_per_key * 0.69)` clamped to `[1, 30]` (`k = 7` for 10 bits/key).
- Double hashing via `Hash64(key)`: `h1 = lower 32 bits`, `h2 = (upper 32 bits) | 1`, probe `i` at `(h1 + i * h2) % nbits`.
- Minimum filter size is 64 bits (8 bytes).

---

## 7. Milestone 5 Design Decisions (Version, MANIFEST & Recovery)

### 7.1 Version & File Ordering
- `Version` is an immutable snapshot of `l0_files` and `l1_files`.
- `l0_files` are sorted newest-to-oldest (descending `file_number`); `l1_files` are sorted ascending by `min_key`.
- Readers acquire `shared_ptr<const Version>` + `shared_ptr<MemTable>` (`mem_`, `imm_`) under `mu_`, then release `mu_` before any `pread()` I/O.

### 7.2 MANIFEST Format & Atomic Update
- Binary layout: `[magic u64][next_file_number u64][current_wal_number u64][num_files u32]` + per-file `[level u8][file_number u64][file_size u64][min_key_len varint32][min_key][max_key_len varint32][max_key]` + trailing `[crc32c u32]`.
- Atomic update protocol: write `MANIFEST.tmp` -> `fsync` -> `close` -> `rename("MANIFEST.tmp", "MANIFEST")` -> `fsync(db_dir)`.

### 7.3 Recovery Steps (1–7)
- On `DB::Open`: `flock(LOCK)` -> delete stale `MANIFEST.tmp` -> read `MANIFEST` (or initialize fresh DB if missing and `create_if_missing=true`) -> open & verify all referenced SSTables -> delete orphan `.sst` files and stale `.wal` files (`num < current_wal_number`) -> replay WALs `>= current_wal_number` -> flush non-empty replayed `MemTable` to L0 and update `MANIFEST` -> open fresh WAL.

---

## 8. Milestone 6 Design Decisions (MergingIterator & `NewIterator`)

### 8.1 Min-Heap Merging & Rank Tie-Breaking
- `MergingIterator` (`src/db/merging_iterator.h`, `.cc`) wraps `MemTable::Iterator` (active `mem_`, immutable `imm_`) and `SSTableReader::Iterator` (L0 newest-to-oldest, then L1) in a `std::variant`.
- Each source is assigned a monotonically increasing `rank` (0 = active MemTable, 1 = imm, 2+ = L0 newest-to-oldest, then L1).
- `std::priority_queue` orders by `(key, rank)` ascending (smallest key first; on equal keys, smallest `rank` = newest source wins).
- `AdvanceToNextLive()` pops the winning source, skips all older duplicates with the same key, and loops if the winning entry is a `ValueType::kDeletion` tombstone.
- `MergingIterator` holds `shared_ptr`s to `mem_`, `imm_`, and `version_` so no underlying data can be freed while the iterator is open.

---

## 9. Milestone 7 Design Decisions (Background Thread, Stalls & L0→L1 Compaction)

### 9.1 Background Thread & Priority
- A single `bg_thread_` (`BackgroundLoop`) handles both `imm_` flushes and L0→L1 compactions.
- **Priority:** `imm_` flush always takes priority over compaction.
- **Write Stalls & Safe WAL Rotation (`WriteRecord`):** Writers wait on `stall_cv_` if `version_->L0Files().size() >= 8`, or if `mem_` is full while `imm_ != nullptr`, and explicitly return `Status::IOError("DB is shutting down")` if `shutting_down_` becomes true. When rotating the WAL, `WriteRecord` allocates `new_wal_num` under `mu_`, **unlocks `mu_`** (still holding `write_mutex_`) to close/fsync the old WAL, open the new WAL, and `SyncDirectory()`, and only then re-acquires `mu_` to atomically swap `wal_`, `imm_`, `mem_`, and `current_wal_number_` before notifying `bg_cv_`. On any I/O failure, `fatal_status_` is latched under `mu_` and both condition variables are notified without publishing a half-rotated state.

### 9.2 `manifest_wal_number_` Separation
- `current_wal_number_` tracks the active WAL being written by `WriteRecord`.
- `manifest_wal_number_` tracks the oldest WAL not yet flushed to an SSTable, and is **only** updated by `FlushMemTable()` and `Recover()`.
- This guarantees `CompactL0ToL1()` never advances `MANIFEST.current_wal_number` past an unflushed `imm_` if a flush and compaction interleave before shutdown/crash.

### 9.3 L0→L1 Compaction & Tombstone Dropping
- Triggered when `L0Files().size() >= l0_compaction_trigger`.
- Merges all L0 files plus all overlapping L1 files using a min-heap (newest rank wins), drops `ValueType::kDeletion` tombstones (since L1 is the bottom level), splits outputs at `target_sstable_size`, fsyncs all outputs, atomically updates `MANIFEST`, swaps `version_`, and unlinks obsolete input SSTables.

---

## 10. Milestone 8 & 9 Design Decisions (`db_bench` & Stats)
- `DB::GetStats(uint64_t* bytes_written, uint64_t* block_reads)` exposes `relaxed` atomic counters for `tools/db_bench.cc` to report write amplification and Bloom filter effectiveness without locking.
- `WriteRecord` tracks exact WAL bytes written (`wal_->BytesWritten() - wal_bytes_before`) rather than worst-case 5-byte varint estimates.
- `tools/db_bench.cc` inserts even key IDs (`i * 2`) and probes odd key IDs (`rng() % num * 2 + 1`) in `readmissing` so missing lookups fall strictly inside `[min_key, max_key]` and exercise the Bloom filter (`--bloom_bits=N`, with `0` disabling Bloom filtering for A/B comparison).

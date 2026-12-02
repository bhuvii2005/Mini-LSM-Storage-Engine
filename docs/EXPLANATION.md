# minilsm Architecture, Implementation, and Deep-Dive Walkthrough

This document provides a comprehensive technical walkthrough of `minilsm`, a C++17 Log-Structured Merge-tree (LSM-tree) key-value storage engine. It explains the system architecture, file formats, algorithm designs, code implementation details, engineering trade-offs, and rationale behind design decisions.

---

## 1. High-Level Architecture & LSM Fundamentals

### 1.1 Why an LSM-Tree? (LSM vs. B-Tree)
In conventional relational databases and B-Tree storage engines (e.g., SQLite, PostgreSQL heap with B-Tree indices), updates and inserts require in-place modifications to pages on disk:
- **B-Trees:** Random disk I/O. Inserting a key requires locating a target leaf page, modifying it in memory, and eventually flushing that 4 KB or 8 KB page to disk. If random keys are inserted, writing a small 100-byte record forces a full page write (high write amplification and heavy random I/O).
- **LSM-Trees:** Sequential disk I/O. All updates and deletes are appended sequentially to an append-only Write-Ahead Log (WAL) and stored in an in-memory sorted structure (`MemTable`). Once the `MemTable` fills up, it is sequentially flushed to an immutable Sorted String Table (`SSTable`). Disk writes are purely sequential, maximizing drive throughput (saturating disk write bandwidth).

### 1.2 The Write Path
1. **WAL Append:** The operation (`Put` or `Delete`) is serialized into a binary record and written to the active WAL file. If `sync_writes = true`, `fsync()` is called to guarantee on-disk durability.
2. **MemTable Insertion:** The entry is inserted into the active `MemTable` (a concurrent-safe, arena-backed skip list). Overwrites replace the value in place; deletes insert a tombstone marker.
3. **MemTable Freeze & Flush:** When the active `MemTable` reaches `memtable_size_bytes` (4MB default), it is frozen as an *immutable MemTable*, a new active `MemTable` and new WAL are opened, and the background thread writes the immutable table sequentially to a Level 0 (`L0`) SSTable on disk.
4. **Write Stalls:** If writers produce data faster than the background thread can flush, the engine stalls writes to keep memory consumption bounded.

### 1.3 The Read Path
Because LSM-trees avoid in-place updates, multiple versions of a key may exist across different layers. Reads proceed from **newest to oldest** state, returning on the first hit:
1. **Active MemTable:** In-memory skip list lookup.
2. **Immutable MemTable:** In-memory skip list lookup for tables pending flush.
3. **L0 SSTables (Newest to Oldest):** L0 files have overlapping key ranges. For each file, min/max keys are checked, then the Bloom filter is queried. Only if the Bloom filter indicates a potential match is the SSTable index traversed and data block read.
4. **L1 SSTables:** L1 files are non-overlapping and sorted. Binary search locates at most one candidate file.
5. **Result:** The first match encountered is returned. If the record is a tombstone, the engine returns `Status::NotFound`.

### 1.4 Trade-off Space: The RUM Conjecture
The RUM conjecture states that storage engines balance three overheads:
- **Read Amplification (RA):** Reading a key may check multiple SSTable blocks if not found or if filters hit false positives.
- **Write Amplification (WA):** Writing data incurs writes to WAL, L0 SSTables, and subsequent compaction into L1.
- **Space Amplification (SA):** Outdated versions and tombstones consume disk space until compacted away.

`minilsm` chooses simple leveled compaction: L0 files contain recent bursts, and L1 maintains a clean, non-overlapping sorted run.

---

## 2. Milestone 1: Core Foundation & Utilities Deep Dive

Milestone 1 establishes the rock-solid utility foundation: error handling, binary integer encoding, cryptographic-grade checksums, hashing, and bump memory allocation.

---

### 2.1 Error Handling: `Status`
- **Location:** `include/minilsm/status.h`, `src/util/status.cc`

#### Design Decisions
- **`[[nodiscard]]` Attribute:** In systems programming, silently ignoring an error (such as an I/O failure or corruption) leads to cascading data loss. Tagging `class [[nodiscard]] Status` forces the compiler to produce an error if a returned `Status` is discarded.
- **No C++ Exceptions:** Exceptions introduce hidden control flow paths, non-deterministic performance penalties, and complicate crash-safe code where every failure state must be explicitly audited.
- **Value Semantics:** `Status` is lightweight (a single enum code and a `std::string` message). Passing it by value has negligible overhead for successful calls (`Status::OK()` has an empty string).

#### Supported Codes
1. `kOk`: Operation succeeded.
2. `kNotFound`: Key was absent or resolved to a tombstone.
3. `kCorruption`: Checksum mismatch, invalid magic number, or malformed data format.
4. `kIOError`: POSIX syscall failure (`read`, `write`, `fsync`, `open`).
5. `kInvalidArgument`: Input validation failure (e.g., empty key, key > 64 KB, value > 16 MB).

---

### 2.2 Binary Integer Encoding: `coding.h` / `coding.cc`
- **Location:** `src/util/coding.h`, `src/util/coding.cc`

#### Fixed-Width Encoding (Little-Endian)
- `EncodeFixed32`, `EncodeFixed64`, `DecodeFixed32`, `DecodeFixed64`
- **Why Little-Endian?**
  Little-endian is the native byte order of x86-64 and ARM64 architectures. Encoding `buffer[0] = v & 0xFF`, `buffer[1] = (v >> 8) & 0xFF` provides deterministic, endian-neutral serialization across machines while keeping decoding cost minimal.

#### Variable-Length Encoding (Varint)
Small integers (e.g., lengths of short keys and values) frequently occur in storage engines. A 64-bit integer takes 8 bytes even for the value `10`. Varints compress small integers by using only 7 bits per byte for payload data, while bit 7 (MSB, `0x80`) acts as a continuation flag:
- `0` to `127` $\rightarrow$ 1 byte
- `128` to `16,383` $\rightarrow$ 2 bytes
- `16,384` to `2,097,151` $\rightarrow$ 3 bytes

#### Security & Robustness: Rejecting Malformed & Malicious Varints
Many naive varint decoders suffer from vulnerabilities (infinite loops, buffer overreads, and integer overflow). `minilsm` enforces strict validation rules:
1. **Truncation Protection:** If `p >= limit` before finding a terminating byte, the decoder immediately returns `nullptr` / `false`.
2. **Over-Long Encoding Rejection:**
   - A 32-bit integer cannot exceed 5 bytes ($5 \times 7 = 35$ bits). If the 5th byte has bit 7 set, it is rejected.
   - A 64-bit integer cannot exceed 10 bytes ($10 \times 7 = 70$ bits). If the 10th byte has bit 7 set, it is rejected.
3. **Overflow Bit Checks:**
   - In Varint32, bytes 0..3 provide $4 \times 7 = 28$ bits. The 5th byte can only provide at most $32 - 28 = 4$ bits. If any of bits 4, 5, or 6 are set (`b & 0x70 != 0`), the value would overflow `uint32_t`. It is strictly rejected.
   - In Varint64, bytes 0..8 provide $9 \times 7 = 63$ bits. The 10th byte can only provide at most $64 - 63 = 1$ bit. If any of bits 1 through 6 are set (`b & 0x7E != 0`), it would overflow `uint64_t`. It is strictly rejected.
4. **Non-Minimal Encoding Rejection:**
   - If an integer is encoded across multiple bytes, the final byte cannot be `0x00`. A trailing `0x00` represents redundant zero-padding (e.g., encoding 0 as `0x80 0x00`). Accepting non-minimal encodings creates canonicalization bugs and potential security exploits.

---

### 2.3 CRC32C Checksums: `crc32c.h` / `crc32c.cc`
- **Location:** `src/util/crc32c.h`, `src/util/crc32c.cc`

#### Why CRC32C (Castagnoli)?
CRC32-Castagnoli (polynomial `0x1EDC6F41`, reflected `0x82F63B78`) provides significantly superior Hamming distance characteristics compared to the older IEEE 802.3 CRC32 polynomial. For typical network packet and disk block sizes (up to 4 KB and 8 KB), Castagnoli detects all 3-bit errors and a much higher percentage of multi-bit errors.

#### Compile-Time Table Generation
Rather than storing a static 1 KB binary table in the source code or initializing it at runtime with mutexes, we use C++17 `constexpr`:
```cpp
constexpr auto MakeTable() {
  std::array<uint32_t, 256> table{};
  constexpr uint32_t kPoly = 0x82F63B78;
  for (uint32_t i = 0; i < 256; ++i) {
    uint32_t c = i;
    for (int j = 0; j < 8; ++j) {
      c = (c >> 1) ^ ((c & 1) ? kPoly : 0);
    }
    table[i] = c;
  }
  return table;
}
constexpr auto kTable = MakeTable();
```
The lookup table is generated by the compiler and placed into read-only `.rodata`, ensuring zero runtime initialization cost and zero startup race conditions.

#### Incremental Calculation (`Extend`)
```cpp
uint32_t Extend(uint32_t crc, const char* data, size_t n);
```
Streaming disk I/O requires validating payloads without concatenating buffers in RAM. By maintaining `crc ^ 0xFFFFFFFF` across calls, `Extend` seamlessly computes checksums across split chunks.

#### Checksum Masking
When storing a CRC alongside the data block it protects, there is a risk that corrupted data might accidentally match the CRC, or that a block contains another CRC. To break symmetry:
```cpp
constexpr uint32_t kMaskDelta = 0xa282ead8ul;
inline uint32_t Mask(uint32_t crc) {
  return ((crc >> 15) | (crc << 17)) + kMaskDelta;
}
```
`Mask`/`Unmask` helpers are implemented in `crc32c.h`, while on-disk WAL, SSTable, and MANIFEST records store unmasked `crc32c::Value` directly as specified.

---

### 2.4 64-bit Hashing: `hash.h` / `hash.cc`
- **Location:** `src/util/hash.h`, `src/util/hash.cc`

#### MurmurHash64A
A fast, high-quality non-cryptographic hash function designed by Austin Appleby:
- Multiplies blocks by a large constant with high bit entropy (`0xc6a4a7935bd1e995ULL`).
- Uses bitwise rotates and XOR-shifts to guarantee strong avalanche properties (flipping a single bit in the input flips ~50% of the output bits).
- Crucial for the Bloom filter in Milestone 5: Kirsch-Mitzenmacher double hashing uses a single 64-bit hash to simulate $k$ independent hash functions:
  $$g_i(x) = h_1(x) + i \times h_2(x) \pmod m$$

#### Memory Safety with `memcpy`
Directly casting `const char*` to `const uint64_t*` and dereferencing triggers **Undefined Behavior** on architectures requiring strict alignment, and triggers UBSan errors. We copy 8-byte chunks using `std::memcpy`, which modern compilers optimize to a single CPU register load instruction without any function call overhead.

---

### 2.5 Arena Bump Allocator: `arena.h` / `arena.cc`
- **Location:** `src/util/arena.h`, `src/util/arena.cc`

#### Why an Arena?
In an LSM-Tree, the `MemTable` constantly inserts new key-value nodes into a skip list. Using standard `malloc` or `new` for millions of small nodes causes:
1. **Severe Memory Fragmentation:** Heap metadata headers (16 bytes per allocation in glibc) double the memory footprint of small keys.
2. **Allocation Latency:** Heap locks and thread-cache contention slow down writes.
3. **Destruction Overhead:** Traversing millions of nodes to `delete` each one individually takes hundreds of milliseconds during MemTable flush.

With `Arena`:
- Memory is acquired in coarse 4 KB blocks (`kBlockSize = 4096`).
- Allocation is a single pointer bump: `char* res = alloc_ptr_; alloc_ptr_ += bytes;`
- Individual nodes are never freed. When the `MemTable` flushes to disk and is dereferenced, the entire `Arena` is destructed at once, freeing all blocks in one batch.

#### Large Allocation Bypass
If a single record exceeds `kBlockSize / 4` (1024 bytes):
- If we allocated it inside the current 4 KB block, any remaining space (e.g. 2500 bytes) would be wasted if the next large record didn't fit.
- Therefore, allocations $> 1024$ bytes bypass the active bump pointer and receive a dedicated block (`std::make_unique<char[]>(bytes)`).
- The active 4 KB block remains untouched, allowing subsequent small allocations to continue using its remaining capacity without fragmentation.

#### Alignment & Zero-Byte Safety
- `AllocateAligned(bytes, alignment)` computes the modulo of `alloc_ptr_` and adds padding to ensure natural alignment (8 bytes on 64-bit pointers, 16 bytes for SIMD/max_align_t).
- `Allocate(0)` safely returns a pointer to a static 16-byte aligned dummy buffer without allocating memory or bumping pointers.

---

## 3. Interview Talking Points & Deep-Dive Q&A

### Q1: Why did you choose CRC32C instead of standard CRC32 or SHA-256?
**Answer:** 
"In an LSM storage engine, checksums sit directly on the hot write and read paths for every data block and WAL record. SHA-256 is a cryptographic hash: it is computationally expensive and overkill for detecting hardware bit rot or torn writes. Standard CRC32-IEEE is ubiquitous in networking, but Castagnoli (CRC32C) has a mathematically superior polynomial with a much greater Hamming distance for data sizes up to 8 KB (the typical block size). Furthermore, modern x86 processors provide hardware acceleration instructions (`CRC32`) specifically implementing the Castagnoli polynomial."

### Q2: Why use an Arena bump allocator in MemTable instead of `std::pmr` or jemalloc?
**Answer:**
"A skip list is pointer-heavy: inserting 100,000 entries generates hundreds of thousands of small nodes with varying tower heights. Standard `malloc` adds per-allocation bookkeeping overhead (8 to 16 bytes) and causes heap fragmentation. More importantly, when an immutable MemTable is flushed to disk, individual node lifetimes end simultaneously. A bump allocator turns allocation into a simple pointer addition and deallocation into bulk vector destruction, eliminating traversal and freeing overhead completely."

### Q3: What is the risk of naive varint decoders and how did you prevent it?
**Answer:**
"Naive varint decoders usually loop while `byte & 0x80` is non-zero. An attacker or corrupted file can supply an endless sequence of bytes with bit 7 set, leading to buffer overreads or integer overflows. In `minilsm`, we enforce three bounds:
1. Hard byte caps: Varint32 is strictly limited to 5 bytes, and Varint64 to 10 bytes.
2. Overflow bit masking: In the final byte of a Varint32, only 4 bits are valid ($28 + 4 = 32$). Any set bit in `0x70` is rejected.
3. Non-minimal checks: Trailing zero bytes in multi-byte varints represent non-canonical encodings and are rejected to prevent bypass bugs."

---

## 4. Milestone 2: SkipList & MemTable Deep Dive

### 4.1 Why a SkipList Instead of `std::map` (Red-Black Tree) or Hash Table?
- **Vs. Hash Table (`std::unordered_map`):** LSM-trees must support ordered range queries (`NewIterator`, `Seek`) and must flush entries to SSTables in sorted key order. A hash table destroys key ordering and would require sorting millions of entries before every flush.
- **Vs. Red-Black / AVL Tree (`std::map`):**
  1. **Memory Locality & Allocation:** `std::map` allocates every node individually on the heap (`new`), scattering nodes across memory and paying malloc header overhead. `SkipList` allocates nodes sequentially inside the `Arena`, improving cache locality and eliminating per-node `free` cost.
  2. **Lock-Free Concurrent Reads:** Balanced BSTs perform tree rotations during insertions, mutating multiple parent/child pointers simultaneously. Supporting concurrent lock-free reads during rotations is notoriously complex. A skip list only updates forward pointers monotonically from bottom to top, enabling single-writer + multi-reader concurrency using simple `acquire`/`release` atomics.

### 4.2 Avoiding Undefined Behavior in `SkipList::Node`
Classic C implementations (including LevelDB's original `Node`) place `std::atomic<Node*> next_[1]` at the end of `Node` and index `next_[1..11]`. Under C++17 UBSan (`-fsanitize=undefined`), indexing past array bound `1` triggers a runtime bounds-check error.

In `minilsm`, we allocate `sizeof(Node) + height * sizeof(std::atomic<Node*>) + key.size()` bytes in a single aligned `Arena::AllocateAligned` call, explicitly construct each `std::atomic<Node*>` via placement `new`, and point `Node::next` to that array. This guarantees strict C++17 object lifetime compliance and zero UBSan violations.

### 4.3 Atomic Value Overwrites ("One Node Per Key")
Because `minilsm` has no sequence numbers or MVCC, overwriting an existing key updates that node rather than inserting a duplicate node. However, readers may hold a `shared_ptr<MemTable>` and traverse the active `MemTable` without holding the DB mutex:
- If the writer mutated an in-place `std::string` value, a concurrent reader could observe torn memory (a classic data race).
- Instead, `Node` holds `std::atomic<const ValueEntry*> entry`. On overwrite, the writer allocates and populates a fresh immutable `ValueEntry` in the `Arena` and atomically publishes its pointer with `std::memory_order_release`.
- Readers load `entry` with `std::memory_order_acquire`. Once an iterator lands on a node, it caches `entry_` so `type()` and `value()` remain consistent even if a concurrent overwrite happens mid-read.

### 4.4 Why `MemTable::Get` Needs Three States (`kFound`, `kDeleted`, `kNotFound`)
Deleting a key in an LSM-tree cannot simply erase the node from the active `MemTable`—an older version of that key may still exist in the immutable `MemTable`, an L0 SSTable, or an L1 SSTable. If `MemTable::Get` only returned `bool` (found/not-found), a delete would cause the read path to fall through to older SSTables and return stale data!

Therefore, `Delete(key)` writes an explicit **tombstone** (`ValueType::kDeletion`) into the active `MemTable`:
- `LookupResult::kFound`: Return value immediately.
- `LookupResult::kDeleted`: Stop searching immediately and return `Status::NotFound` to the user.
- `LookupResult::kNotFound`: Continue searching the immutable `MemTable`, L0, and L1.

---

## 5. Milestone 3: POSIX I/O, WAL & Crash-Safe Recovery Deep Dive

### 5.1 Why Write-Ahead Logging (WAL)?
Because `MemTable` lives in volatile RAM, a `SIGKILL` or power loss would lose all recent `Put`/`Delete` operations. Writing each mutation to an append-only WAL on disk before inserting into the `MemTable` ensures durability:
- **Sequential I/O:** Appending to a WAL is purely sequential, avoiding random disk seeks.
- **Durability Trade-off (`sync_writes`):**
  - `sync_writes = true`: Calls `fsync()` after every record. Survives both process crashes (`SIGKILL`) and OS/power loss for every acknowledged write, at the cost of fsync latency (~0.1-2 ms per write).
  - `sync_writes = false`: Relies on OS page cache and calls `fsync()` only when the WAL is closed or flushed. Survives process crashes (`SIGKILL`) because data is already in the kernel page cache, but recent writes may be lost on sudden power failure.

### 5.2 Torn-Write Detection vs. Mid-File Corruption
During a crash mid-`write()`, the tail of the last WAL may contain a partial record (short header, short payload, or zero-filled/corrupted tail bytes).
- **Tail of last WAL:** Truncating to the start of the incomplete record cleanly discards the uncommitted write while preserving all prior committed records.
- **Middle of WAL or earlier WAL:** A bad CRC or truncated record anywhere else indicates disk corruption, never a torn write, so `WalReader::Replay` strictly returns `Status::Corruption`.

### 5.3 Two-Mutex Concurrency (`write_mutex_` + `mu_`)
A single global mutex held across `wal_->Append()` (which may `fsync()`) would block concurrent `Get()` readers for milliseconds. By separating `write_mutex_` (serializing writers and WAL I/O) from `mu_` (nanosecond-scale metadata handoff of `shared_ptr<MemTable>`), readers never wait on disk I/O.

---

## 6. Milestone 4: SSTable & Bloom Filter Deep Dive

### 6.1 SSTable File Structure
An SSTable (Sorted String Table) is an immutable, sorted on-disk key-value file:
1. **Data Blocks (~4 KB):** Entries `[type u8][key_len varint][val_len varint][key][value]` are appended in sorted key order until the block reaches `block_size_bytes`, then flushed with a trailing `crc32c`.
2. **Bloom Block:** A compact bit array + `k` (1 byte) built over all keys in the SSTable. Checked before any data block `pread()` to avoid unnecessary disk I/O on missing keys.
3. **Index Block:** Stores `[min_key][max_key]` followed by `(last_key, offset, size)` for every data block. Kept in memory by `SSTableReader` so `Get()` and `Seek()` binary-search the index in RAM and issue at most one `pread()` for the target data block.
4. **48-Byte Footer:** Fixed-size trailer at `file_size - 48` containing offsets/sizes for the bloom and index blocks, `entry_count`, and the 8-byte magic number.

### 6.2 Why Double Hashing in the Bloom Filter?
Computing $k = 7$ independent cryptographic or Murmur hashes per key would multiply CPU cost by $7\times$. Kirsch-Mitzenmacher double hashing computes a single 64-bit `Hash64(key)` and derives $k$ probes via $g_i(x) = (h_1 + i \cdot h_2) \bmod m$, achieving the same theoretical false-positive rate ($< 2\%$ at 10 bits/key) with a single hash evaluation.

---

## 7. Milestone 5: Version, MANIFEST & Crash-Safe Recovery Deep Dive

### 7.1 Why Immutable `Version` + `shared_ptr`?
When a flush or compaction finishes, it produces a new `Version` without mutating the old `Version` in place. Any concurrent `Get()` or `Iterator` that grabbed `shared_ptr<const Version>` before the swap continues reading the old `SSTableReader`s safely without locks. Files are only unlinked once no `Version` references them.

### 7.2 Atomic MANIFEST Updates
Updating `MANIFEST` in place risks a torn write leaving an unrecoverable database. Writing `MANIFEST.tmp`, calling `fsync()`, atomically `rename()`-ing over `MANIFEST`, and `fsync()`-ing the directory guarantees that `MANIFEST` is always either the complete old state or the complete new state.

### 7.3 Flush Crash-Safety Ordering
`FlushMemTable` strictly orders disk operations as:
1. Write and `fsync()` the new L0 SSTable.
2. Atomically update `MANIFEST` to include the new L0 SSTable and advance `current_wal_number`.
3. Only **after** `MANIFEST` is durable, delete the old WAL.

If a crash occurs before step 2, recovery deletes the unreferenced orphan `.sst` and replays the intact WAL. If a crash occurs after step 2, the new SSTable is in `MANIFEST` and the old WAL is skipped (`wal_num < current_wal_number`).

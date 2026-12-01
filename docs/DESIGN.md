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
- **Checksum Masking:** Raw CRC values are masked via `Mask(crc)` using `((crc >> 15) | (crc << 17)) + 0xa282ead8ul` before persisting, avoiding self-referential CRC collisions.

### 3.4 64-bit Hash
- Implemented MurmurHash64A with seed support.
- Reads 8-byte blocks via `memcpy` to strictly avoid undefined behavior from unaligned pointer dereferencing on non-x86 platforms and to pass UndefinedBehaviorSanitizer clean.
- Provides uniform bit distribution and avalanche characteristics required for Bloom filter double hashing ($h_1 + i \times h_2$).

### 3.5 Arena Memory Allocator
- **Block size:** 4096 bytes (4 KB), matching page boundaries.
- **Bump Allocation:** Fast sequential pointer bump without lock contention or malloc overhead for `MemTable` skip list nodes.
- **Large Allocation Strategy:** Requests larger than `kBlockSize / 4` (1024 bytes) bypass the active block bump pointer and receive a dedicated `std::unique_ptr<char[]>` block. This prevents large values from fragmenting or leaving wasted gaps in 4 KB blocks.
- **Alignment:** `AllocateAligned(bytes, alignment)` pads `alloc_ptr_` to satisfy arbitrary power-of-2 alignments (e.g., 8-byte or 16-byte pointers).
- **Zero-byte Allocations:** Handled safely by returning a pointer to a static 16-byte aligned dummy buffer without allocating memory or bumping pointers.
- **Memory Safety:** RAII ownership of all blocks via `std::vector<std::unique_ptr<char[]>>`. Destructor reclaims all allocated memory deterministically with 0 leaks under AddressSanitizer.

# minilsm

[![CI](https://github.com/OWNER/minilsm/actions/workflows/ci.yml/badge.svg)](https://github.com/OWNER/minilsm/actions/workflows/ci.yml)

A simple, crash-safe, embedded Log-Structured Merge-tree (LSM-tree) key-value storage engine written in **C++17** for Linux (POSIX).

## Features
- **Arbitrary binary keys & values** (`std::string` / `std::string_view`, `memcmp` bytewise order, `\0` safe).
- **Lock-free SkipList MemTable** backed by a 4 KB bump `Arena` allocator (single writer, multiple concurrent readers).
- **Crash-safe Write-Ahead Log (WAL)** with CRC32C per-record checksums and torn-tail truncation on recovery.
- **Immutable SSTables** with 4 KB data blocks, per-block CRC32C, in-memory index, and double-hashed Bloom filters (`k=7` at 10 bits/key, `< 2%` FPR).
- **Atomic `MANIFEST` & `flock` exclusion** (`MANIFEST.tmp` → `fsync` → `rename` → `fsync(dir)`).
- **Background flush & L0→L1 compaction** with write stalls, tombstone dropping, and reference-counted `Version`s.
- **Ordered `Iterator`** (`SeekToFirst`, `Seek`, `Next`) via min-heap `MergingIterator`.

## Explicit Non-Goals
Snapshots / MVCC / sequence numbers, transactions, compression, multi-level compaction beyond L1, prefix-compressed blocks, block cache, group commit, `mmap` reads, replication, networking, and Windows-native support.

## Quick Start (10-line Example)
```cpp
#include "minilsm/db.h"
int main() {
  minilsm::Options opts;
  std::unique_ptr<minilsm::DB> db;
  if (!minilsm::DB::Open(opts, "/tmp/mydb", &db).ok()) return 1;
  db->Put("hello", "world");
  std::string val;
  if (db->Get("hello", &val).ok()) { /* val == "world" */ }
  db->Delete("hello");
}
```

## Architecture
```
Put/Delete ──▶ WAL (append + optional fsync) ──▶ Active MemTable (SkipList)
                                                       │ (freeze at 4 MB)
                                                       ▼
Get / NewIterator ◀── [MemTable → Imm → L0 (newest..oldest) → L1 (binary search)]
                                                       │ (bg thread flush)
                                                       ▼
                                              L0 SSTables (overlapping)
                                                       │ (bg thread compact ≥ 4)
                                                       ▼
                                              L1 SSTables (sorted, non-overlapping)
```
- **Write Path:** Mutations append to the WAL and insert into the active `MemTable`. When `ApproximateDataSize() >= memtable_size_bytes`, the `MemTable` freezes into `imm_`, a new `MemTable` + WAL open, and the background thread flushes `imm_` to L0. Writers stall if `imm_` is still flushing or L0 reaches 8 files.
- **Read Path:** Readers grab `shared_ptr`s to `mem_`, `imm_`, and `version_` under `mu_`, release `mu_`, and search newest-to-oldest (`mem_` → `imm_` → L0 with range + Bloom check → L1 via binary search).

## Durability Guarantees
| `sync_writes` | Process Crash (`SIGKILL`) | OS / Power Loss |
|---|---|---|
| `true` | Every acknowledged write survives | Every acknowledged write survives (`fsync` per write) |
| `false` | Every acknowledged write survives (in OS page cache) | Recent writes since last flush/close may be lost; DB recovers cleanly |

## Build, Test & Benchmark
```bash
# Standard Debug + Tests
cmake -B build -DCMAKE_BUILD_TYPE=Debug && cmake --build build -j4
ctest --test-dir build --output-on-failure

# ASan + UBSan
cmake -B build-asan -DCMAKE_BUILD_TYPE=Debug -DSANITIZE=address && cmake --build build-asan -j4
ctest --test-dir build-asan --output-on-failure

# ThreadSanitizer
cmake -B build-tsan -DCMAKE_BUILD_TYPE=Debug -DSANITIZE=thread && cmake --build build-tsan -j4
setarch x86_64 -R ctest --test-dir build-tsan --output-on-failure

# Release Benchmarks
cmake -B build-release -DCMAKE_BUILD_TYPE=Release && cmake --build build-release --target db_bench -j4
./build-release/db_bench --num=50000 --value_size=100 --sync=0
```

## Benchmarks (`Release`, `-O2 -DNDEBUG`, 16B keys, 100B values)
| Workload | `sync_writes=false` (50k ops) | p50 / p99 | Write Amp | `blk_reads/get` |
|---|---|---|---|---|
| `fillseq` | 238,208 ops/s | 2.74 / 12.89 us | 1.69x | - |
| `readseq` | 3,523,146 ops/s | - | - | - |
| `readrandom` | 101,633 ops/s | 14.29 / 24.98 us | - | 0.563 |
| `readmissing` (`--bloom_bits=10`) | 1,721,607 ops/s | 0.38 / 1.54 us | - | 0.005 |
| `readmissing` (`--bloom_bits=0`) | 104,182 ops/s | 12.79 / 25.08 us | - | 0.565 |
| `fillrandom` | 260,899 ops/s | 2.63 / 9.28 us | 2.17x | - |
| `overwrite` | 292,521 ops/s | 2.38 / 7.11 us | 2.33x | - |
| `deleterandom` | 418,358 ops/s | 2.19 / 4.79 us | - | - |

## Testing Summary
15 test suites pass across **Debug**, **ASan + UBSan**, and **ThreadSanitizer**:
- Unit tests for coding, CRC32C vectors, MurmurHash64A, Arena, SkipList, MemTable, WAL, BloomFilter, SSTable, and MANIFEST.
- **Model test:** Randomized `Put`/`Delete`/`Get`/`Seek`/`Scan`/`Reopen` against `std::map` with active compaction.
- **Crash test:** 500 `fork()` + `SIGKILL` iterations with `sync_writes=true` + fault-injection tests.
- **Corruption sweeps:** Every-byte flip & every-length truncation sweeps on SSTables, plus DB-level corrupt MANIFEST/SST/WAL tests.
- **Concurrency test:** 4 reader threads + 1 writer thread under active compaction (TSan clean).

## Design Tradeoffs & Lessons
1. **Two-mutex separation (`write_mutex_` vs `mu_`):** Keeping `mu_` strictly for metadata handoff ensures readers never block on `fsync()`.
2. **Placement-new `std::atomic<Node*>*`:** Avoids C-style `next_[1]` bounds UB under UBSan.
3. **Separate `manifest_wal_number_`:** Prevents compaction from advancing `MANIFEST`'s WAL watermark past an unflushed `imm_`.
4. **`ApproximateDataSize()` for flush trigger:** Avoids premature flushes when `memtable_size_bytes` is small (e.g., 4 KB) due to 4 KB `Arena` block rounding.
5. **Overflow-safe `CheckBlockBounds`:** Prevents `size + 4` integer wraparound on corrupt SSTable footers.
6. **Bloom filters (`readmissing`):** Cuts in-range missing-key disk block reads from `0.565` to `0.005 blk_reads/get` (16.5x higher throughput, 33.7x lower p50 latency).

## Future Work
Block cache, prefix-compressed data blocks, Zstd/LZ4 compression, and WAL group commit.

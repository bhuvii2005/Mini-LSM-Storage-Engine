# minilsm Benchmarks

## Machine Specs
- **CPU:** AMD Ryzen 5 5600H with Radeon Graphics (12 logical CPUs)
- **RAM:** 7.5 GiB
- **OS:** Linux 6.6.87.2-microsoft-standard-WSL2 (Ubuntu 22.04)
- **Compiler:** GCC 11.4.0 (`-O2 -DNDEBUG`, C++17)

## Methodology
- Tool: `tools/db_bench.cc`
- Default key size: 16 bytes; default value size: 100 bytes.
- `Write Amplification (WA)` = total bytes written to WAL + SSTables / user payload bytes.
- `blk_reads/get` = SSTable data block `pread()` calls per `Get()`.

## Results (`sync_writes=false`, 50,000 keys, `--bloom_bits=10`)
| Workload | Throughput | p50 Latency | p99 Latency | Write Amp | `blk_reads/get` |
|---|---:|---:|---:|---:|---:|
| `fillseq` | 238,208 ops/s | 2.74 us | 12.89 us | 1.69 | - |
| `readseq` | 3,523,146 ops/s | - | - | - | - |
| `readrandom` | 101,633 ops/s | 14.29 us | 24.98 us | - | 0.563 |
| `readmissing` | 1,721,607 ops/s | 0.38 us | 1.54 us | - | 0.005 |
| `fillrandom` | 260,899 ops/s | 2.63 us | 9.28 us | 2.17 | - |
| `overwrite` | 292,521 ops/s | 2.38 us | 7.11 us | 2.33 | - |
| `deleterandom` | 418,358 ops/s | 2.19 us | 4.79 us | 12.10 | - |

### Bloom Filter Impact (`readmissing`, in-range odd keys)
`fillseq` inserts even key IDs (`i * 2`) and `readmissing` probes odd key IDs (`rng() % num * 2 + 1`) strictly inside `[min_key, max_key]` so every missing lookup exercises the Bloom filter instead of being rejected by fence-key bounds:
| Configuration | `readmissing` Throughput | p50 Latency | p99 Latency | `blk_reads/get` |
|---|---:|---:|---:|---:|
| `--bloom_bits=10` (default) | 1,721,607 ops/s | 0.38 us | 1.54 us | 0.005 |
| `--bloom_bits=0` (disabled) | 104,182 ops/s | 12.79 us | 25.08 us | 0.565 |

## Results (`sync_writes=true`, 500 keys)
| Workload | Throughput | p50 Latency | p99 Latency | Write Amp | `blk_reads/get` |
|---|---:|---:|---:|---:|---:|
| `fillseq` | 166 ops/s | 5502.52 us | 17082.33 us | 1.09 | - |
| `fillrandom` | 183 ops/s | 5361.60 us | 7456.17 us | 1.09 | - |
| `overwrite` | 190 ops/s | 5206.49 us | 6200.79 us | 1.09 | - |
| `deleterandom` | 190 ops/s | 5183.83 us | 6066.29 us | 1.62 | - |

#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <random>
#include <string>
#include <vector>

#include "minilsm/db.h"
#include "src/util/posix_file.h"

namespace {

void RemoveDirRecursive(const std::string& dir) {
  std::vector<std::string> entries;
  if (minilsm::env::ListDir(dir, &entries).ok()) {
    for (const auto& e : entries) {
      (void)minilsm::env::DeleteFile(dir + "/" + e);
    }
  }
  ::rmdir(dir.c_str());
}

std::string MakeKey(int id) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%016d", id);
  return std::string(buf, 16);
}

struct BenchResult {
  std::string name;
  int ops = 0;
  double elapsed_sec = 0.0;
  double ops_per_sec = 0.0;
  double p50_us = 0.0;
  double p99_us = 0.0;
  double write_amp = 0.0;
  double block_reads_per_get = 0.0;
};

void PrintResult(const BenchResult& r) {
  std::cout << std::left << std::setw(14) << r.name << " | " << std::right << std::setw(10)
            << std::fixed << std::setprecision(0) << r.ops_per_sec << " ops/s | " << std::setw(7)
            << std::setprecision(2) << r.p50_us << " us p50 | " << std::setw(8) << r.p99_us
            << " us p99 | WA=" << std::setprecision(2) << r.write_amp
            << " | blk_reads/get=" << std::setprecision(3) << r.block_reads_per_get << "\n";
}

template <typename Fn>
BenchResult RunWorkload(const std::string& name, int num_ops, minilsm::DB* db, uint64_t user_bytes,
                        bool is_get, Fn&& fn) {
  std::vector<double> latencies;
  latencies.reserve(num_ops);

  uint64_t bw_before = 0, br_before = 0;
  db->GetStats(&bw_before, &br_before);

  auto t_start = std::chrono::steady_clock::now();
  for (int i = 0; i < num_ops; ++i) {
    auto t0 = std::chrono::steady_clock::now();
    fn(i);
    auto t1 = std::chrono::steady_clock::now();
    double us = std::chrono::duration<double, std::micro>(t1 - t0).count();
    latencies.push_back(us);
  }
  auto t_end = std::chrono::steady_clock::now();

  uint64_t bw_after = 0, br_after = 0;
  db->GetStats(&bw_after, &br_after);

  std::sort(latencies.begin(), latencies.end());
  double elapsed = std::chrono::duration<double>(t_end - t_start).count();

  BenchResult res;
  res.name = name;
  res.ops = num_ops;
  res.elapsed_sec = elapsed;
  res.ops_per_sec = num_ops / std::max(elapsed, 1e-9);
  res.p50_us = latencies[latencies.size() / 2];
  res.p99_us = latencies[static_cast<size_t>(latencies.size() * 0.99)];
  res.write_amp = (user_bytes > 0) ? static_cast<double>(bw_after - bw_before) / user_bytes : 0.0;
  res.block_reads_per_get = is_get ? static_cast<double>(br_after - br_before) / num_ops : 0.0;
  return res;
}

}  // namespace

int main(int argc, char** argv) {
  int num_keys = 50000;
  int value_size = 100;
  int bloom_bits = 10;
  bool sync_writes = false;
  std::string db_path = "/tmp/minilsm_bench_" + std::to_string(::getpid());

  for (int i = 1; i < argc; ++i) {
    if (std::strncmp(argv[i], "--num=", 6) == 0) {
      num_keys = std::atoi(argv[i] + 6);
    } else if (std::strncmp(argv[i], "--value_size=", 13) == 0) {
      value_size = std::atoi(argv[i] + 13);
    } else if (std::strncmp(argv[i], "--bloom_bits=", 13) == 0) {
      bloom_bits = std::atoi(argv[i] + 13);
    } else if (std::strncmp(argv[i], "--sync=", 7) == 0) {
      sync_writes = (std::atoi(argv[i] + 7) != 0);
    } else if (std::strncmp(argv[i], "--db=", 5) == 0) {
      db_path = argv[i] + 5;
    }
  }

  RemoveDirRecursive(db_path);

  minilsm::Options opts;
  opts.sync_writes = sync_writes;
  opts.bloom_bits_per_key = bloom_bits;

  std::unique_ptr<minilsm::DB> db;
  minilsm::Status s = minilsm::DB::Open(opts, db_path, &db);
  if (!s.ok()) {
    std::cerr << "Open failed: " << s.ToString() << "\n";
    return 1;
  }

  const std::string val(value_size, 'v');
  const uint64_t user_bytes = static_cast<uint64_t>(num_keys) * (16 + value_size);
  std::mt19937 rng(42);

  std::cout << "minilsm db_bench: num=" << num_keys << " key_size=16 value_size=" << value_size
            << " bloom_bits=" << bloom_bits << " sync_writes=" << (sync_writes ? "true" : "false")
            << "\n";
  std::cout << std::string(88, '-') << "\n";

  // Even key IDs so readmissing can probe odd IDs inside [min_key, max_key]
  PrintResult(RunWorkload("fillseq", num_keys, db.get(), user_bytes, false,
                          [&](int i) { (void)db->Put(MakeKey(i * 2), val); }));

  // Sequential scan
  {
    auto it = db->NewIterator();
    it->SeekToFirst();
    int count = 0;
    auto t0 = std::chrono::steady_clock::now();
    while (it->Valid()) {
      ++count;
      it->Next();
    }
    auto t1 = std::chrono::steady_clock::now();
    double elapsed = std::chrono::duration<double>(t1 - t0).count();
    BenchResult r{"readseq", count, elapsed, count / std::max(elapsed, 1e-9), 0, 0, 0, 0};
    PrintResult(r);
  }

  // Random hits
  PrintResult(RunWorkload("readrandom", num_keys, db.get(), 0, true, [&](int) {
    std::string out;
    (void)db->Get(MakeKey(static_cast<int>(rng() % num_keys) * 2), &out);
  }));

  // Odd IDs inside [min_key, max_key] to exercise Bloom filters
  PrintResult(RunWorkload("readmissing", num_keys, db.get(), 0, true, [&](int) {
    std::string out;
    (void)db->Get(MakeKey(static_cast<int>(rng() % num_keys) * 2 + 1), &out);
  }));

  // Random inserts
  PrintResult(RunWorkload("fillrandom", num_keys, db.get(), user_bytes, false, [&](int) {
    (void)db->Put(MakeKey(static_cast<int>(rng() % (num_keys * 2)) * 2), val);
  }));

  // Overwrites
  PrintResult(RunWorkload("overwrite", num_keys, db.get(), user_bytes, false, [&](int) {
    (void)db->Put(MakeKey(static_cast<int>(rng() % num_keys) * 2), val);
  }));

  // Random deletes
  PrintResult(RunWorkload(
      "deleterandom", num_keys / 2, db.get(), static_cast<uint64_t>(num_keys / 2) * 16, false,
      [&](int) { (void)db->Delete(MakeKey(static_cast<int>(rng() % num_keys) * 2)); }));

  db.reset();
  RemoveDirRecursive(db_path);
  return 0;
}

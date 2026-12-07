# How to Enter WSL2 and Build, Test, and Benchmark `minilsm`

## 1. Open WSL2 (Ubuntu 22.04)
Open PowerShell or Windows Terminal and run:
```powershell
wsl -d Ubuntu-22.04
```
Then navigate to the project directory in the Linux filesystem:
```bash
cd ~/minilsm
```
*(Note: If you edited files in Windows at `C:\Users\Bhuvan Chandran S\Documents\Mini LSM Storage Engine\`, you can sync them into WSL with:)*
```bash
rsync -av --exclude='build*/' --exclude='.git/' "/mnt/c/Users/Bhuvan Chandran S/Documents/Mini LSM Storage Engine/" ~/minilsm/
```

---

## 2. Build & Run All 15 Test Suites

### Standard Debug Build
```bash
cmake -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j4
ctest --test-dir build --output-on-failure
```

### AddressSanitizer + UndefinedBehaviorSanitizer (ASan + UBSan)
```bash
cmake -B build-asan -DCMAKE_BUILD_TYPE=Debug -DSANITIZE=address
cmake --build build-asan -j4
ctest --test-dir build-asan --output-on-failure
```

### ThreadSanitizer (TSan)
```bash
cmake -B build-tsan -DCMAKE_BUILD_TYPE=Debug -DSANITIZE=thread
cmake --build build-tsan -j4
setarch x86_64 -R ctest --test-dir build-tsan --output-on-failure
```
*(Note: `setarch x86_64 -R` disables ASLR for the test process so TSan's shadow memory maps cleanly on WSL2.)*

### Run a Single Test Binary Directly
```bash
./build/model_test
./build/crash_test
./build/concurrency_test
```

---

## 3. Build & Run Benchmarks (`db_bench`)
```bash
cmake -B build-release -DCMAKE_BUILD_TYPE=Release
cmake --build build-release --target db_bench -j4

# Async WAL (50,000 keys, 16B keys, 100B values)
./build-release/db_bench --num=50000 --value_size=100 --sync=0

# Synchronous WAL (fsync on every write)
./build-release/db_bench --num=500 --value_size=100 --sync=1
```

---

## 4. Inspect an SSTable (`dump_sst`)
```bash
cmake --build build --target dump_sst -j4
./build/dump_sst /path/to/000001.sst --keys
```

---

## 5. Check Code Formatting
```bash
find src include tests tools -name '*.h' -o -name '*.cc' | xargs clang-format --dry-run --Werror
```

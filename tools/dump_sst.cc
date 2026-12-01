#include <iostream>
#include <memory>
#include <string>

#include "src/sstable/sstable.h"

int main(int argc, char** argv) {
  if (argc < 2) {
    std::cerr << "Usage: " << argv[0] << " <sstable_path> [--keys]\n";
    return 1;
  }

  const std::string path = argv[1];
  const bool dump_keys = (argc >= 3 && std::string(argv[2]) == "--keys");

  std::shared_ptr<minilsm::SSTableReader> reader;
  minilsm::Status s = minilsm::SSTableReader::Open(path, &reader);
  if (!s.ok()) {
    std::cerr << "Error opening SSTable: " << s.ToString() << "\n";
    return 1;
  }

  std::cout << "SSTable:     " << path << "\n";
  std::cout << "File size:   " << reader->FileSize() << " bytes\n";
  std::cout << "Entry count: " << reader->EntryCount() << "\n";
  std::cout << "Data blocks: " << reader->Index().size() << "\n";
  std::cout << "Bloom bits:  " << reader->Bloom().BitCount()
            << " (k=" << static_cast<int>(reader->Bloom().NumProbes()) << ")\n";
  std::cout << "Min key:     " << reader->MinKey() << "\n";
  std::cout << "Max key:     " << reader->MaxKey() << "\n";

  if (dump_keys) {
    std::cout << "--- Entries ---\n";
    minilsm::SSTableReader::Iterator it(reader);
    for (it.SeekToFirst(); it.Valid(); it.Next()) {
      std::cout << (it.type() == minilsm::ValueType::kDeletion ? "[DEL] " : "[PUT] ") << it.key();
      if (it.type() == minilsm::ValueType::kValue) {
        std::cout << " => " << it.value();
      }
      std::cout << "\n";
    }
    if (!it.status().ok()) {
      std::cerr << "Iterator error: " << it.status().ToString() << "\n";
      return 1;
    }
  }

  return 0;
}

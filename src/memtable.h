// In-memory write buffer: the newest version of each key since the last flush.
//
// An ordered map keeps keys sorted so a flush can stream them straight into an SSTable.
// Overwrites replace the entry in place (no snapshots, so older versions are never
// needed). Deletes are stored as tombstones so they can shadow older data on disk.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>

#include "format.h"
#include "iterator.h"

namespace durablekv {

enum class LookupResult { kNotFound, kFound, kDeleted };

class MemTable {
 public:
  void add(uint64_t seq, ValueType type, std::string_view key, std::string_view value);

  // kFound fills *value; kDeleted means a tombstone shadows any older on-disk version.
  LookupResult get(std::string_view key, std::string* value) const;

  // The iterator reads the live map: it must not outlive the memtable or see writes.
  std::unique_ptr<Iterator> new_iterator() const;

  size_t approximate_bytes() const { return bytes_; }
  size_t entries() const { return map_.size(); }
  bool empty() const { return map_.empty(); }

 private:
  struct Entry {
    uint64_t seq;
    ValueType type;
    std::string value;
  };
  using Map = std::map<std::string, Entry, std::less<>>;

  // Rough per-entry cost of a red-black tree node plus two std::string headers.
  static constexpr size_t kEntryOverhead = 96;

  Map map_;
  size_t bytes_ = 0;

  friend class MemTableIterator;
};

}  // namespace durablekv

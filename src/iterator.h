// Ordered iteration over (key, seq, type, value) entries.
//
// Every source of data (memtable, SSTable, a whole level, a merge of all of them)
// exposes this interface, so flush, compaction and range scans are all written once
// against it. Within one iterator keys are unique and strictly increasing.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "durablekv/status.h"
#include "format.h"

namespace durablekv {

class Iterator {
 public:
  virtual ~Iterator() = default;

  virtual bool valid() const = 0;
  virtual void seek_to_first() = 0;
  // Positions at the first entry whose key is >= target.
  virtual void seek(std::string_view target) = 0;
  virtual void next() = 0;

  // Only meaningful while valid().
  virtual std::string_view key() const = 0;
  virtual std::string_view value() const = 0;
  virtual uint64_t seq() const = 0;
  virtual ValueType type() const = 0;

  virtual Status status() const { return Status::OK(); }
};

// Merges children into one sorted stream with one entry per key: when several children
// hold the same key, the entry with the highest sequence number wins and the others are
// skipped. Tombstones are passed through; callers decide whether to hide or drop them.
std::unique_ptr<Iterator> new_merging_iterator(std::vector<std::unique_ptr<Iterator>> children);

}  // namespace durablekv

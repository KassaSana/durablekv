#include "memtable.h"

namespace durablekv {

void MemTable::add(uint64_t seq, ValueType type, std::string_view key, std::string_view value) {
  auto it = map_.find(key);
  if (it != map_.end()) {
    bytes_ -= it->second.value.size();
    it->second.seq = seq;
    it->second.type = type;
    it->second.value.assign(value);
  } else {
    map_.emplace(std::string(key), Entry{seq, type, std::string(value)});
    bytes_ += key.size() + kEntryOverhead;
  }
  bytes_ += value.size();
}

LookupResult MemTable::get(std::string_view key, std::string* value) const {
  auto it = map_.find(key);
  if (it == map_.end()) return LookupResult::kNotFound;
  if (it->second.type == ValueType::kDeletion) return LookupResult::kDeleted;
  value->assign(it->second.value);
  return LookupResult::kFound;
}

class MemTableIterator final : public Iterator {
 public:
  explicit MemTableIterator(const MemTable::Map& map) : map_(map), it_(map.end()) {}

  bool valid() const override { return it_ != map_.end(); }
  void seek_to_first() override { it_ = map_.begin(); }
  void seek(std::string_view target) override { it_ = map_.lower_bound(target); }
  void next() override { ++it_; }
  std::string_view key() const override { return it_->first; }
  std::string_view value() const override { return it_->second.value; }
  uint64_t seq() const override { return it_->second.seq; }
  ValueType type() const override { return it_->second.type; }

 private:
  const MemTable::Map& map_;
  MemTable::Map::const_iterator it_;
};

std::unique_ptr<Iterator> MemTable::new_iterator() const {
  return std::make_unique<MemTableIterator>(map_);
}

}  // namespace durablekv

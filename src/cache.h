// Byte-bounded LRU cache, used for SSTable data blocks.
//
// Values are shared_ptrs, so a block that is evicted while an iterator still reads it
// stays alive until that reader drops it. Not thread-safe: the database serialises
// access under its own mutex.
#pragma once

#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <unordered_map>
#include <utility>

namespace durablekv {

struct CacheKey {
  uint64_t file_no;
  uint64_t offset;
  bool operator==(const CacheKey&) const = default;
};

struct CacheKeyHash {
  size_t operator()(const CacheKey& k) const {
    uint64_t h = k.file_no * 0x9e3779b97f4a7c15ull ^ (k.offset + 0x7f4a7c15ull);
    h ^= h >> 31;
    return static_cast<size_t>(h * 0xbf58476d1ce4e5b9ull);
  }
};

template <typename V>
class LruCache {
 public:
  explicit LruCache(size_t capacity_bytes) : capacity_(capacity_bytes) {}

  std::shared_ptr<const V> lookup(const CacheKey& key) {
    auto it = index_.find(key);
    if (it == index_.end()) {
      ++misses_;
      return nullptr;
    }
    ++hits_;
    lru_.splice(lru_.begin(), lru_, it->second);  // mark most recently used
    return it->second->value;
  }

  void insert(const CacheKey& key, std::shared_ptr<const V> value, size_t charge) {
    if (charge > capacity_) return;  // also covers a disabled (zero-capacity) cache
    if (auto it = index_.find(key); it != index_.end()) {
      usage_ -= it->second->charge;
      lru_.erase(it->second);
      index_.erase(it);
    }
    lru_.push_front(Node{key, std::move(value), charge});
    index_[key] = lru_.begin();
    usage_ += charge;
    while (usage_ > capacity_) {
      const Node& victim = lru_.back();
      usage_ -= victim.charge;
      index_.erase(victim.key);
      lru_.pop_back();
    }
  }

  size_t usage() const { return usage_; }
  size_t capacity() const { return capacity_; }
  size_t size() const { return index_.size(); }
  uint64_t hits() const { return hits_; }
  uint64_t misses() const { return misses_; }

 private:
  struct Node {
    CacheKey key;
    std::shared_ptr<const V> value;
    size_t charge;
  };

  size_t capacity_;
  size_t usage_ = 0;
  uint64_t hits_ = 0;
  uint64_t misses_ = 0;
  std::list<Node> lru_;  // front = most recently used
  std::unordered_map<CacheKey, typename std::list<Node>::iterator, CacheKeyHash> index_;
};

}  // namespace durablekv

#include "iterator.h"

#include <utility>

namespace durablekv {
namespace {

// Children are few (memtable + L0 files + one iterator per deeper level), so picking the
// minimum with a linear scan is cheaper in practice than maintaining a heap.
class MergingIterator final : public Iterator {
 public:
  explicit MergingIterator(std::vector<std::unique_ptr<Iterator>> children)
      : children_(std::move(children)) {}

  bool valid() const override { return current_ != nullptr; }

  void seek_to_first() override {
    for (auto& c : children_) c->seek_to_first();
    find_smallest();
  }

  void seek(std::string_view target) override {
    for (auto& c : children_) c->seek(target);
    find_smallest();
  }

  void next() override {
    // Advance every child sitting on the current key, so that older versions of this key
    // in other children are skipped.
    const std::string current_key(current_->key());
    for (auto& c : children_) {
      while (c->valid() && c->key() == current_key) c->next();
    }
    find_smallest();
  }

  std::string_view key() const override { return current_->key(); }
  std::string_view value() const override { return current_->value(); }
  uint64_t seq() const override { return current_->seq(); }
  ValueType type() const override { return current_->type(); }

  Status status() const override {
    for (const auto& c : children_) {
      Status s = c->status();
      if (!s.ok()) return s;
    }
    return Status::OK();
  }

 private:
  void find_smallest() {
    current_ = nullptr;
    for (auto& c : children_) {
      if (!c->valid()) continue;
      if (current_ == nullptr) {
        current_ = c.get();
        continue;
      }
      const int cmp = c->key().compare(current_->key());
      if (cmp < 0 || (cmp == 0 && c->seq() > current_->seq())) current_ = c.get();
    }
  }

  std::vector<std::unique_ptr<Iterator>> children_;
  Iterator* current_ = nullptr;
};

}  // namespace

std::unique_ptr<Iterator> new_merging_iterator(std::vector<std::unique_ptr<Iterator>> children) {
  return std::make_unique<MergingIterator>(std::move(children));
}

}  // namespace durablekv

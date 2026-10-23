#include "sstable.h"

#include <algorithm>
#include <utility>

#include "util/coding.h"
#include "util/crc32c.h"

namespace durablekv {

// ---------------------------------------------------------------- BlockBuilder

void BlockBuilder::reset() {
  buf_.clear();
  restarts_.assign(1, 0);
  counter_ = 0;
  counter_total_ = 0;
  last_key_.clear();
}

void BlockBuilder::add(std::string_view key, uint64_t tag, std::string_view value) {
  size_t shared = 0;
  if (counter_ < restart_interval_) {
    const size_t limit = std::min(last_key_.size(), key.size());
    while (shared < limit && last_key_[shared] == key[shared]) ++shared;
  } else {
    restarts_.push_back(static_cast<uint32_t>(buf_.size()));
    counter_ = 0;
  }
  const size_t unshared = key.size() - shared;
  put_varint64(&buf_, shared);
  put_varint64(&buf_, unshared);
  put_varint64(&buf_, value.size());
  put_fixed64(&buf_, tag);
  buf_.append(key.data() + shared, unshared);
  buf_.append(value.data(), value.size());

  last_key_.assign(key);
  ++counter_;
  ++counter_total_;
}

std::string_view BlockBuilder::finish() {
  for (uint32_t r : restarts_) put_fixed32(&buf_, r);
  put_fixed32(&buf_, static_cast<uint32_t>(restarts_.size()));
  return buf_;
}

// ---------------------------------------------------------------- Block

Status Block::parse(std::string contents, std::shared_ptr<const Block>* out) {
  if (contents.size() < 4) return Status::Corruption("block too small");
  const uint32_t n = decode_fixed32(contents.data() + contents.size() - 4);
  const uint64_t max_restarts = (contents.size() - 4) / 4;
  if (n == 0 || n > max_restarts) return Status::Corruption("bad restart count");
  auto block = std::shared_ptr<Block>(new Block());
  block->restart_offset_ = static_cast<uint32_t>(contents.size() - 4 - size_t{n} * 4);
  block->num_restarts_ = n;
  block->data_ = std::move(contents);
  for (uint32_t i = 0; i < n; ++i) {
    const uint32_t r = decode_fixed32(block->data_.data() + block->restart_offset_ + i * 4);
    if (r > block->restart_offset_) return Status::Corruption("restart point out of range");
  }
  *out = std::move(block);
  return Status::OK();
}

class BlockIterator final : public Iterator {
 public:
  explicit BlockIterator(std::shared_ptr<const Block> block)
      : block_(std::move(block)),
        entries_(block_->data_.data(), block_->restart_offset_),
        current_(block_->restart_offset_) {}

  bool valid() const override { return status_.ok() && current_ < entries_.size(); }

  void seek_to_first() override { seek_to_restart(0); }

  void seek(std::string_view target) override {
    // Binary search for the last restart point whose key is < target.
    uint32_t left = 0;
    uint32_t right = block_->num_restarts_ - 1;
    while (left < right) {
      const uint32_t mid = left + (right - left + 1) / 2;
      seek_to_restart(mid);
      if (!valid()) return;
      if (key() < target) {
        left = mid;
      } else {
        right = mid - 1;
      }
    }
    seek_to_restart(left);
    while (valid() && key() < target) next();
  }

  void next() override { parse_at(next_); }

  std::string_view key() const override { return key_; }
  std::string_view value() const override { return value_; }
  uint64_t seq() const override { return tag_ >> 8; }
  ValueType type() const override { return static_cast<ValueType>(tag_ & 0xff); }
  Status status() const override { return status_; }

 private:
  uint32_t restart_point(uint32_t i) const {
    return decode_fixed32(block_->data_.data() + block_->restart_offset_ + i * 4);
  }

  void seek_to_restart(uint32_t i) {
    key_.clear();
    parse_at(restart_point(i));
  }

  void corrupt(const char* what) {
    status_ = Status::Corruption(what);
    current_ = entries_.size();
  }

  // Decodes the entry at offset, building its key from the previous key's prefix.
  void parse_at(size_t offset) {
    current_ = offset;
    if (offset >= entries_.size()) {
      current_ = entries_.size();
      return;
    }
    std::string_view in = entries_.substr(offset);
    uint64_t shared = 0;
    uint64_t unshared = 0;
    uint64_t vlen = 0;
    uint64_t tag = 0;
    if (!get_varint64(&in, &shared) || !get_varint64(&in, &unshared) ||
        !get_varint64(&in, &vlen) || !get_fixed64(&in, &tag)) {
      return corrupt("bad block entry header");
    }
    if (shared > key_.size() || unshared > in.size() || vlen > in.size() - unshared) {
      return corrupt("bad block entry lengths");
    }
    if (!valid_value_type(static_cast<uint8_t>(tag & 0xff))) return corrupt("bad value type");
    key_.resize(static_cast<size_t>(shared));
    key_.append(in.data(), static_cast<size_t>(unshared));
    value_ = in.substr(static_cast<size_t>(unshared), static_cast<size_t>(vlen));
    tag_ = tag;
    next_ = static_cast<size_t>(value_.data() + value_.size() - entries_.data());
  }

  std::shared_ptr<const Block> block_;
  std::string_view entries_;
  size_t current_;
  size_t next_ = 0;
  std::string key_;
  std::string_view value_;
  uint64_t tag_ = 0;
  Status status_;
};

std::unique_ptr<Iterator> Block::new_iterator(std::shared_ptr<const Block> self) const {
  return std::make_unique<BlockIterator>(std::move(self));
}

// ---------------------------------------------------------------- TableBuilder

namespace {

void encode_block_handle(std::string* dst, const BlockHandle& h) {
  put_varint64(dst, h.offset);
  put_varint64(dst, h.size);
}

}  // namespace

bool decode_block_handle(std::string_view* input, BlockHandle* handle) {
  return get_varint64(input, &handle->offset) && get_varint64(input, &handle->size);
}

TableBuilder::TableBuilder(const TableOptions& options, File* file)
    : options_(options),
      file_(file),
      data_block_(options.restart_interval),
      index_block_(1),
      bloom_(options.bloom_bits_per_key) {}

Status TableBuilder::add(std::string_view key, uint64_t seq, ValueType type,
                         std::string_view value) {
  if (!status_.ok()) return status_;
  if (num_entries_ > 0 && key <= std::string_view(largest_)) {
    return status_ = Status::InvalidArgument("table keys must be strictly increasing");
  }
  if (num_entries_ == 0) smallest_.assign(key);
  largest_.assign(key);
  data_block_.add(key, pack_tag(seq, type), value);
  bloom_.add_key(key);
  ++num_entries_;
  if (data_block_.size_estimate() >= options_.block_size) status_ = flush_data_block();
  return status_;
}

Status TableBuilder::write_block(std::string_view contents, BlockHandle* handle) {
  handle->offset = offset_;
  handle->size = contents.size();
  char trailer[kBlockTrailerSize];
  encode_fixed32(trailer, crc32c::mask(crc32c::value(contents)));
  Status s = file_->append(contents);
  if (s.ok()) s = file_->append(std::string_view(trailer, sizeof(trailer)));
  if (s.ok()) offset_ += contents.size() + kBlockTrailerSize;
  return s;
}

Status TableBuilder::flush_data_block() {
  if (data_block_.empty()) return Status::OK();
  const std::string last_key(data_block_.last_key());
  BlockHandle handle;
  Status s = write_block(data_block_.finish(), &handle);
  if (!s.ok()) return s;
  data_block_.reset();
  std::string handle_encoding;
  encode_block_handle(&handle_encoding, handle);
  index_block_.add(last_key, 0, handle_encoding);
  return s;
}

Status TableBuilder::finish() {
  if (!status_.ok()) return status_;
  Status s = flush_data_block();

  BlockHandle filter_handle;
  if (s.ok()) s = write_block(bloom_.finish(), &filter_handle);

  BlockHandle index_handle;
  if (s.ok()) s = write_block(index_block_.finish(), &index_handle);

  if (s.ok()) {
    std::string footer;
    put_fixed64(&footer, index_handle.offset);
    put_fixed64(&footer, index_handle.size);
    put_fixed64(&footer, filter_handle.offset);
    put_fixed64(&footer, filter_handle.size);
    put_fixed64(&footer, num_entries_);
    put_fixed32(&footer, crc32c::mask(crc32c::value(footer)));
    put_fixed64(&footer, kTableMagic);
    s = file_->append(footer);
    if (s.ok()) offset_ += footer.size();
  }
  return status_ = s;
}

// ---------------------------------------------------------------- Table

namespace {

Status read_checked(const File& file, const BlockHandle& h, std::string* out) {
  Status s = file.read_at(h.offset, static_cast<size_t>(h.size) + kBlockTrailerSize, out);
  if (!s.ok()) return s;
  const uint32_t expected = crc32c::unmask(decode_fixed32(out->data() + h.size));
  out->resize(static_cast<size_t>(h.size));
  if (crc32c::value(*out) != expected) {
    return Status::Corruption("block checksum mismatch at offset " + std::to_string(h.offset) +
                              " in " + file.path().string());
  }
  return Status::OK();
}

}  // namespace

Status Table::open(const fs::path& path, uint64_t file_no, BlockCache* cache,
                   TableCounters* counters, std::shared_ptr<Table>* out) {
  auto t = std::shared_ptr<Table>(new Table());
  t->file_no_ = file_no;
  t->cache_ = cache;
  t->counters_ = counters;
  Status s = File::open(path, File::Mode::kRead, &t->file_);
  uint64_t size = 0;
  if (s.ok()) s = t->file_.size(&size);
  if (!s.ok()) return s;
  if (size < kFooterSize) return Status::Corruption("table too small: " + path.string());

  std::string footer;
  s = t->file_.read_at(size - kFooterSize, kFooterSize, &footer);
  if (!s.ok()) return s;
  if (decode_fixed64(footer.data() + 44) != kTableMagic) {
    return Status::Corruption("bad table magic: " + path.string());
  }
  if (crc32c::unmask(decode_fixed32(footer.data() + 40)) !=
      crc32c::value(std::string_view(footer.data(), 40))) {
    return Status::Corruption("table footer checksum mismatch: " + path.string());
  }
  const BlockHandle index_handle{decode_fixed64(footer.data()), decode_fixed64(footer.data() + 8)};
  const BlockHandle filter_handle{decode_fixed64(footer.data() + 16),
                                  decode_fixed64(footer.data() + 24)};
  t->num_entries_ = decode_fixed64(footer.data() + 32);
  const uint64_t body = size - kFooterSize;
  for (const BlockHandle& h : {index_handle, filter_handle}) {
    if (h.offset > body || h.size > body - h.offset ||
        h.offset + h.size + kBlockTrailerSize > body) {
      return Status::Corruption("table block handle out of range: " + path.string());
    }
  }

  std::string index_contents;
  s = read_checked(t->file_, index_handle, &index_contents);
  if (s.ok()) s = Block::parse(std::move(index_contents), &t->index_);
  if (s.ok()) s = read_checked(t->file_, filter_handle, &t->filter_);
  if (s.ok()) *out = std::move(t);
  return s;
}

Status Table::read_block(const BlockHandle& handle, std::shared_ptr<const Block>* out) const {
  const CacheKey key{file_no_, handle.offset};
  if (cache_ != nullptr) {
    if (auto cached = cache_->lookup(key)) {
      if (counters_ != nullptr) ++counters_->block_cache_hits;
      *out = std::move(cached);
      return Status::OK();
    }
  }
  std::string contents;
  Status s = read_checked(file_, handle, &contents);
  if (s.ok()) s = Block::parse(std::move(contents), out);
  if (!s.ok()) return s;
  if (counters_ != nullptr) ++counters_->block_reads;
  if (cache_ != nullptr) cache_->insert(key, *out, (*out)->charge());
  return s;
}

Status Table::get(std::string_view key, LookupResult* result, std::string* value) const {
  *result = LookupResult::kNotFound;
  if (!filter_.empty()) {
    if (counters_ != nullptr) ++counters_->bloom_checks;
    if (!bloom_may_contain(filter_, key)) {
      if (counters_ != nullptr) ++counters_->bloom_negatives;
      return Status::OK();
    }
  }
  auto index_it = index_->new_iterator(index_);
  index_it->seek(key);
  if (!index_it->valid()) return index_it->status();

  std::string_view handle_encoding = index_it->value();
  BlockHandle handle;
  if (!decode_block_handle(&handle_encoding, &handle)) {
    return Status::Corruption("bad index entry in table " + std::to_string(file_no_));
  }
  std::shared_ptr<const Block> block;
  Status s = read_block(handle, &block);
  if (!s.ok()) return s;
  auto it = block->new_iterator(block);
  it->seek(key);
  if (!it->valid()) return it->status();
  if (it->key() == key) {
    if (it->type() == ValueType::kDeletion) {
      *result = LookupResult::kDeleted;
    } else {
      *result = LookupResult::kFound;
      value->assign(it->value());
    }
  }
  return Status::OK();
}

namespace {

// Two-level iterator: walks the index block and opens each data block lazily.
class TableIterator final : public Iterator {
 public:
  explicit TableIterator(std::shared_ptr<const Table> table, std::shared_ptr<const Block> index)
      : table_(std::move(table)), index_it_(index->new_iterator(index)) {}

  bool valid() const override { return data_it_ != nullptr && data_it_->valid(); }

  void seek_to_first() override {
    index_it_->seek_to_first();
    load_data_block();
    if (data_it_ != nullptr) data_it_->seek_to_first();
    skip_empty_blocks();
  }

  void seek(std::string_view target) override {
    index_it_->seek(target);
    load_data_block();
    if (data_it_ != nullptr) data_it_->seek(target);
    skip_empty_blocks();
  }

  void next() override {
    data_it_->next();
    skip_empty_blocks();
  }

  std::string_view key() const override { return data_it_->key(); }
  std::string_view value() const override { return data_it_->value(); }
  uint64_t seq() const override { return data_it_->seq(); }
  ValueType type() const override { return data_it_->type(); }

  Status status() const override {
    if (!status_.ok()) return status_;
    if (Status s = index_it_->status(); !s.ok()) return s;
    if (data_it_ != nullptr) return data_it_->status();
    return Status::OK();
  }

 private:
  void load_data_block() {
    data_it_.reset();
    if (!index_it_->valid()) return;
    std::string_view enc = index_it_->value();
    BlockHandle handle;
    if (!decode_block_handle(&enc, &handle)) {
      status_ = Status::Corruption("bad index entry");
      return;
    }
    std::shared_ptr<const Block> block;
    status_ = table_->read_block(handle, &block);
    if (status_.ok()) data_it_ = block->new_iterator(block);
  }

  void skip_empty_blocks() {
    while (data_it_ == nullptr || !data_it_->valid()) {
      if (!status_.ok()) return;
      if (data_it_ != nullptr && !data_it_->status().ok()) return;
      if (!index_it_->valid()) {
        data_it_.reset();
        return;
      }
      index_it_->next();
      load_data_block();
      if (data_it_ != nullptr) data_it_->seek_to_first();
    }
  }

  std::shared_ptr<const Table> table_;
  std::unique_ptr<Iterator> index_it_;
  std::unique_ptr<Iterator> data_it_;
  Status status_;
};

}  // namespace

std::unique_ptr<Iterator> Table::new_iterator() const {
  return std::make_unique<TableIterator>(shared_from_this(), index_);
}

}  // namespace durablekv

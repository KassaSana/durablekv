// Sorted String Table: an immutable, sorted, checksummed on-disk run of entries.
//
// File layout:
//
//   [data block 0][crc] ... [data block n][crc] [filter][crc] [index block][crc] [footer]
//
// Data block (~4 KiB): entries with prefix compression against the previous key, plus a
// restart point every 16 entries where the full key is stored, so a lookup can binary
// search restarts and then scan at most 16 entries:
//
//   entry   := shared:varint unshared:varint vlen:varint tag:fixed64 key_delta value
//   trailer := restart_offset:fixed32 * n, n:fixed32
//
// tag = seq << 8 | type. Index block: same format, one entry per data block, key = last
// key in that block, value = varint offset + varint size. Filter: one Bloom filter over
// every key in the file. Every block is followed by its masked CRC32C.
//
// Footer (52 bytes): index offset/size, filter offset/size, entry count (fixed64 each),
// masked CRC32C of those 40 bytes, magic.
#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "bloom.h"
#include "cache.h"
#include "durablekv/status.h"
#include "format.h"
#include "iterator.h"
#include "memtable.h"
#include "storage/file.h"

namespace durablekv {

constexpr uint64_t kTableMagic = 0x4b454c4241525544ull;  // "DURABLEK"
constexpr size_t kFooterSize = 5 * 8 + 4 + 8;
constexpr size_t kBlockTrailerSize = 4;

struct BlockHandle {
  uint64_t offset = 0;
  uint64_t size = 0;  // excludes the CRC trailer
};

class BlockBuilder {
 public:
  explicit BlockBuilder(int restart_interval) : restart_interval_(restart_interval) { reset(); }

  // Keys must be added in strictly increasing order.
  void add(std::string_view key, uint64_t tag, std::string_view value);
  std::string_view finish();
  void reset();

  size_t size_estimate() const { return buf_.size() + restarts_.size() * 4 + 4; }
  bool empty() const { return counter_total_ == 0; }
  std::string_view last_key() const { return last_key_; }

 private:
  int restart_interval_;
  std::string buf_;
  std::vector<uint32_t> restarts_;
  int counter_ = 0;
  uint64_t counter_total_ = 0;
  std::string last_key_;
};

// Immutable parsed block. Shared between the cache and any open iterators.
class Block {
 public:
  // Validates the restart array; returns Corruption if the block is malformed.
  static Status parse(std::string contents, std::shared_ptr<const Block>* out);

  size_t charge() const { return data_.size(); }
  std::unique_ptr<Iterator> new_iterator(std::shared_ptr<const Block> self) const;

 private:
  std::string data_;
  uint32_t restart_offset_ = 0;
  uint32_t num_restarts_ = 0;
  friend class BlockIterator;
};

using BlockCache = LruCache<Block>;

struct TableOptions {
  size_t block_size = 4096;
  int bloom_bits_per_key = 10;
  int restart_interval = 16;
};

// Counters updated by table reads. The owner serialises access.
struct TableCounters {
  uint64_t bloom_checks = 0;
  uint64_t bloom_negatives = 0;  // lookups answered by the filter without touching disk
  uint64_t block_reads = 0;      // data blocks read from the file
  uint64_t block_cache_hits = 0;
};

// Streams sorted entries into a table file. Does not sync: the caller decides when the
// file must be durable (before it is published in the manifest).
class TableBuilder {
 public:
  TableBuilder(const TableOptions& options, File* file);

  // Keys must be strictly increasing.
  Status add(std::string_view key, uint64_t seq, ValueType type, std::string_view value);
  Status finish();

  uint64_t num_entries() const { return num_entries_; }
  uint64_t file_size() const { return offset_; }
  // Estimated final size, used to split compaction output.
  uint64_t size_estimate() const { return offset_ + data_block_.size_estimate(); }
  const std::string& smallest() const { return smallest_; }
  const std::string& largest() const { return largest_; }

 private:
  Status flush_data_block();
  Status write_block(std::string_view contents, BlockHandle* handle);

  TableOptions options_;
  File* file_;
  BlockBuilder data_block_;
  BlockBuilder index_block_;
  BloomFilterBuilder bloom_;
  uint64_t offset_ = 0;
  uint64_t num_entries_ = 0;
  std::string smallest_;
  std::string largest_;
  Status status_;
};

// Read side of an SSTable. The index block and Bloom filter stay in memory; data blocks
// are read on demand through the shared block cache.
class Table : public std::enable_shared_from_this<Table> {
 public:
  static Status open(const fs::path& path, uint64_t file_no, BlockCache* cache,
                     TableCounters* counters, std::shared_ptr<Table>* out);

  // Point lookup. kDeleted means this table holds a tombstone for the key.
  Status get(std::string_view key, LookupResult* result, std::string* value) const;

  // The iterator keeps the table alive.
  std::unique_ptr<Iterator> new_iterator() const;

  uint64_t file_no() const { return file_no_; }
  uint64_t num_entries() const { return num_entries_; }

  Status read_block(const BlockHandle& handle, std::shared_ptr<const Block>* out) const;

 private:
  Table() = default;

  File file_;
  uint64_t file_no_ = 0;
  uint64_t num_entries_ = 0;
  std::shared_ptr<const Block> index_;
  std::string filter_;
  BlockCache* cache_ = nullptr;
  TableCounters* counters_ = nullptr;
};

bool decode_block_handle(std::string_view* input, BlockHandle* handle);

}  // namespace durablekv

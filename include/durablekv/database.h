// DurableKV: an embedded, crash-safe key-value store built as a log-structured merge tree.
//
//   durablekv::Database db("./data");
//   db.put("k", "v");
//   std::optional<std::string> v = db.get("k");
//   db.remove("k");
//
// Guarantee: once put() or remove() returns OK with sync_writes enabled, the write is in
// the write-ahead log and fdatasync has returned, so it survives a process crash. Every
// on-disk structure is checksummed, and recovery never surfaces a torn or corrupt record.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "durablekv/status.h"

namespace durablekv {

struct Options {
  // fdatasync the WAL before acknowledging each write. Turning this off trades the
  // crash guarantee for throughput: acknowledged writes may then be lost on a crash.
  bool sync_writes = true;
  bool create_if_missing = true;

  // When true, open() fails if the WAL contains any unreadable bytes instead of
  // treating them as a torn tail and discarding them.
  bool strict_wal_recovery = false;

  size_t memtable_bytes = 4 << 20;      // flush the memtable to L0 past this size
  size_t block_size = 4096;             // SSTable data block size
  int bloom_bits_per_key = 10;          // 0 disables Bloom filters
  size_t block_cache_bytes = 8 << 20;   // 0 disables the block cache
  int l0_compaction_trigger = 4;        // compact L0 into L1 at this many files
  uint64_t l1_target_bytes = 10 << 20;  // target size of L1; deeper levels grow by:
  int level_size_multiplier = 10;
  uint64_t target_file_bytes = 2 << 20;  // split compaction output at this size

  // If non-empty, flushes, compactions and opens append one JSON line each to this file
  // (for tools/durablekv_inspect). Best effort and off the commit path; costs one
  // branch per event when empty. Never touches put/get.
  std::string event_log_path;
};

struct Stats {
  uint64_t puts = 0;
  uint64_t deletes = 0;
  uint64_t gets = 0;
  uint64_t user_bytes_written = 0;  // key + value bytes passed to put/remove
  uint64_t wal_bytes_written = 0;
  uint64_t flush_bytes_written = 0;
  uint64_t compaction_bytes_written = 0;
  uint64_t compaction_bytes_read = 0;
  uint64_t flushes = 0;
  uint64_t compactions = 0;
  uint64_t trivial_moves = 0;
  uint64_t bloom_checks = 0;
  uint64_t bloom_negatives = 0;
  uint64_t block_reads = 0;
  uint64_t block_cache_hits = 0;
  uint64_t wal_records_recovered = 0;
  uint64_t wal_bytes_discarded = 0;  // torn-tail bytes dropped during recovery
  std::array<int, 7> files_per_level{};
  std::array<uint64_t, 7> bytes_per_level{};

  // Bytes written to disk per byte of user data.
  double write_amplification() const {
    if (user_bytes_written == 0) return 0.0;
    return static_cast<double>(wal_bytes_written + flush_bytes_written +
                               compaction_bytes_written) /
           static_cast<double>(user_bytes_written);
  }
};

class Database {
 public:
  // Opens (or creates) the database in dir. Takes an exclusive lock on the directory.
  static Status open(const std::filesystem::path& dir, const Options& options,
                     std::unique_ptr<Database>* out);

  // Convenience form: throws durablekv::Error if the database cannot be opened.
  explicit Database(const std::filesystem::path& dir, const Options& options = Options());

  ~Database();
  Database(const Database&) = delete;
  Database& operator=(const Database&) = delete;

  Status put(std::string_view key, std::string_view value);
  Status remove(std::string_view key);

  // Returns NotFound if the key is absent or deleted.
  Status get(std::string_view key, std::string* value);
  // Returns nullopt if absent; throws durablekv::Error on I/O error or corruption.
  std::optional<std::string> get(std::string_view key);

  // Live key/value pairs with start <= key < end, in key order. An empty end means
  // "to the last key". Stops after limit pairs.
  Status scan(std::string_view start, std::string_view end,
              std::vector<std::pair<std::string, std::string>>* out,
              size_t limit = static_cast<size_t>(-1));

  // Writes the memtable to an SSTable now.
  Status flush();
  // Flushes, then merges every table into the bottom level, dropping tombstones and
  // shadowed versions.
  Status compact();

  Stats stats() const;

 private:
  struct Impl;
  Database() = default;
  std::unique_ptr<Impl> impl_;
};

}  // namespace durablekv

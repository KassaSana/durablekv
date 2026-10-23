#include "durablekv/database.h"

#include <algorithm>
#include <charconv>
#include <mutex>
#include <set>
#include <unordered_map>

#include "compaction.h"
#include "events.h"
#include "memtable.h"
#include "sstable.h"
#include "storage/file.h"
#include "util/crash_point.h"
#include "version.h"
#include "wal.h"

namespace durablekv {
namespace {

struct TableRef {
  FileMeta meta;
  std::shared_ptr<Table> table;
};

// Concatenates the tables of one sorted, non-overlapping level and opens each table's
// iterator only when the scan reaches it.
class LevelIterator final : public Iterator {
 public:
  explicit LevelIterator(std::vector<TableRef> files) : files_(std::move(files)) {}

  bool valid() const override { return it_ != nullptr && it_->valid(); }

  void seek_to_first() override {
    open(0);
    if (it_ != nullptr) it_->seek_to_first();
    skip_forward();
  }

  void seek(std::string_view target) override {
    auto f = std::lower_bound(
        files_.begin(), files_.end(), target,
        [](const TableRef& t, std::string_view k) { return std::string_view(t.meta.largest) < k; });
    open(static_cast<size_t>(f - files_.begin()));
    if (it_ != nullptr) it_->seek(target);
    skip_forward();
  }

  void next() override {
    it_->next();
    skip_forward();
  }

  std::string_view key() const override { return it_->key(); }
  std::string_view value() const override { return it_->value(); }
  uint64_t seq() const override { return it_->seq(); }
  ValueType type() const override { return it_->type(); }
  Status status() const override { return it_ != nullptr ? it_->status() : Status::OK(); }

 private:
  void open(size_t idx) {
    idx_ = idx;
    it_ = idx < files_.size() ? files_[idx].table->new_iterator() : nullptr;
  }

  void skip_forward() {
    while (it_ != nullptr && !it_->valid()) {
      if (!it_->status().ok()) return;
      open(idx_ + 1);
      if (it_ != nullptr) it_->seek_to_first();
    }
  }

  std::vector<TableRef> files_;
  size_t idx_ = 0;
  std::unique_ptr<Iterator> it_;
};

// Parses "000123.sst" style names. Returns false for anything else.
bool parse_file_name(const std::string& name, uint64_t* number, std::string* ext) {
  const auto dot = name.find('.');
  if (dot == std::string::npos || dot == 0) return false;
  const char* begin = name.data();
  const char* end = name.data() + dot;
  auto [ptr, ec] = std::from_chars(begin, end, *number);
  if (ec != std::errc() || ptr != end) return false;
  *ext = name.substr(dot + 1);
  return true;
}

}  // namespace

struct Database::Impl {
  Impl(std::filesystem::path d, const Options& o)
      : dir(std::move(d)), options(o), cache(o.block_cache_bytes) {
    table_options.block_size = o.block_size;
    table_options.bloom_bits_per_key = o.bloom_bits_per_key;
    compaction_config.l0_trigger = std::max(1, o.l0_compaction_trigger);
    compaction_config.l1_target_bytes = std::max<uint64_t>(1, o.l1_target_bytes);
    compaction_config.multiplier = std::max(2, o.level_size_multiplier);
  }

  ~Impl() {
    if (wal_open) (void)wal.sync();  // matters only when sync_writes is off
  }

  Status open();
  Status write(ValueType type, std::string_view key, std::string_view value);
  Status get(std::string_view key, std::string* value);
  Status scan(std::string_view start, std::string_view end,
              std::vector<std::pair<std::string, std::string>>* out, size_t limit);

  Status flush_memtable();
  Status maybe_compact();
  Status run_compaction(const CompactionPlan& plan);
  Status write_table(Iterator* it, bool drop_tombstones, uint64_t max_bytes,
                     std::vector<FileMeta>* outputs, uint64_t* bytes_written);
  Status open_table(const FileMeta& meta);
  Status switch_to_new_wal(VersionState* next);
  void delete_obsolete_wals();
  std::unique_ptr<Iterator> new_db_iterator();
  Stats collect_stats() const;

  const std::filesystem::path dir;
  const Options options;
  TableOptions table_options;
  CompactionConfig compaction_config;
  CompactPointers compact_pointers;

  mutable std::mutex mu;
  FileLock lock;
  VersionState state;  // last committed state, plus next_file_no allocations
  uint64_t last_seq = 0;
  MemTable mem;
  WalWriter wal;
  bool wal_open = false;
  std::vector<uint64_t> live_wals;  // WAL numbers that still back unflushed data
  std::unordered_map<uint64_t, std::shared_ptr<Table>> tables;
  BlockCache cache;
  TableCounters counters;
  std::unique_ptr<EventLog> events;  // null unless Options::event_log_path is set
  Stats stats;
  Status bg_error;  // sticky: once a write path I/O fails, the database is read-only
};

// ---------------------------------------------------------------- recovery

Status Database::Impl::open() {
  std::error_code ec;
  if (!std::filesystem::exists(dir, ec)) {
    if (!options.create_if_missing) return Status::NotFound("database does not exist: " + dir.string());
    std::filesystem::create_directories(dir, ec);
    if (ec) return Status::IOError("create " + dir.string() + ": " + ec.message());
  }
  Status s = FileLock::acquire(dir / "LOCK", &lock);
  if (!s.ok()) return s;
  events = EventLog::open(options.event_log_path);

  bool exists = false;
  s = read_manifest(dir, &state, &exists);
  if (!s.ok()) return s;

  std::set<uint64_t> live_tables;
  for (const auto& level : state.levels) {
    for (const FileMeta& f : level) live_tables.insert(f.number);
  }

  // Scan the directory: collect WALs to replay, delete leftovers from interrupted work.
  std::vector<uint64_t> wals;
  uint64_t max_seen = 0;
  for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
    const std::string name = entry.path().filename().string();
    if (name.ends_with(".tmp")) {
      (void)remove_file(entry.path());
      continue;
    }
    uint64_t number = 0;
    std::string ext;
    if (!parse_file_name(name, &number, &ext)) continue;
    max_seen = std::max(max_seen, number);
    if (ext == "wal") {
      if (number >= state.log_no) {
        wals.push_back(number);
      } else {
        (void)remove_file(entry.path());
      }
    } else if (ext == "sst" && live_tables.count(number) == 0) {
      // Written by a flush or compaction that crashed before its manifest commit.
      (void)remove_file(entry.path());
    }
  }
  if (ec) return Status::IOError("list " + dir.string() + ": " + ec.message());
  // Never reuse a number that is still on disk, even if the manifest predates it.
  state.next_file_no = std::max(state.next_file_no, max_seen + 1);

  for (const auto& level : state.levels) {
    for (const FileMeta& f : level) {
      s = open_table(f);
      if (!s.ok()) return s;
    }
  }

  // Replay WALs oldest first. Each record is re-applied to the memtable.
  std::sort(wals.begin(), wals.end());
  last_seq = state.last_seq;
  for (uint64_t number : wals) {
    WalReplayStats rs;
    s = replay_wal(
        wal_path(dir, number),
        [&](const WalRecord& r) {
          mem.add(r.seq, r.type, r.key, r.value);
          last_seq = std::max(last_seq, r.seq);
          return Status::OK();
        },
        &rs);
    if (!s.ok()) return s;
    stats.wal_records_recovered += rs.records;
    stats.wal_bytes_discarded += rs.file_bytes - rs.valid_bytes;
    if (!rs.stop_reason.empty() && options.strict_wal_recovery) {
      return Status::Corruption("WAL " + std::to_string(number) + ": " + rs.stop_reason +
                                " at offset " + std::to_string(rs.valid_bytes));
    }
  }
  live_wals = wals;
  if (events != nullptr) {
    events->emit("open", {{"wal_records_recovered", std::to_string(stats.wal_records_recovered)},
                          {"wal_bytes_discarded", std::to_string(stats.wal_bytes_discarded)},
                          {"tables", std::to_string(tables.size())}});
  }

  // Persist recovered data as an L0 table and start a fresh WAL, so no new record is
  // ever appended behind a torn tail.
  if (!mem.empty()) return flush_memtable();
  VersionState next = state;
  s = switch_to_new_wal(&next);
  if (!s.ok()) return s;
  s = write_manifest(dir, next);
  if (!s.ok()) return s;
  state = std::move(next);
  delete_obsolete_wals();
  return Status::OK();
}

Status Database::Impl::open_table(const FileMeta& meta) {
  std::shared_ptr<Table> t;
  Status s = Table::open(table_path(dir, meta.number), meta.number, &cache, &counters, &t);
  if (s.is_not_found()) {
    return Status::Corruption("manifest references missing table " + std::to_string(meta.number));
  }
  if (s.ok()) tables[meta.number] = std::move(t);
  return s;
}

Status Database::Impl::switch_to_new_wal(VersionState* next) {
  const uint64_t number = state.next_file_no++;
  next->next_file_no = state.next_file_no;
  WalWriter w;
  Status s = WalWriter::create(wal_path(dir, number), options.sync_writes, &w);
  if (!s.ok()) return s;
  if (wal_open) {
    stats.wal_bytes_written += wal.bytes_written();
    (void)wal.close();
  }
  wal = std::move(w);
  wal_open = true;
  live_wals.push_back(number);
  next->log_no = number;
  return s;
}

// Called after a manifest commit: WALs below log_no are fully captured in tables.
void Database::Impl::delete_obsolete_wals() {
  std::vector<uint64_t> keep;
  for (uint64_t n : live_wals) {
    if (n < state.log_no) {
      (void)remove_file(wal_path(dir, n));
    } else {
      keep.push_back(n);
    }
  }
  live_wals = std::move(keep);
}

// ---------------------------------------------------------------- writes

Status Database::Impl::write(ValueType type, std::string_view key, std::string_view value) {
  if (key.size() > kMaxKeySize) return Status::InvalidArgument("key too large");
  if (value.size() > kMaxValueSize) return Status::InvalidArgument("value too large");
  std::lock_guard<std::mutex> guard(mu);
  if (!bg_error.ok()) return bg_error;
  if (last_seq >= kMaxSequence) return Status::InvalidArgument("sequence space exhausted");

  const uint64_t seq = last_seq + 1;
  // Durability point: the record is in the log (and fdatasync'd) before we touch
  // anything a reader can see.
  Status s = wal.add(seq, type, key, value);
  if (!s.ok()) {
    bg_error = s;
    return s;
  }
  last_seq = seq;
  mem.add(seq, type, key, value);
  stats.user_bytes_written += key.size() + value.size();
  (type == ValueType::kValue ? stats.puts : stats.deletes)++;

  if (mem.approximate_bytes() >= options.memtable_bytes) {
    s = flush_memtable();
    if (!s.ok()) bg_error = s;
  }
  return s;
}

Status Database::Impl::write_table(Iterator* it, bool drop_tombstones, uint64_t max_bytes,
                                   std::vector<FileMeta>* outputs, uint64_t* bytes_written) {
  File file;
  std::unique_ptr<TableBuilder> builder;
  FileMeta meta;

  auto finish_output = [&]() -> Status {
    Status s = builder->finish();
    if (s.ok()) s = file.sync();
    if (s.ok()) s = file.close();
    if (!s.ok()) return s;
    meta.size = builder->file_size();
    meta.entries = builder->num_entries();
    meta.smallest = builder->smallest();
    meta.largest = builder->largest();
    *bytes_written += meta.size;
    outputs->push_back(meta);
    builder.reset();
    return s;
  };

  Status s;
  for (it->seek_to_first(); it->valid(); it->next()) {
    if (drop_tombstones && it->type() == ValueType::kDeletion) continue;
    if (builder == nullptr) {
      meta = FileMeta{};
      meta.number = state.next_file_no++;
      s = File::open(table_path(dir, meta.number), File::Mode::kTruncate, &file);
      if (!s.ok()) return s;
      builder = std::make_unique<TableBuilder>(table_options, &file);
    }
    s = builder->add(it->key(), it->seq(), it->type(), it->value());
    if (!s.ok()) return s;
    if (builder->size_estimate() >= max_bytes) {
      s = finish_output();
      if (!s.ok()) return s;
    }
  }
  s = it->status();
  if (s.ok() && builder != nullptr) s = finish_output();
  // New table files must have durable directory entries before the manifest names them.
  if (s.ok() && !outputs->empty()) s = sync_dir(dir);
  return s;
}

Status Database::Impl::flush_memtable() {
  const Stopwatch timer;
  const size_t mem_entries = mem.entries();
  const size_t mem_bytes = mem.approximate_bytes();
  std::vector<FileMeta> outputs;
  uint64_t bytes = 0;
  auto it = mem.new_iterator();
  // Tombstones must survive a flush: they shadow older versions in deeper levels.
  Status s = write_table(it.get(), /*drop_tombstones=*/false, UINT64_MAX, &outputs, &bytes);
  if (!s.ok()) return s;
  crash_point("flush:after_table");

  VersionState next = state;
  s = switch_to_new_wal(&next);
  if (!s.ok()) return s;
  crash_point("flush:after_new_wal");

  next.levels[0].insert(next.levels[0].end(), outputs.begin(), outputs.end());
  next.last_seq = last_seq;
  s = write_manifest(dir, next);  // commit point
  if (!s.ok()) return s;
  crash_point("flush:after_manifest");

  state = std::move(next);
  for (const FileMeta& f : outputs) {
    s = open_table(f);
    if (!s.ok()) return s;
  }
  delete_obsolete_wals();
  mem = MemTable();
  stats.flushes++;
  stats.flush_bytes_written += bytes;
  if (events != nullptr) {
    std::vector<uint64_t> numbers;
    for (const FileMeta& f : outputs) numbers.push_back(f.number);
    events->emit("flush", {{"files", json_array(numbers)},
                           {"entries", std::to_string(mem_entries)},
                           {"mem_bytes", std::to_string(mem_bytes)},
                           {"bytes", std::to_string(bytes)},
                           {"ms", std::to_string(timer.millis())}});
  }
  return maybe_compact();
}

// ---------------------------------------------------------------- compaction

Status Database::Impl::maybe_compact() {
  while (auto plan = pick_compaction(state, compaction_config, &compact_pointers)) {
    Status s = run_compaction(*plan);
    if (!s.ok()) return s;
  }
  return Status::OK();
}

Status Database::Impl::run_compaction(const CompactionPlan& plan) {
  const Stopwatch timer;
  VersionState next = state;
  std::vector<FileMeta> outputs;

  // Emits the compaction event: inputs per level, outputs, byte counts.
  auto log_compaction = [&](uint64_t out_bytes, bool trivial) {
    if (events == nullptr) return;
    std::string inputs = "[";
    for (int level = 0; level < kNumLevels; ++level) {
      const auto& files = plan.inputs[static_cast<size_t>(level)];
      if (files.empty()) continue;
      std::vector<uint64_t> numbers;
      for (const FileMeta& f : files) numbers.push_back(f.number);
      if (inputs.size() > 1) inputs += ",";
      inputs += "{\"level\":" + std::to_string(level) + ",\"files\":" + json_array(numbers) + "}";
    }
    inputs += "]";
    std::vector<uint64_t> out_numbers;
    for (const FileMeta& f : outputs) out_numbers.push_back(f.number);
    events->emit("compaction", {{"output_level", std::to_string(plan.output_level)},
                                {"inputs", inputs},
                                {"outputs", json_array(out_numbers)},
                                {"in_bytes", std::to_string(plan.input_bytes())},
                                {"out_bytes", std::to_string(out_bytes)},
                                {"trivial", trivial ? "true" : "false"},
                                {"drop_tombstones", plan.drop_tombstones ? "true" : "false"},
                                {"ms", std::to_string(timer.millis())}});
  };

  if (plan.trivial_move) {
    outputs = plan.inputs[static_cast<size_t>(plan.source_level)];
    apply_compaction(&next, plan, outputs);
    Status s = write_manifest(dir, next);
    if (!s.ok()) return s;
    state = std::move(next);
    stats.trivial_moves++;
    log_compaction(0, true);
    return s;
  }

  std::vector<std::unique_ptr<Iterator>> children;
  for (int level = 0; level < kNumLevels; ++level) {
    const auto& files = plan.inputs[static_cast<size_t>(level)];
    if (files.empty()) continue;
    if (level == 0) {
      for (const FileMeta& f : files) children.push_back(tables.at(f.number)->new_iterator());
    } else {
      std::vector<TableRef> refs;
      for (const FileMeta& f : files) refs.push_back({f, tables.at(f.number)});
      children.push_back(std::make_unique<LevelIterator>(std::move(refs)));
    }
  }
  auto merged = new_merging_iterator(std::move(children));

  uint64_t bytes = 0;
  Status s = write_table(merged.get(), plan.drop_tombstones, options.target_file_bytes, &outputs,
                         &bytes);
  if (!s.ok()) return s;
  crash_point("compaction:after_tables");

  apply_compaction(&next, plan, outputs);
  next.next_file_no = state.next_file_no;
  s = write_manifest(dir, next);  // commit point
  if (!s.ok()) return s;
  crash_point("compaction:after_manifest");

  state = std::move(next);
  for (const FileMeta& f : outputs) {
    s = open_table(f);
    if (!s.ok()) return s;
  }
  // The inputs are now unreachable. Open iterators keep their Table (and fd) alive, and
  // unlink only removes the name, so in-flight reads are unaffected.
  for (const auto& level : plan.inputs) {
    for (const FileMeta& f : level) {
      tables.erase(f.number);
      (void)remove_file(table_path(dir, f.number));
    }
  }
  stats.compactions++;
  stats.compaction_bytes_written += bytes;
  stats.compaction_bytes_read += plan.input_bytes();
  log_compaction(bytes, false);
  return s;
}

// ---------------------------------------------------------------- reads

Status Database::Impl::get(std::string_view key, std::string* value) {
  std::lock_guard<std::mutex> guard(mu);
  stats.gets++;
  switch (mem.get(key, value)) {
    case LookupResult::kFound: return Status::OK();
    case LookupResult::kDeleted: return Status::NotFound();
    case LookupResult::kNotFound: break;
  }

  auto check = [&](const FileMeta& f, bool* done) -> Status {
    if (key < std::string_view(f.smallest) || key > std::string_view(f.largest)) return Status::OK();
    LookupResult r = LookupResult::kNotFound;
    Status s = tables.at(f.number)->get(key, &r, value);
    if (!s.ok()) {
      *done = true;
      return s;
    }
    if (r == LookupResult::kFound) {
      *done = true;
      return Status::OK();
    }
    if (r == LookupResult::kDeleted) {
      *done = true;
      return Status::NotFound();
    }
    return Status::OK();
  };

  // L0 files may overlap: newest (highest number) first.
  std::vector<const FileMeta*> l0;
  for (const FileMeta& f : state.levels[0]) l0.push_back(&f);
  std::sort(l0.begin(), l0.end(),
            [](const FileMeta* a, const FileMeta* b) { return a->number > b->number; });
  for (const FileMeta* f : l0) {
    bool done = false;
    Status s = check(*f, &done);
    if (done) return s;
  }

  // Deeper levels: at most one file per level can contain the key.
  for (int level = 1; level < kNumLevels; ++level) {
    const auto& files = state.levels[static_cast<size_t>(level)];
    auto f = std::lower_bound(files.begin(), files.end(), key,
                              [](const FileMeta& m, std::string_view k) {
                                return std::string_view(m.largest) < k;
                              });
    if (f == files.end()) continue;
    bool done = false;
    Status s = check(*f, &done);
    if (done) return s;
  }
  return Status::NotFound();
}

std::unique_ptr<Iterator> Database::Impl::new_db_iterator() {
  std::vector<std::unique_ptr<Iterator>> children;
  children.push_back(mem.new_iterator());
  for (const FileMeta& f : state.levels[0]) {
    children.push_back(tables.at(f.number)->new_iterator());
  }
  for (int level = 1; level < kNumLevels; ++level) {
    const auto& files = state.levels[static_cast<size_t>(level)];
    if (files.empty()) continue;
    std::vector<TableRef> refs;
    for (const FileMeta& f : files) refs.push_back({f, tables.at(f.number)});
    children.push_back(std::make_unique<LevelIterator>(std::move(refs)));
  }
  return new_merging_iterator(std::move(children));
}

Status Database::Impl::scan(std::string_view start, std::string_view end,
                            std::vector<std::pair<std::string, std::string>>* out,
                            size_t limit) {
  std::lock_guard<std::mutex> guard(mu);
  out->clear();
  auto it = new_db_iterator();
  for (it->seek(start); it->valid() && out->size() < limit; it->next()) {
    if (!end.empty() && it->key() >= end) break;
    if (it->type() == ValueType::kDeletion) continue;
    out->emplace_back(std::string(it->key()), std::string(it->value()));
  }
  return it->status();
}

Stats Database::Impl::collect_stats() const {
  Stats s = stats;
  s.wal_bytes_written = stats.wal_bytes_written + (wal_open ? wal.bytes_written() : 0);
  s.bloom_checks = counters.bloom_checks;
  s.bloom_negatives = counters.bloom_negatives;
  s.block_reads = counters.block_reads;
  s.block_cache_hits = counters.block_cache_hits;
  for (int level = 0; level < kNumLevels; ++level) {
    const auto l = static_cast<size_t>(level);
    s.files_per_level[l] = static_cast<int>(state.levels[l].size());
    s.bytes_per_level[l] = state.level_bytes(level);
  }
  return s;
}

// ---------------------------------------------------------------- public API

Status Database::open(const std::filesystem::path& dir, const Options& options,
                      std::unique_ptr<Database>* out) {
  std::unique_ptr<Database> db(new Database());
  db->impl_ = std::make_unique<Impl>(dir, options);
  Status s;
  {
    std::lock_guard<std::mutex> guard(db->impl_->mu);
    s = db->impl_->open();
  }
  if (s.ok()) *out = std::move(db);
  return s;
}

Database::Database(const std::filesystem::path& dir, const Options& options)
    : impl_(std::make_unique<Impl>(dir, options)) {
  std::lock_guard<std::mutex> guard(impl_->mu);
  Status s = impl_->open();
  if (!s.ok()) throw Error(s);
}

Database::~Database() = default;

Status Database::put(std::string_view key, std::string_view value) {
  return impl_->write(ValueType::kValue, key, value);
}

Status Database::remove(std::string_view key) {
  return impl_->write(ValueType::kDeletion, key, {});
}

Status Database::get(std::string_view key, std::string* value) { return impl_->get(key, value); }

std::optional<std::string> Database::get(std::string_view key) {
  std::string value;
  Status s = impl_->get(key, &value);
  if (s.is_not_found()) return std::nullopt;
  if (!s.ok()) throw Error(s);
  return value;
}

Status Database::scan(std::string_view start, std::string_view end,
                      std::vector<std::pair<std::string, std::string>>* out, size_t limit) {
  return impl_->scan(start, end, out, limit);
}

Status Database::flush() {
  std::lock_guard<std::mutex> guard(impl_->mu);
  if (!impl_->bg_error.ok()) return impl_->bg_error;
  if (impl_->mem.empty()) return Status::OK();
  Status s = impl_->flush_memtable();
  if (!s.ok()) impl_->bg_error = s;
  return s;
}

Status Database::compact() {
  std::lock_guard<std::mutex> guard(impl_->mu);
  if (!impl_->bg_error.ok()) return impl_->bg_error;
  Status s;
  if (!impl_->mem.empty()) s = impl_->flush_memtable();
  if (s.ok()) {
    if (auto plan = plan_full_compaction(impl_->state)) s = impl_->run_compaction(*plan);
  }
  if (!s.ok()) impl_->bg_error = s;
  return s;
}

Stats Database::stats() const {
  std::lock_guard<std::mutex> guard(impl_->mu);
  return impl_->collect_stats();
}

}  // namespace durablekv

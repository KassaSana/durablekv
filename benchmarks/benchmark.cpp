// DurableKV benchmark driver.
//
//   durablekv_bench [--num=N] [--value_size=B] [--sync_num=N] [--dir=PATH]
//
// Prints one Markdown table row per workload: throughput, mean and tail latency (each
// operation timed individually with steady_clock), plus engine stats. Use a directory on
// a real Linux filesystem; the default is under /tmp.
#include <algorithm>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <numeric>
#include <random>
#include <string>
#include <vector>

#include "durablekv/database.h"

namespace {

using durablekv::Database;
using durablekv::Options;
using durablekv::Stats;
using durablekv::Status;
using Clock = std::chrono::steady_clock;

struct Config {
  uint64_t num = 1000000;
  size_t value_size = 100;
  uint64_t sync_num = 5000;
  uint64_t reads = 200000;
  std::filesystem::path dir = "/tmp/durablekv-bench";
  std::string event_log;  // if set, the main (random) database logs flush/compaction events
  bool keep = false;      // keep the database directories afterwards, for durablekv_inspect
};

std::string make_key(uint64_t k) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%016" PRIu64, k);
  return buf;
}

std::string make_value(std::mt19937_64& rng, size_t size) {
  std::string v(size, '\0');
  for (size_t i = 0; i < size; i += 8) {
    const uint64_t r = rng();
    std::memcpy(v.data() + i, &r, std::min<size_t>(8, size - i));
  }
  return v;
}

struct Result {
  std::string name;
  uint64_t ops = 0;
  double seconds = 0;
  std::vector<uint64_t> lat_ns;
  std::string note;
};

double percentile_us(std::vector<uint64_t>& v, double p) {
  if (v.empty()) return 0;
  const size_t idx = std::min(v.size() - 1, static_cast<size_t>(p * static_cast<double>(v.size())));
  std::nth_element(v.begin(), v.begin() + static_cast<long>(idx), v.end());
  return static_cast<double>(v[idx]) / 1000.0;
}

void print_header() {
  std::printf("| workload | ops | ops/sec | avg µs | p50 µs | p99 µs | p99.9 µs | notes |\n");
  std::printf("|---|---:|---:|---:|---:|---:|---:|---|\n");
}

void print(Result& r) {
  const double avg =
      r.lat_ns.empty() ? 0
                       : static_cast<double>(std::accumulate(r.lat_ns.begin(), r.lat_ns.end(), uint64_t{0})) /
                             static_cast<double>(r.lat_ns.size()) / 1000.0;
  std::printf("| %s | %" PRIu64 " | %.0f | %.2f | %.2f | %.2f | %.2f | %s |\n", r.name.c_str(),
              r.ops, static_cast<double>(r.ops) / r.seconds, avg, percentile_us(r.lat_ns, 0.50),
              percentile_us(r.lat_ns, 0.99), percentile_us(r.lat_ns, 0.999), r.note.c_str());
  std::fflush(stdout);
}

// Runs fn(i) for i in [0, n), timing each call.
Result timed(const std::string& name, uint64_t n, const std::function<void(uint64_t)>& fn) {
  Result r;
  r.name = name;
  r.ops = n;
  r.lat_ns.reserve(n);
  const auto start = Clock::now();
  for (uint64_t i = 0; i < n; ++i) {
    const auto t0 = Clock::now();
    fn(i);
    r.lat_ns.push_back(static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count()));
  }
  r.seconds = std::chrono::duration<double>(Clock::now() - start).count();
  return r;
}

void check(const Status& s, const char* what) {
  if (!s.ok()) {
    std::fprintf(stderr, "%s failed: %s\n", what, s.to_string().c_str());
    std::exit(1);
  }
}

std::unique_ptr<Database> fresh_db(const std::filesystem::path& dir, const Options& o) {
  std::filesystem::remove_all(dir);
  std::unique_ptr<Database> db;
  check(Database::open(dir, o, &db), "open");
  return db;
}

std::string levels(const Stats& s) {
  std::string out = "files/level ";
  for (size_t i = 0; i < s.files_per_level.size(); ++i) {
    if (i > 0) out += "/";
    out += std::to_string(s.files_per_level[i]);
  }
  return out;
}

std::string fmt(const char* f, double v) {
  char buf[64];
  std::snprintf(buf, sizeof(buf), f, v);
  return buf;
}

// Random permutation of [0, n) so random fills write every key exactly once.
std::vector<uint64_t> permutation(uint64_t n, uint64_t seed) {
  std::vector<uint64_t> p(n);
  std::iota(p.begin(), p.end(), uint64_t{0});
  std::shuffle(p.begin(), p.end(), std::mt19937_64(seed));
  return p;
}

}  // namespace

int main(int argc, char** argv) {
  Config c;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto val = [&](const char* flag) -> const char* {
      const size_t n = std::strlen(flag);
      return a.compare(0, n, flag) == 0 ? a.c_str() + n : nullptr;
    };
    if (const char* v = val("--num=")) c.num = std::strtoull(v, nullptr, 10);
    else if (const char* v2 = val("--value_size=")) c.value_size = std::strtoull(v2, nullptr, 10);
    else if (const char* v3 = val("--sync_num=")) c.sync_num = std::strtoull(v3, nullptr, 10);
    else if (const char* v4 = val("--reads=")) c.reads = std::strtoull(v4, nullptr, 10);
    else if (const char* v5 = val("--dir=")) c.dir = v5;
    else if (const char* v6 = val("--event_log=")) c.event_log = v6;
    else if (a == "--keep") c.keep = true;
    else {
      std::fprintf(stderr, "unknown flag %s\n", argv[i]);
      return 2;
    }
  }
  std::printf("DurableKV benchmark: %" PRIu64 " keys (even numbers; odd numbers are misses), 16-byte keys, %zu-byte values, dir %s\n\n",
              c.num, c.value_size, c.dir.c_str());
  print_header();

  std::mt19937_64 rng(42);
  const auto perm = permutation(c.num, 7);
  Options async;
  async.sync_writes = false;

  // ---- fillseq: sequential keys, no fsync per write.
  {
    auto db = fresh_db(c.dir / "seq", async);
    Result r = timed("fillseq (sync off)", c.num, [&](uint64_t i) {
      check(db->put(make_key(2 * i), make_value(rng, c.value_size)), "put");
    });
    const Stats s = db->stats();
    r.note = "write-amp " + fmt("%.2f", s.write_amplification()) + ", " +
             std::to_string(s.compactions) + " compactions";
    print(r);
  }

  // ---- fillrandom, then overwrite, then reads on the resulting multi-level tree.
  Options logged = async;
  logged.event_log_path = c.event_log;
  std::filesystem::remove(c.event_log.empty() ? std::filesystem::path("/nonexistent") : std::filesystem::path(c.event_log));
  auto db = fresh_db(c.dir / "random", logged);
  {
    Result r = timed("fillrandom (sync off)", c.num, [&](uint64_t i) {
      check(db->put(make_key(2 * perm[i]), make_value(rng, c.value_size)), "put");
    });
    const Stats s = db->stats();
    r.note = "write-amp " + fmt("%.2f", s.write_amplification()) + ", " +
             std::to_string(s.compactions) + " compactions";
    print(r);
  }
  {
    std::uniform_int_distribution<uint64_t> pick(0, c.num - 1);
    Result r = timed("overwrite (sync off)", c.num, [&](uint64_t) {
      check(db->put(make_key(2 * pick(rng)), make_value(rng, c.value_size)), "put");
    });
    const Stats s = db->stats();
    r.note = "cumulative write-amp " + fmt("%.2f", s.write_amplification()) + ", " + levels(s);
    print(r);
  }
  check(db->flush(), "flush");
  {
    std::uniform_int_distribution<uint64_t> pick(0, c.num - 1);
    const Stats before = db->stats();
    std::string v;
    uint64_t found = 0;
    Result r = timed("readrandom (hits, 8 MiB cache)", c.reads, [&](uint64_t) {
      Status s = db->get(make_key(2 * pick(rng)), &v);
      if (s.ok()) ++found;
      else if (!s.is_not_found()) check(s, "get");
    });
    const Stats after = db->stats();
    const double hit_rate =
        static_cast<double>(after.block_cache_hits - before.block_cache_hits) /
        static_cast<double>(after.block_cache_hits - before.block_cache_hits + after.block_reads -
                            before.block_reads);
    r.note = std::to_string(found) + " found, block-cache hit rate " + fmt("%.1f%%", hit_rate * 100);
    print(r);
  }
  auto missing = [&](Database& d, const char* name) {
    const Stats before = d.stats();
    std::string v;
    Result r = timed(name, c.reads, [&](uint64_t i) {
      // Odd keys are never written but fall inside every table's key range.
      Status s = d.get(make_key(2 * ((i * 7919) % c.num) + 1), &v);
      if (!s.is_not_found()) check(s, "get missing");
    });
    const Stats after = d.stats();
    const uint64_t touched = (after.block_reads - before.block_reads) +
                             (after.block_cache_hits - before.block_cache_hits);
    r.note = fmt("%.3f", static_cast<double>(touched) / static_cast<double>(c.reads)) +
             " data blocks touched/lookup, " +
             fmt("%.3f", static_cast<double>(after.block_reads - before.block_reads) /
                             static_cast<double>(c.reads)) +
             " read from disk";
    print(r);
  };
  missing(*db, "readmissing (Bloom on)");
  {
    // Same workload against a tree built without Bloom filters.
    Options nobloom = async;
    nobloom.bloom_bits_per_key = 0;
    auto db2 = fresh_db(c.dir / "nobloom", nobloom);
    for (uint64_t i = 0; i < c.num; ++i) {
      check(db2->put(make_key(2 * perm[i]), make_value(rng, c.value_size)), "put");
    }
    check(db2->flush(), "flush");
    missing(*db2, "readmissing (Bloom off)");
  }
  {
    std::uniform_int_distribution<uint64_t> pick(0, c.num > 100 ? c.num - 100 : 0);
    std::vector<std::pair<std::string, std::string>> out;
    const uint64_t scans = std::max<uint64_t>(1, c.reads / 100);
    Result r = timed("scan 100 keys", scans, [&](uint64_t) {
      check(db->scan(make_key(2 * pick(rng)), "", &out, 100), "scan");
    });
    r.note = fmt("%.0f keys/sec", static_cast<double>(scans * 100) / r.seconds);
    print(r);
  }
  if (!c.keep) check(db->compact(), "compact");  // --keep leaves the tree as the workload shaped it
  {
    const Stats s = db->stats();
    uint64_t bytes = 0;
    for (auto b : s.bytes_per_level) bytes += b;
    const double logical = static_cast<double>(c.num) * static_cast<double>(16 + c.value_size);
    std::printf("\nAfter full compaction: %.1f MiB on disk for %.1f MiB of live key+value data "
                "(space-amp %.2f), cumulative write-amp %.2f, %s\n",
                static_cast<double>(bytes) / 1048576.0, logical / 1048576.0,
                static_cast<double>(bytes) / logical, s.write_amplification(), levels(s).c_str());
  }
  db.reset();

  // ---- durable writes: fdatasync before every acknowledgement.
  {
    std::printf("\n");
    print_header();
    Options sync;
    sync.sync_writes = true;
    auto sdb = fresh_db(c.dir / "sync", sync);
    Result r = timed("fillrandom (sync on, fdatasync per write)", c.sync_num, [&](uint64_t i) {
      check(sdb->put(make_key(2 * perm[i % c.num]), make_value(rng, c.value_size)), "put");
    });
    print(r);
  }

  if (!c.keep) std::filesystem::remove_all(c.dir);
  return 0;
}

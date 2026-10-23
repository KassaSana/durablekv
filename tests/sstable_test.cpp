#include <gtest/gtest.h>

#include <cstdio>
#include <map>
#include <random>
#include <string>

#include "bloom.h"
#include "cache.h"
#include "memtable.h"
#include "sstable.h"
#include "test_util.h"

namespace durablekv {
namespace {

using testing::TempDir;

std::string key_of(int i) {
  char buf[16];
  std::snprintf(buf, sizeof(buf), "key%08d", i);
  return buf;
}

// ---------------------------------------------------------------- memtable

TEST(MemTable, OverwriteAndTombstone) {
  MemTable m;
  std::string v;
  EXPECT_EQ(m.get("a", &v), LookupResult::kNotFound);
  m.add(1, ValueType::kValue, "a", "one");
  m.add(2, ValueType::kValue, "a", "two");
  EXPECT_EQ(m.get("a", &v), LookupResult::kFound);
  EXPECT_EQ(v, "two");
  m.add(3, ValueType::kDeletion, "a", "");
  EXPECT_EQ(m.get("a", &v), LookupResult::kDeleted);
  EXPECT_EQ(m.entries(), 1u);
}

TEST(MemTable, IteratorIsSortedAndSeeks) {
  MemTable m;
  for (int i : {5, 1, 9, 3, 7}) m.add(static_cast<uint64_t>(i), ValueType::kValue, key_of(i), "v");
  auto it = m.new_iterator();
  std::vector<std::string> keys;
  for (it->seek_to_first(); it->valid(); it->next()) keys.emplace_back(it->key());
  EXPECT_EQ(keys, (std::vector<std::string>{key_of(1), key_of(3), key_of(5), key_of(7), key_of(9)}));
  it->seek(key_of(4));
  ASSERT_TRUE(it->valid());
  EXPECT_EQ(it->key(), key_of(5));
  it->seek(key_of(10));
  EXPECT_FALSE(it->valid());
}

TEST(MemTable, ApproximateBytesTracksOverwrites) {
  MemTable m;
  m.add(1, ValueType::kValue, "k", std::string(1000, 'x'));
  const size_t big = m.approximate_bytes();
  m.add(2, ValueType::kValue, "k", "y");
  EXPECT_LT(m.approximate_bytes(), big);
  EXPECT_GE(big, 1000u);
}

// ---------------------------------------------------------------- bloom

TEST(Bloom, NoFalseNegatives) {
  BloomFilterBuilder b(10);
  for (int i = 0; i < 10000; ++i) b.add_key(key_of(i));
  const std::string f = b.finish();
  for (int i = 0; i < 10000; ++i) ASSERT_TRUE(bloom_may_contain(f, key_of(i))) << i;
}

TEST(Bloom, FalsePositiveRateNearTheory) {
  BloomFilterBuilder b(10);
  for (int i = 0; i < 10000; ++i) b.add_key(key_of(i));
  const std::string f = b.finish();
  int fp = 0;
  const int probes = 100000;
  for (int i = 0; i < probes; ++i) fp += bloom_may_contain(f, key_of(1000000 + i)) ? 1 : 0;
  const double rate = static_cast<double>(fp) / probes;
  EXPECT_LT(rate, 0.02) << "false-positive rate " << rate;
}

TEST(Bloom, EmptyOrDisabledFilterMatchesEverything) {
  EXPECT_TRUE(bloom_may_contain("", "x"));
  BloomFilterBuilder off(0);
  off.add_key("a");
  EXPECT_TRUE(off.finish().empty());
  BloomFilterBuilder none(10);
  const std::string f = none.finish();
  EXPECT_FALSE(bloom_may_contain(f, "anything"));
}

// ---------------------------------------------------------------- cache

TEST(LruCache, EvictsLeastRecentlyUsed) {
  LruCache<std::string> c(30);
  auto v = [](const char* s) { return std::make_shared<const std::string>(s); };
  c.insert({1, 0}, v("a"), 10);
  c.insert({1, 1}, v("b"), 10);
  c.insert({1, 2}, v("c"), 10);
  ASSERT_NE(c.lookup({1, 0}), nullptr);  // touch a: b is now least recent
  c.insert({1, 3}, v("d"), 10);
  EXPECT_EQ(c.lookup({1, 1}), nullptr);
  EXPECT_NE(c.lookup({1, 0}), nullptr);
  EXPECT_NE(c.lookup({1, 3}), nullptr);
  EXPECT_LE(c.usage(), 30u);
  EXPECT_EQ(c.size(), 3u);
}

TEST(LruCache, ZeroCapacityStoresNothingAndEvictedValuesStayAlive) {
  LruCache<std::string> off(0);
  off.insert({1, 0}, std::make_shared<const std::string>("x"), 1);
  EXPECT_EQ(off.lookup({1, 0}), nullptr);

  LruCache<std::string> c(10);
  c.insert({1, 0}, std::make_shared<const std::string>("held"), 10);
  auto held = c.lookup({1, 0});
  c.insert({1, 1}, std::make_shared<const std::string>("new"), 10);
  EXPECT_EQ(c.lookup({1, 0}), nullptr);
  EXPECT_EQ(*held, "held");
}

// ---------------------------------------------------------------- sstable

struct Built {
  std::shared_ptr<Table> table;
  std::map<std::string, std::pair<ValueType, std::string>> model;
};

Built build_table(const TempDir& dir, int n, BlockCache* cache, TableCounters* counters,
                  int bloom_bits = 10) {
  Built b;
  std::mt19937 rng(1);
  for (int i = 0; i < n; ++i) {
    const ValueType t = (i % 7 == 3) ? ValueType::kDeletion : ValueType::kValue;
    std::string value = t == ValueType::kDeletion ? "" : std::string(rng() % 300, static_cast<char>('a' + i % 26));
    b.model[key_of(i * 2)] = {t, value};  // even keys only, so odd keys are misses
  }
  const fs::path p = dir.path() / "000001.sst";
  File f;
  EXPECT_TRUE(File::open(p, File::Mode::kTruncate, &f).ok());
  TableOptions opts;
  opts.bloom_bits_per_key = bloom_bits;
  TableBuilder builder(opts, &f);
  uint64_t seq = 1;
  for (const auto& [k, tv] : b.model) {
    EXPECT_TRUE(builder.add(k, seq++, tv.first, tv.second).ok());
  }
  EXPECT_TRUE(builder.finish().ok());
  EXPECT_TRUE(f.close().ok());
  EXPECT_EQ(builder.num_entries(), static_cast<uint64_t>(n));
  EXPECT_TRUE(Table::open(p, 1, cache, counters, &b.table).ok());
  return b;
}

TEST(SSTable, PointLookupsHitsMissesAndTombstones) {
  TempDir dir;
  BlockCache cache(1 << 20);
  TableCounters counters;
  Built b = build_table(dir, 5000, &cache, &counters);
  for (const auto& [k, tv] : b.model) {
    LookupResult r;
    std::string v;
    ASSERT_TRUE(b.table->get(k, &r, &v).ok());
    if (tv.first == ValueType::kDeletion) {
      EXPECT_EQ(r, LookupResult::kDeleted) << k;
    } else {
      ASSERT_EQ(r, LookupResult::kFound) << k;
      EXPECT_EQ(v, tv.second);
    }
  }
  for (int i = 0; i < 5000; ++i) {
    LookupResult r;
    std::string v;
    ASSERT_TRUE(b.table->get(key_of(i * 2 + 1), &r, &v).ok());
    EXPECT_EQ(r, LookupResult::kNotFound);
  }
  EXPECT_GT(counters.bloom_negatives, 4800u);  // ~1% false positives allowed
  EXPECT_GT(counters.block_cache_hits, 0u);
}

TEST(SSTable, IteratorScansAllAndSeeks) {
  TempDir dir;
  Built b = build_table(dir, 3000, nullptr, nullptr);
  auto it = b.table->new_iterator();
  auto m = b.model.begin();
  for (it->seek_to_first(); it->valid(); it->next(), ++m) {
    ASSERT_NE(m, b.model.end());
    EXPECT_EQ(it->key(), m->first);
    EXPECT_EQ(it->type(), m->second.first);
    EXPECT_EQ(it->value(), m->second.second);
  }
  EXPECT_EQ(m, b.model.end());
  EXPECT_TRUE(it->status().ok());

  for (int i = 0; i < 6000; i += 97) {
    it->seek(key_of(i));
    auto expected = b.model.lower_bound(key_of(i));
    if (expected == b.model.end()) {
      EXPECT_FALSE(it->valid());
    } else {
      ASSERT_TRUE(it->valid());
      EXPECT_EQ(it->key(), expected->first);
    }
  }
}

TEST(SSTable, WorksWithoutBloomFilter) {
  TempDir dir;
  TableCounters counters;
  Built b = build_table(dir, 500, nullptr, &counters, /*bloom_bits=*/0);
  LookupResult r;
  std::string v;
  ASSERT_TRUE(b.table->get(key_of(1), &r, &v).ok());
  EXPECT_EQ(r, LookupResult::kNotFound);
  EXPECT_EQ(counters.bloom_checks, 0u);
  EXPECT_GT(counters.block_reads, 0u);
}

TEST(SSTable, RejectsOutOfOrderKeys) {
  TempDir dir;
  File f;
  ASSERT_TRUE(File::open(dir.path() / "x.sst", File::Mode::kTruncate, &f).ok());
  TableBuilder builder(TableOptions{}, &f);
  ASSERT_TRUE(builder.add("b", 1, ValueType::kValue, "").ok());
  EXPECT_TRUE(builder.add("a", 2, ValueType::kValue, "").is_invalid_argument());
  EXPECT_TRUE(builder.add("b", 3, ValueType::kValue, "").is_invalid_argument());
}

TEST(SSTable, CorruptDataBlockIsDetected) {
  TempDir dir;
  Built b = build_table(dir, 2000, nullptr, nullptr);
  b.table.reset();
  const fs::path p = dir.path() / "000001.sst";
  std::string data;
  ASSERT_TRUE(read_file(p, &data).ok());
  data[100] = static_cast<char>(data[100] ^ 0x40);  // inside the first data block
  ASSERT_TRUE(write_file_atomic(p, data).ok());

  std::shared_ptr<Table> t;
  ASSERT_TRUE(Table::open(p, 1, nullptr, nullptr, &t).ok());  // footer/index still fine
  LookupResult r;
  std::string v;
  EXPECT_TRUE(t->get(key_of(0), &r, &v).is_corruption());
  auto it = t->new_iterator();
  it->seek_to_first();
  EXPECT_FALSE(it->valid());
  EXPECT_TRUE(it->status().is_corruption());
}

TEST(SSTable, CorruptFooterOrTruncatedFileFailsToOpen) {
  TempDir dir;
  Built b = build_table(dir, 100, nullptr, nullptr);
  b.table.reset();
  const fs::path p = dir.path() / "000001.sst";
  std::string data;
  ASSERT_TRUE(read_file(p, &data).ok());

  std::string bad = data;
  bad[bad.size() - 20] = static_cast<char>(bad[bad.size() - 20] ^ 1);
  ASSERT_TRUE(write_file_atomic(p, bad).ok());
  std::shared_ptr<Table> t;
  EXPECT_TRUE(Table::open(p, 1, nullptr, nullptr, &t).is_corruption());

  ASSERT_TRUE(write_file_atomic(p, data.substr(0, data.size() / 2)).ok());
  EXPECT_TRUE(Table::open(p, 1, nullptr, nullptr, &t).is_corruption());

  ASSERT_TRUE(write_file_atomic(p, "tiny").ok());
  EXPECT_TRUE(Table::open(p, 1, nullptr, nullptr, &t).is_corruption());
}

}  // namespace
}  // namespace durablekv

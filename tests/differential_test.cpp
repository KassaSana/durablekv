// Randomised differential test: every operation is applied to DurableKV and to a
// std::map, with random flushes, full compactions and reopens mixed in. Any divergence in
// get() or scan() results is a bug.
#include <gtest/gtest.h>

#include <cstdio>
#include <map>
#include <memory>
#include <random>
#include <string>

#include "durablekv/database.h"
#include "test_util.h"

namespace durablekv {
namespace {

using testing::TempDir;

Options tiny_options() {
  Options o;
  o.sync_writes = false;
  o.memtable_bytes = 8 * 1024;
  o.l1_target_bytes = 32 * 1024;
  o.target_file_bytes = 8 * 1024;
  o.block_size = 512;
  o.block_cache_bytes = 16 * 1024;
  o.l0_compaction_trigger = 3;
  o.level_size_multiplier = 4;
  return o;
}

std::string random_key(std::mt19937_64& rng, int key_space) {
  char buf[24];
  std::snprintf(buf, sizeof(buf), "key%06d", static_cast<int>(rng() % static_cast<uint64_t>(key_space)));
  return buf;
}

void check_all(Database& db, const std::map<std::string, std::string>& model, int key_space,
               const std::string& where) {
  for (int i = 0; i < key_space; ++i) {
    char buf[24];
    std::snprintf(buf, sizeof(buf), "key%06d", i);
    auto it = model.find(buf);
    auto got = db.get(buf);
    if (it == model.end()) {
      ASSERT_FALSE(got.has_value()) << where << " key=" << buf;
    } else {
      ASSERT_TRUE(got.has_value()) << where << " key=" << buf;
      ASSERT_EQ(*got, it->second) << where << " key=" << buf;
    }
  }
  std::vector<std::pair<std::string, std::string>> all;
  ASSERT_TRUE(db.scan("", "", &all).ok());
  ASSERT_EQ(all.size(), model.size()) << where;
  auto m = model.begin();
  for (const auto& [k, v] : all) {
    ASSERT_EQ(k, m->first) << where;
    ASSERT_EQ(v, m->second) << where;
    ++m;
  }
}

class Differential : public ::testing::TestWithParam<uint64_t> {};

TEST_P(Differential, MatchesStdMap) {
  const uint64_t seed = GetParam();
  std::mt19937_64 rng(seed);
  TempDir dir;
  const int key_space = 1500;
  const int ops = 30000;
  std::map<std::string, std::string> model;
  std::unique_ptr<Database> db;
  ASSERT_TRUE(Database::open(dir.path(), tiny_options(), &db).ok());

  for (int i = 0; i < ops; ++i) {
    const uint64_t r = rng() % 1000;
    const std::string key = random_key(rng, key_space);
    if (r < 600) {
      const std::string value = "v" + std::to_string(i) + std::string(rng() % 120, 'x');
      ASSERT_TRUE(db->put(key, value).ok());
      model[key] = value;
    } else if (r < 850) {
      ASSERT_TRUE(db->remove(key).ok());
      model.erase(key);
    } else if (r < 980) {
      auto got = db->get(key);
      auto it = model.find(key);
      ASSERT_EQ(got.has_value(), it != model.end()) << "op " << i << " key " << key;
      if (got) {
        ASSERT_EQ(*got, it->second);
      }
    } else if (r < 990) {
      // Range scan with random bounds and limit.
      std::string a = random_key(rng, key_space);
      std::string b = random_key(rng, key_space);
      if (b < a) std::swap(a, b);
      const size_t limit = 1 + rng() % 50;
      std::vector<std::pair<std::string, std::string>> out;
      ASSERT_TRUE(db->scan(a, b, &out, limit).ok());
      auto it = model.lower_bound(a);
      size_t n = 0;
      for (; it != model.end() && it->first < b && n < limit; ++it, ++n) {
        ASSERT_LT(n, out.size());
        ASSERT_EQ(out[n].first, it->first);
        ASSERT_EQ(out[n].second, it->second);
      }
      ASSERT_EQ(out.size(), n);
    } else if (r < 994) {
      ASSERT_TRUE(db->flush().ok());
    } else if (r < 996) {
      ASSERT_TRUE(db->compact().ok());
    } else {
      db.reset();
      ASSERT_TRUE(Database::open(dir.path(), tiny_options(), &db).ok());
    }
  }
  check_all(*db, model, key_space, "end");
  ASSERT_TRUE(db->compact().ok());
  check_all(*db, model, key_space, "after compact");
  db.reset();
  ASSERT_TRUE(Database::open(dir.path(), tiny_options(), &db).ok());
  check_all(*db, model, key_space, "after reopen");

  const Stats st = db->stats();
  EXPECT_LE(st.files_per_level[0], tiny_options().l0_compaction_trigger);
}

INSTANTIATE_TEST_SUITE_P(Seeds, Differential, ::testing::Values(1, 2, 3, 4, 5, 6, 7, 8));

}  // namespace
}  // namespace durablekv

#include <gtest/gtest.h>

#include <cstdio>
#include <map>
#include <memory>
#include <string>

#include "compaction.h"
#include "durablekv/database.h"
#include "storage/file.h"
#include "test_util.h"
#include "version.h"

namespace durablekv {
namespace {

using testing::TempDir;

std::string key_of(int i) {
  char buf[16];
  std::snprintf(buf, sizeof(buf), "k%07d", i);
  return buf;
}

std::string value_of(int i, int version = 0) {
  return "value-" + std::to_string(i) + "-v" + std::to_string(version) +
         std::string(static_cast<size_t>(i % 50), 'x');
}

// Small memtable and files so tests exercise many flushes and compactions.
Options small_options() {
  Options o;
  o.memtable_bytes = 16 * 1024;
  o.l1_target_bytes = 64 * 1024;
  o.target_file_bytes = 16 * 1024;
  o.block_cache_bytes = 64 * 1024;
  // Logic tests skip fdatasync for speed; crash_test covers durability with sync on.
  o.sync_writes = false;
  return o;
}

std::unique_ptr<Database> open_db(const fs::path& dir, const Options& o = small_options()) {
  std::unique_ptr<Database> db;
  Status s = Database::open(dir, o, &db);
  EXPECT_TRUE(s.ok()) << s.to_string();
  return db;
}

TEST(Database, ConstructorApiPutGetRemove) {
  TempDir dir;
  Database db(dir.path() / "db");
  ASSERT_TRUE(db.put("k", "v").ok());
  EXPECT_EQ(db.get("k"), "v");
  ASSERT_TRUE(db.put("k", "v2").ok());
  EXPECT_EQ(db.get("k"), "v2");
  ASSERT_TRUE(db.remove("k").ok());
  EXPECT_EQ(db.get("k"), std::nullopt);
  EXPECT_EQ(db.get("never"), std::nullopt);
}

TEST(Database, EmptyKeyAndBinaryValues) {
  TempDir dir;
  auto db = open_db(dir.path());
  const std::string bin("\0\x01\xff\0", 4);
  ASSERT_TRUE(db->put("", bin).ok());
  ASSERT_TRUE(db->put(bin, "").ok());
  EXPECT_EQ(db->get(""), bin);
  EXPECT_EQ(db->get(bin), "");
  ASSERT_TRUE(db->flush().ok());
  EXPECT_EQ(db->get(""), bin);
  EXPECT_EQ(db->get(bin), "");
}

TEST(Database, RejectsOversizedKeysAndValues) {
  TempDir dir;
  auto db = open_db(dir.path());
  EXPECT_TRUE(db->put(std::string(64 * 1024 + 1, 'k'), "v").is_invalid_argument());
  EXPECT_TRUE(db->put("k", std::string(64 * 1024 * 1024 + 1, 'v')).is_invalid_argument());
  EXPECT_TRUE(db->put("k", "ok").ok());  // database still writable
}

// Roadmap milestone: write 1,000 keys, close, reopen, verify.
TEST(Database, ThousandKeysSurviveReopen) {
  TempDir dir;
  {
    auto db = open_db(dir.path(), Options());  // default 4 MiB memtable: all in the WAL
    for (int i = 0; i < 1000; ++i) ASSERT_TRUE(db->put(key_of(i), value_of(i)).ok());
    EXPECT_EQ(db->stats().flushes, 0u);
  }
  auto db = open_db(dir.path(), Options());
  EXPECT_EQ(db->stats().wal_records_recovered, 1000u);
  for (int i = 0; i < 1000; ++i) ASSERT_EQ(db->get(key_of(i)), value_of(i)) << i;
}

TEST(Database, ManyFlushesAndCompactionsKeepEveryKey) {
  TempDir dir;
  auto db = open_db(dir.path());
  const int n = 20000;
  for (int i = 0; i < n; ++i) ASSERT_TRUE(db->put(key_of(i), value_of(i)).ok());
  const Stats st = db->stats();
  EXPECT_GT(st.flushes, 50u);
  EXPECT_GT(st.compactions, 0u);
  EXPECT_LE(st.files_per_level[0], 4);
  for (int i = 0; i < n; ++i) ASSERT_EQ(db->get(key_of(i)), value_of(i)) << i;
  db.reset();
  db = open_db(dir.path());
  for (int i = 0; i < n; i += 7) ASSERT_EQ(db->get(key_of(i)), value_of(i)) << i;
}

TEST(Database, OverwritesAcrossLevelsReturnNewest) {
  TempDir dir;
  auto db = open_db(dir.path());
  for (int version = 0; version < 4; ++version) {
    for (int i = 0; i < 3000; ++i) ASSERT_TRUE(db->put(key_of(i), value_of(i, version)).ok());
    ASSERT_TRUE(db->flush().ok());
  }
  for (int i = 0; i < 3000; ++i) ASSERT_EQ(db->get(key_of(i)), value_of(i, 3)) << i;
  ASSERT_TRUE(db->compact().ok());
  for (int i = 0; i < 3000; ++i) ASSERT_EQ(db->get(key_of(i)), value_of(i, 3)) << i;
}

TEST(Database, TombstonesShadowOlderLevelsAndAreDroppedByFullCompaction) {
  TempDir dir;
  auto db = open_db(dir.path());
  for (int i = 0; i < 5000; ++i) ASSERT_TRUE(db->put(key_of(i), value_of(i)).ok());
  ASSERT_TRUE(db->compact().ok());  // all values now in the bottom level
  for (int i = 0; i < 5000; i += 2) ASSERT_TRUE(db->remove(key_of(i)).ok());
  ASSERT_TRUE(db->flush().ok());  // tombstones in L0 shadow values below
  for (int i = 0; i < 5000; ++i) {
    if (i % 2 == 0) {
      ASSERT_EQ(db->get(key_of(i)), std::nullopt) << i;
    } else {
      ASSERT_EQ(db->get(key_of(i)), value_of(i)) << i;
    }
  }
  uint64_t before = 0;
  for (auto b : db->stats().bytes_per_level) before += b;
  ASSERT_TRUE(db->compact().ok());
  Stats st = db->stats();
  uint64_t entries_bytes = 0;
  for (auto b : st.bytes_per_level) entries_bytes += b;
  EXPECT_LT(entries_bytes, before);  // deleted data and tombstones reclaimed
  for (int i = 0; i < 5000; ++i) {
    ASSERT_EQ(db->get(key_of(i)).has_value(), i % 2 == 1) << i;
  }
  db.reset();
  db = open_db(dir.path());
  for (int i = 0; i < 5000; i += 3) ASSERT_EQ(db->get(key_of(i)).has_value(), i % 2 == 1);
}

TEST(Database, ScanMergesAllSourcesAndHidesTombstones) {
  TempDir dir;
  auto db = open_db(dir.path());
  std::map<std::string, std::string> model;
  for (int i = 0; i < 4000; ++i) {
    db->put(key_of(i), value_of(i));
    model[key_of(i)] = value_of(i);
  }
  ASSERT_TRUE(db->compact().ok());
  for (int i = 0; i < 4000; i += 3) {
    db->put(key_of(i), value_of(i, 1));
    model[key_of(i)] = value_of(i, 1);
  }
  ASSERT_TRUE(db->flush().ok());
  for (int i = 0; i < 4000; i += 5) {
    db->remove(key_of(i));
    model.erase(key_of(i));
  }  // tombstones live in the memtable

  std::vector<std::pair<std::string, std::string>> out;
  ASSERT_TRUE(db->scan("", "", &out).ok());
  ASSERT_EQ(out.size(), model.size());
  auto m = model.begin();
  for (const auto& [k, v] : out) {
    EXPECT_EQ(k, m->first);
    EXPECT_EQ(v, m->second);
    ++m;
  }

  ASSERT_TRUE(db->scan(key_of(100), key_of(200), &out).ok());
  auto lo = model.lower_bound(key_of(100));
  auto hi = model.lower_bound(key_of(200));
  EXPECT_EQ(out.size(), static_cast<size_t>(std::distance(lo, hi)));
  EXPECT_EQ(out.front().first, lo->first);

  ASSERT_TRUE(db->scan(key_of(0), "", &out, 10).ok());
  EXPECT_EQ(out.size(), 10u);
}

TEST(Database, SecondOpenOfSameDirectoryIsBusy) {
  TempDir dir;
  auto db = open_db(dir.path());
  std::unique_ptr<Database> second;
  EXPECT_TRUE(Database::open(dir.path(), small_options(), &second).is_busy());
  db.reset();
  EXPECT_TRUE(Database::open(dir.path(), small_options(), &second).ok());
}

TEST(Database, CreateIfMissingFalse) {
  TempDir dir;
  Options o;
  o.create_if_missing = false;
  std::unique_ptr<Database> db;
  EXPECT_TRUE(Database::open(dir.path() / "nope", o, &db).is_not_found());
  EXPECT_THROW(Database(dir.path() / "nope", o), Error);
}

TEST(Database, TornWalTailIsDiscardedButStrictModeRefuses) {
  TempDir dir;
  {
    auto db = open_db(dir.path(), Options());
    for (int i = 0; i < 100; ++i) ASSERT_TRUE(db->put(key_of(i), value_of(i)).ok());
  }
  // Append half a record's worth of garbage to the live WAL, as a torn write would.
  for (const auto& e : fs::directory_iterator(dir.path())) {
    if (e.path().extension() == ".wal") {
      File f;
      ASSERT_TRUE(File::open(e.path(), File::Mode::kAppend, &f).ok());
      ASSERT_TRUE(f.append(std::string("\x12\x34\x56\x78\x40\x00\x00\x00partial", 15)).ok());
    }
  }
  Options strict;
  strict.strict_wal_recovery = true;
  std::unique_ptr<Database> db;
  EXPECT_TRUE(Database::open(dir.path(), strict, &db).is_corruption());

  db = open_db(dir.path(), Options());
  EXPECT_EQ(db->stats().wal_bytes_discarded, 15u);
  for (int i = 0; i < 100; ++i) ASSERT_EQ(db->get(key_of(i)), value_of(i));
}

TEST(Database, OrphanTablesFromInterruptedFlushAreRemoved) {
  TempDir dir;
  {
    auto db = open_db(dir.path());
    ASSERT_TRUE(db->put("a", "1").ok());
  }
  ASSERT_TRUE(write_file_atomic(dir.path() / "999999.sst", "garbage").ok());
  ASSERT_TRUE(write_file_atomic(dir.path() / "leftover.tmp", "x").ok());
  auto db = open_db(dir.path());
  EXPECT_FALSE(fs::exists(dir.path() / "999999.sst"));
  EXPECT_FALSE(fs::exists(dir.path() / "leftover.tmp"));
  EXPECT_EQ(db->get("a"), "1");
  // New files must not reuse the orphan's number range.
  ASSERT_TRUE(db->put("b", "2").ok());
  ASSERT_TRUE(db->flush().ok());
  EXPECT_EQ(db->get("b"), "2");
}

TEST(Database, CorruptManifestFailsOpen) {
  TempDir dir;
  { auto db = open_db(dir.path()); ASSERT_TRUE(db->put("a", "1").ok()); }
  std::string m;
  ASSERT_TRUE(read_file(dir.path() / "MANIFEST", &m).ok());
  m[m.size() / 2] = static_cast<char>(m[m.size() / 2] ^ 1);
  ASSERT_TRUE(write_file_atomic(dir.path() / "MANIFEST", m).ok());
  std::unique_ptr<Database> db;
  EXPECT_TRUE(Database::open(dir.path(), small_options(), &db).is_corruption());
}

TEST(Database, BloomFilterAvoidsDiskReadsForMissingKeys) {
  TempDir dir;
  Options o = small_options();
  o.block_cache_bytes = 0;
  auto db = open_db(dir.path(), o);
  for (int i = 0; i < 5000; ++i) ASSERT_TRUE(db->put(key_of(i * 2), value_of(i)).ok());
  ASSERT_TRUE(db->compact().ok());
  const Stats before = db->stats();
  for (int i = 0; i < 5000; ++i) ASSERT_EQ(db->get(key_of(i * 2 + 1)), std::nullopt);
  const Stats after = db->stats();
  const uint64_t reads = after.block_reads - before.block_reads;
  EXPECT_LT(reads, 200u) << "a 1% false-positive rate should need ~50 block reads";
}

TEST(Database, StatsReportWriteAmplification) {
  TempDir dir;
  auto db = open_db(dir.path());
  for (int i = 0; i < 10000; ++i) ASSERT_TRUE(db->put(key_of(i % 2000), value_of(i)).ok());
  const Stats st = db->stats();
  EXPECT_EQ(st.puts, 10000u);
  EXPECT_GT(st.write_amplification(), 1.0);
  EXPECT_GT(st.wal_bytes_written, st.user_bytes_written);
}

TEST(Database, EventLogRecordsFlushesAndCompactionsAsJsonLines) {
  TempDir dir;
  const fs::path log = dir.path() / "events.jsonl";
  Options o = small_options();
  o.event_log_path = log.string();
  {
    auto db = open_db(dir.path() / "db", o);
    for (int i = 0; i < 6000; ++i) ASSERT_TRUE(db->put(key_of(i), value_of(i)).ok());
    ASSERT_TRUE(db->compact().ok());
  }
  std::string text;
  ASSERT_TRUE(read_file(log, &text).ok());
  size_t lines = 0;
  size_t flushes = 0;
  size_t compactions = 0;
  size_t pos = 0;
  while (pos < text.size()) {
    const size_t nl = text.find('\n', pos);
    ASSERT_NE(nl, std::string::npos) << "log must end with a newline";
    const std::string line = text.substr(pos, nl - pos);
    pos = nl + 1;
    ++lines;
    ASSERT_EQ(line.front(), '{');
    ASSERT_EQ(line.back(), '}');
    ASSERT_NE(line.find("\"t\":"), std::string::npos);
    if (line.find("\"kind\":\"flush\"") != std::string::npos) ++flushes;
    if (line.find("\"kind\":\"compaction\"") != std::string::npos) ++compactions;
  }
  EXPECT_GT(flushes, 5u);
  EXPECT_GT(compactions, 0u);
  EXPECT_GT(lines, flushes + compactions);  // plus the "open" event
}

TEST(Database, EventLogDisabledByDefaultCreatesNoFile) {
  TempDir dir;
  auto db = open_db(dir.path() / "db");
  for (int i = 0; i < 3000; ++i) ASSERT_TRUE(db->put(key_of(i), value_of(i)).ok());
  for (const auto& e : fs::directory_iterator(dir.path() / "db")) {
    EXPECT_NE(e.path().extension(), ".jsonl") << e.path();
  }
}

// ---------------------------------------------------------------- manifest + policy

TEST(Manifest, RoundTripAndChecksum) {
  VersionState v;
  v.next_file_no = 42;
  v.last_seq = 1234567;
  v.log_no = 40;
  v.levels[0].push_back({7, 100, 10, "a", "m"});
  v.levels[2].push_back({9, 200, 20, std::string("\0bin", 4), "z"});
  const std::string enc = encode_manifest(v);
  VersionState d;
  ASSERT_TRUE(decode_manifest(enc, &d).ok());
  EXPECT_EQ(d.next_file_no, 42u);
  EXPECT_EQ(d.last_seq, 1234567u);
  EXPECT_EQ(d.log_no, 40u);
  ASSERT_EQ(d.levels[2].size(), 1u);
  EXPECT_EQ(d.levels[2][0].smallest, std::string("\0bin", 4));
  for (size_t i = 0; i < enc.size(); ++i) {
    std::string bad = enc;
    bad[i] = static_cast<char>(bad[i] ^ 0x10);
    EXPECT_FALSE(decode_manifest(bad, &d).ok()) << i;
  }
}

TEST(CompactionPolicy, L0TriggerPullsInOverlappingL1Files) {
  VersionState v;
  CompactionConfig c;
  CompactPointers ptrs;
  for (uint64_t i = 0; i < 3; ++i) v.levels[0].push_back({10 + i, 1000, 1, "c", "f"});
  EXPECT_FALSE(pick_compaction(v, c, &ptrs).has_value());
  v.levels[0].push_back({20, 1000, 1, "e", "h"});
  v.levels[1] = {{1, 10, 1, "a", "b"}, {2, 10, 1, "d", "e"}, {3, 10, 1, "g", "k"}, {4, 10, 1, "x", "y"}};
  auto p = pick_compaction(v, c, &ptrs);
  ASSERT_TRUE(p.has_value());
  EXPECT_EQ(p->output_level, 1);
  EXPECT_EQ(p->inputs[0].size(), 4u);
  ASSERT_EQ(p->inputs[1].size(), 2u);
  EXPECT_EQ(p->inputs[1][0].number, 2u);
  EXPECT_EQ(p->inputs[1][1].number, 3u);
  EXPECT_TRUE(p->drop_tombstones);  // nothing below L1
}

TEST(CompactionPolicy, TombstonesKeptWhenDeeperLevelOverlaps) {
  VersionState v;
  CompactionConfig c;
  c.l1_target_bytes = 100;
  CompactPointers ptrs;
  v.levels[1] = {{1, 80, 1, "a", "c"}, {2, 80, 1, "d", "f"}};
  v.levels[2] = {{3, 10, 1, "a", "b"}};
  v.levels[3] = {{4, 10, 1, "b", "b"}};
  auto p = pick_compaction(v, c, &ptrs);
  ASSERT_TRUE(p.has_value());
  EXPECT_EQ(p->source_level, 1);
  EXPECT_EQ(p->inputs[1][0].number, 1u);
  EXPECT_FALSE(p->drop_tombstones);  // L3 may hold an older "b"
  // Compact pointer rotates to the next file.
  v.levels[2].clear();
  auto q = pick_compaction(v, c, &ptrs);
  ASSERT_TRUE(q.has_value());
  EXPECT_EQ(q->inputs[1][0].number, 2u);
  EXPECT_TRUE(q->trivial_move);
}

}  // namespace
}  // namespace durablekv

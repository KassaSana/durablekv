#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "storage/file.h"
#include "test_util.h"
#include "util/coding.h"
#include "util/crc32c.h"
#include "wal.h"

namespace durablekv {
namespace {

using testing::TempDir;

struct Rec {
  uint64_t seq;
  ValueType type;
  std::string key;
  std::string value;
  bool operator==(const Rec&) const = default;
};

std::vector<Rec> sample_records(int n) {
  std::vector<Rec> out;
  for (int i = 0; i < n; ++i) {
    const auto seq = static_cast<uint64_t>(i + 1);
    if (i % 5 == 4) {
      out.push_back({seq, ValueType::kDeletion, "key" + std::to_string(i - 1), ""});
    } else {
      out.push_back({seq, ValueType::kValue, "key" + std::to_string(i),
                     std::string(static_cast<size_t>(i % 37), static_cast<char>('a' + i % 26))});
    }
  }
  return out;
}

void write_records(const fs::path& path, const std::vector<Rec>& recs) {
  WalWriter w;
  ASSERT_TRUE(WalWriter::create(path, /*sync=*/true, &w).ok());
  for (const Rec& r : recs) ASSERT_TRUE(w.add(r.seq, r.type, r.key, r.value).ok());
  ASSERT_TRUE(w.close().ok());
}

std::vector<Rec> replay(const fs::path& path, WalReplayStats* stats, Status* status = nullptr) {
  std::vector<Rec> out;
  Status s = replay_wal(
      path,
      [&](const WalRecord& r) {
        out.push_back({r.seq, r.type, std::string(r.key), std::string(r.value)});
        return Status::OK();
      },
      stats);
  if (status != nullptr) *status = s;
  else EXPECT_TRUE(s.ok()) << s.to_string();
  return out;
}

// Byte offsets where each record ends, so tests can reason about record boundaries.
std::vector<size_t> record_ends(const std::vector<Rec>& recs) {
  std::vector<size_t> ends;
  std::string buf;
  for (const Rec& r : recs) {
    encode_wal_record(&buf, r.seq, r.type, r.key, r.value);
    ends.push_back(buf.size());
  }
  return ends;
}

TEST(Wal, RoundTrip) {
  TempDir dir;
  const fs::path p = dir.path() / "000001.wal";
  const auto recs = sample_records(200);
  write_records(p, recs);
  WalReplayStats stats;
  EXPECT_EQ(replay(p, &stats), recs);
  EXPECT_EQ(stats.records, 200u);
  EXPECT_EQ(stats.valid_bytes, stats.file_bytes);
  EXPECT_TRUE(stats.stop_reason.empty());
}

TEST(Wal, EmptyKeyAndBinaryValue) {
  TempDir dir;
  const fs::path p = dir.path() / "w";
  const std::vector<Rec> recs = {{1, ValueType::kValue, "", std::string("\0\xff\0", 3)},
                                 {2, ValueType::kValue, std::string(1000, 'k'), ""}};
  write_records(p, recs);
  WalReplayStats stats;
  EXPECT_EQ(replay(p, &stats), recs);
}

TEST(Wal, EmptyFileReplaysNothing) {
  TempDir dir;
  const fs::path p = dir.path() / "w";
  write_records(p, {});
  WalReplayStats stats;
  EXPECT_TRUE(replay(p, &stats).empty());
  EXPECT_EQ(stats.file_bytes, 0u);
}

// Simulates a torn write at every possible byte offset: replay must return exactly the
// records that were completely written before the cut, never a partial one, and never UB.
TEST(Wal, TruncationAtEveryOffsetKeepsOnlyCompleteRecords) {
  TempDir dir;
  const fs::path p = dir.path() / "w";
  const auto recs = sample_records(12);
  write_records(p, recs);
  std::string full;
  ASSERT_TRUE(read_file(p, &full).ok());
  const auto ends = record_ends(recs);
  ASSERT_EQ(ends.back(), full.size());

  for (size_t cut = 0; cut <= full.size(); ++cut) {
    const fs::path q = dir.path() / "cut";
    ASSERT_TRUE(write_file_atomic(q, std::string_view(full).substr(0, cut)).ok());
    size_t complete = 0;
    while (complete < ends.size() && ends[complete] <= cut) ++complete;
    WalReplayStats stats;
    const auto got = replay(q, &stats);
    ASSERT_EQ(got.size(), complete) << "cut=" << cut;
    EXPECT_EQ(got, std::vector<Rec>(recs.begin(), recs.begin() + static_cast<long>(complete)));
    EXPECT_EQ(stats.valid_bytes, complete == 0 ? 0 : ends[complete - 1]);
    EXPECT_EQ(stats.stop_reason.empty(), stats.valid_bytes == cut);
  }
}

// Flips every bit of the file, one at a time. Replay must stop at (or before) the damaged
// record and never surface a record whose bytes were altered.
TEST(Wal, EverySingleBitFlipIsDetected) {
  TempDir dir;
  const fs::path p = dir.path() / "w";
  const auto recs = sample_records(6);
  write_records(p, recs);
  std::string full;
  ASSERT_TRUE(read_file(p, &full).ok());
  const auto ends = record_ends(recs);

  for (size_t byte = 0; byte < full.size(); ++byte) {
    size_t damaged = 0;
    while (ends[damaged] <= byte) ++damaged;
    for (int bit = 0; bit < 8; ++bit) {
      std::string corrupt = full;
      corrupt[byte] = static_cast<char>(corrupt[byte] ^ (1 << bit));
      const fs::path q = dir.path() / "flip";
      ASSERT_TRUE(write_file_atomic(q, corrupt).ok());
      WalReplayStats stats;
      Status s;
      const auto got = replay(q, &stats, &s);
      ASSERT_TRUE(s.ok()) << s.to_string();
      ASSERT_EQ(got.size(), damaged) << "byte=" << byte << " bit=" << bit;
      EXPECT_FALSE(stats.stop_reason.empty());
    }
  }
}

TEST(Wal, ZeroFilledTailIsIgnored) {
  TempDir dir;
  const fs::path p = dir.path() / "w";
  const auto recs = sample_records(10);
  write_records(p, recs);
  std::string full;
  ASSERT_TRUE(read_file(p, &full).ok());
  // Some filesystems expose zero-filled blocks after a crash during an append.
  full.append(4096, '\0');
  ASSERT_TRUE(write_file_atomic(p, full).ok());
  WalReplayStats stats;
  EXPECT_EQ(replay(p, &stats), recs);
  EXPECT_EQ(stats.stop_reason, "invalid length");
  EXPECT_EQ(stats.file_bytes - stats.valid_bytes, 4096u);
}

TEST(Wal, HugeLengthFieldDoesNotOverread) {
  TempDir dir;
  const fs::path p = dir.path() / "w";
  write_records(p, sample_records(3));
  std::string full;
  ASSERT_TRUE(read_file(p, &full).ok());
  full.append("\x00\x00\x00\x00\xff\xff\xff\x7f", 8);  // header claiming a ~2 GiB payload
  ASSERT_TRUE(write_file_atomic(p, full).ok());
  WalReplayStats stats;
  EXPECT_EQ(replay(p, &stats).size(), 3u);
  EXPECT_EQ(stats.stop_reason, "truncated record");
}

TEST(Wal, ChecksumValidButUndecodableIsCorruption) {
  TempDir dir;
  const fs::path p = dir.path() / "w";
  // Build a record by hand with an invalid type byte but a correct checksum.
  std::string rec;
  encode_wal_record(&rec, 1, ValueType::kValue, "k", "v");
  rec[kWalHeaderSize] = 9;
  const uint32_t crc = crc32c::extend(0, rec.data() + 4, rec.size() - 4);
  encode_fixed32(rec.data(), crc32c::mask(crc));
  ASSERT_TRUE(write_file_atomic(p, rec).ok());
  WalReplayStats stats;
  Status s;
  replay(p, &stats, &s);
  EXPECT_TRUE(s.is_corruption()) << s.to_string();
}

TEST(Wal, WriterAppendsAfterReopenAreReplayed) {
  TempDir dir;
  const fs::path p = dir.path() / "w";
  write_records(p, sample_records(3));
  {
    File f;
    ASSERT_TRUE(File::open(p, File::Mode::kAppend, &f).ok());
    std::string extra;
    encode_wal_record(&extra, 99, ValueType::kValue, "late", "value");
    ASSERT_TRUE(f.append(extra).ok());
  }
  WalReplayStats stats;
  const auto got = replay(p, &stats);
  ASSERT_EQ(got.size(), 4u);
  EXPECT_EQ(got.back().key, "late");
  EXPECT_EQ(got.back().seq, 99u);
}

}  // namespace
}  // namespace durablekv

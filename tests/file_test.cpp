#include <gtest/gtest.h>

#include <string>
#include <utility>

#include "storage/file.h"
#include "test_util.h"

namespace durablekv {
namespace {

using testing::TempDir;

TEST(File, AppendSyncAndReadBack) {
  TempDir dir;
  const fs::path p = dir.path() / "a.bin";
  File f;
  ASSERT_TRUE(File::open(p, File::Mode::kAppend, &f).ok());
  ASSERT_TRUE(f.append("hello ").ok());
  ASSERT_TRUE(f.append(std::string("wor\0ld", 6)).ok());
  ASSERT_TRUE(f.sync().ok());
  uint64_t size = 0;
  ASSERT_TRUE(f.size(&size).ok());
  EXPECT_EQ(size, 12u);
  ASSERT_TRUE(f.close().ok());

  std::string contents;
  ASSERT_TRUE(read_file(p, &contents).ok());
  EXPECT_EQ(contents, std::string("hello wor\0ld", 12));
}

TEST(File, ReadAtPastEndIsCorruption) {
  TempDir dir;
  const fs::path p = dir.path() / "a.bin";
  ASSERT_TRUE(write_file_atomic(p, "abc").ok());
  File f;
  ASSERT_TRUE(File::open(p, File::Mode::kRead, &f).ok());
  std::string out;
  EXPECT_TRUE(f.read_at(1, 2, &out).ok());
  EXPECT_EQ(out, "bc");
  EXPECT_TRUE(f.read_at(1, 5, &out).is_corruption());
}

TEST(File, OpenMissingFileIsNotFound) {
  TempDir dir;
  File f;
  EXPECT_TRUE(File::open(dir.path() / "missing", File::Mode::kRead, &f).is_not_found());
  EXPECT_FALSE(f.is_open());
}

TEST(File, MoveTransfersOwnership) {
  TempDir dir;
  File a;
  ASSERT_TRUE(File::open(dir.path() / "x", File::Mode::kAppend, &a).ok());
  File b = std::move(a);
  EXPECT_FALSE(a.is_open());  // NOLINT(bugprone-use-after-move): checking moved-from state
  EXPECT_TRUE(b.is_open());
  EXPECT_TRUE(b.append("ok").ok());
}

TEST(File, TruncateShrinksFile) {
  TempDir dir;
  const fs::path p = dir.path() / "t";
  ASSERT_TRUE(write_file_atomic(p, "0123456789").ok());
  File f;
  ASSERT_TRUE(File::open(p, File::Mode::kReadWrite, &f).ok());
  ASSERT_TRUE(f.truncate(4).ok());
  std::string out;
  ASSERT_TRUE(read_file(p, &out).ok());
  EXPECT_EQ(out, "0123");
}

TEST(File, WriteFileAtomicReplacesAndLeavesNoTemp) {
  TempDir dir;
  const fs::path p = dir.path() / "CURRENT";
  ASSERT_TRUE(write_file_atomic(p, "v1").ok());
  ASSERT_TRUE(write_file_atomic(p, "version-two").ok());
  std::string out;
  ASSERT_TRUE(read_file(p, &out).ok());
  EXPECT_EQ(out, "version-two");
  EXPECT_FALSE(fs::exists(dir.path() / "CURRENT.tmp"));
}

TEST(FileLock, SecondAcquireIsBusyUntilReleased) {
  TempDir dir;
  const fs::path p = dir.path() / "LOCK";
  FileLock first;
  ASSERT_TRUE(FileLock::acquire(p, &first).ok());
  FileLock second;
  EXPECT_TRUE(FileLock::acquire(p, &second).is_busy());
  first = FileLock();  // release
  EXPECT_TRUE(FileLock::acquire(p, &second).ok());
}

}  // namespace
}  // namespace durablekv

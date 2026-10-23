// Crash-consistency tests.
//
// A forked child opens the database and runs a deterministic workload with sync_writes
// on, writing each operation's index to a pipe only after the call returned OK (the
// acknowledgement). The child is then killed, either by SIGKILL at a random moment or by
// an armed crash point inside flush/compaction (_exit, no cleanup). The parent reopens the
// database and checks:
//
//   1. every acknowledged operation is visible;
//   2. nothing that was never written appears;
//   3. the one in-flight operation (issued, not yet acknowledged) is either fully applied
//      or not at all.
//
// The same directory is crashed and recovered many times in a row, so recovery is also
// tested on top of state left by earlier recoveries.
//
// Scope: this simulates process crashes. The kernel page cache survives a process crash,
// so these tests cannot show that data reached stable storage; see docs/architecture.md.
#include <gtest/gtest.h>

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include "durablekv/database.h"
#include "test_util.h"
#include "util/crash_point.h"

namespace durablekv {
namespace {

using testing::TempDir;
namespace fs = std::filesystem;

constexpr int kKeySpace = 800;

Options crash_options() {
  Options o;
  o.sync_writes = true;
  o.memtable_bytes = 12 * 1024;
  o.l1_target_bytes = 48 * 1024;
  o.target_file_bytes = 12 * 1024;
  o.block_size = 1024;
  o.l0_compaction_trigger = 3;
  o.level_size_multiplier = 4;
  return o;
}

struct Op {
  bool is_delete;
  std::string key;
  std::string value;
};

// Operation i is a pure function of i, so parent and child agree without talking.
Op make_op(uint64_t i) {
  std::mt19937_64 rng(i * 0x9e3779b97f4a7c15ull + 12345);
  char buf[16];
  std::snprintf(buf, sizeof(buf), "key%05d", static_cast<int>(rng() % kKeySpace));
  Op op;
  op.key = buf;
  op.is_delete = rng() % 8 == 0;
  if (!op.is_delete) op.value = "op" + std::to_string(i) + "-" + std::string(rng() % 200, 'v');
  return op;
}

using Model = std::map<std::string, std::string>;

void apply_op(Model* m, const Op& op) {
  if (op.is_delete) {
    m->erase(op.key);
  } else {
    (*m)[op.key] = op.value;
  }
}

[[noreturn]] void run_child(const fs::path& dir, uint64_t start, uint64_t count, int fd,
                            const char* crash_at, int nth) {
  if (crash_at != nullptr) durablekv::testing::arm_crash_point(crash_at, nth);
  std::unique_ptr<Database> db;
  if (!Database::open(dir, crash_options(), &db).ok()) ::_exit(2);
  for (uint64_t i = start; i < start + count; ++i) {
    const Op op = make_op(i);
    Status s = op.is_delete ? db->remove(op.key) : db->put(op.key, op.value);
    if (!s.ok()) ::_exit(3);
    if (::write(fd, &i, sizeof(i)) != static_cast<ssize_t>(sizeof(i))) ::_exit(4);
  }
  ::_exit(0);
}

struct ChildResult {
  uint64_t acked = 0;  // number of acknowledged operations
  int exit_code = -1;  // -1 if killed by a signal
};

// Runs ops [start, start + count) in a child. If kill_after is set, SIGKILLs the child
// once that many acknowledgements have arrived.
ChildResult run_workload(const fs::path& dir, uint64_t start, uint64_t count,
                         std::optional<uint64_t> kill_after, const char* crash_at = nullptr,
                         int nth = 1) {
  int fds[2];
  EXPECT_EQ(::pipe(fds), 0);
  const pid_t pid = ::fork();
  if (pid == 0) {
    ::close(fds[0]);
    run_child(dir, start, count, fds[1], crash_at, nth);
  }
  ::close(fds[1]);
  ChildResult r;
  uint64_t idx = 0;
  bool killed = false;
  while (::read(fds[0], &idx, sizeof(idx)) == static_cast<ssize_t>(sizeof(idx))) {
    EXPECT_EQ(idx, start + r.acked);
    ++r.acked;
    if (!killed && kill_after && r.acked >= *kill_after) {
      ::kill(pid, SIGKILL);
      killed = true;  // keep draining acks the child sent before it died
    }
  }
  ::close(fds[0]);
  int status = 0;
  ::waitpid(pid, &status, 0);
  if (WIFEXITED(status)) r.exit_code = WEXITSTATUS(status);
  return r;
}

// Checks the recovered database against the model and folds the in-flight op into the
// model if recovery applied it. Returns the index of the next op to run.
uint64_t verify_and_advance(const fs::path& dir, Model* model, uint64_t start, uint64_t acked,
                            const std::string& where) {
  for (uint64_t i = start; i < start + acked; ++i) apply_op(model, make_op(i));
  const uint64_t inflight_idx = start + acked;
  const Op inflight = make_op(inflight_idx);
  Model with_inflight = *model;
  apply_op(&with_inflight, inflight);

  std::unique_ptr<Database> db;
  Status s = Database::open(dir, crash_options(), &db);
  EXPECT_TRUE(s.ok()) << where << ": " << s.to_string();
  if (!s.ok()) return inflight_idx;

  // Was the in-flight op applied? Decide from its key, then require consistency.
  const auto got_inflight = db->get(inflight.key);
  const auto before_it = model->find(inflight.key);
  const std::optional<std::string> before =
      before_it == model->end() ? std::nullopt : std::optional<std::string>(before_it->second);
  const std::optional<std::string> after =
      inflight.is_delete ? std::nullopt : std::optional<std::string>(inflight.value);
  EXPECT_TRUE(got_inflight == before || got_inflight == after)
      << where << ": in-flight key " << inflight.key << " has a value from neither state";
  const bool applied = got_inflight == after && got_inflight != before;
  const Model& expected = applied ? with_inflight : *model;

  std::vector<std::pair<std::string, std::string>> all;
  EXPECT_TRUE(db->scan("", "", &all).ok());
  EXPECT_EQ(all.size(), expected.size()) << where;
  size_t mismatches = 0;
  for (const auto& [k, v] : all) {
    auto it = expected.find(k);
    if (it == expected.end() || it->second != v) ++mismatches;
  }
  for (const auto& [k, v] : expected) {
    const auto got = db->get(k);
    if (!got || *got != v) ++mismatches;
  }
  EXPECT_EQ(mismatches, 0u) << where << ": acknowledged writes lost or phantom data";

  if (applied) *model = std::move(with_inflight);
  return applied ? inflight_idx + 1 : inflight_idx;
}

int iterations() {
  const char* env = std::getenv("DURABLEKV_CRASH_ITERS");
  return env != nullptr ? std::max(1, std::atoi(env)) : 25;
}

TEST(Crash, ThousandAckedWritesSurviveKill9) {
  TempDir dir;
  // Kill as soon as the 1,000th write is acknowledged.
  const ChildResult r = run_workload(dir.path(), 0, 5000, 1000);
  EXPECT_EQ(r.exit_code, -1) << "child should have been SIGKILLed";
  ASSERT_GE(r.acked, 1000u);
  Model model;
  verify_and_advance(dir.path(), &model, 0, r.acked, "single kill");
}

TEST(Crash, RandomKill9DuringFlushAndCompaction) {
  TempDir dir;
  std::mt19937_64 rng(2026);
  Model model;
  uint64_t next = 0;
  uint64_t total_acked = 0;
  const int n = iterations();
  for (int iter = 0; iter < n; ++iter) {
    const uint64_t kill_after = 1 + rng() % 300;
    const ChildResult r = run_workload(dir.path(), next, 100000, kill_after);
    ASSERT_EQ(r.exit_code, -1) << "iteration " << iter;
    total_acked += r.acked;
    next = verify_and_advance(dir.path(), &model, next, r.acked,
                              "iteration " + std::to_string(iter));
    if (::testing::Test::HasFailure()) return;
  }
  RecordProperty("crash_cycles", n);
  RecordProperty("acked_writes", static_cast<int>(total_acked));
}

class CrashPoint : public ::testing::TestWithParam<const char*> {};

TEST_P(CrashPoint, RecoveryAfterInjectedCrash) {
  TempDir dir;
  Model model;
  uint64_t next = 0;
  for (int nth = 1; nth <= 3; ++nth) {
    const ChildResult r = run_workload(dir.path(), next, 20000, std::nullopt, GetParam(), nth);
    ASSERT_EQ(r.exit_code, kCrashExitCode)
        << GetParam() << " was never reached (exit " << r.exit_code << ")";
    next = verify_and_advance(dir.path(), &model, next, r.acked,
                              std::string(GetParam()) + " #" + std::to_string(nth));
    if (::testing::Test::HasFailure()) return;
  }
}

INSTANTIATE_TEST_SUITE_P(AllPoints, CrashPoint,
                         ::testing::Values("flush:after_table", "flush:after_new_wal",
                                           "flush:after_manifest", "compaction:after_tables",
                                           "compaction:after_manifest"),
                         [](const auto& param_info) {
                           std::string name = param_info.param;
                           for (char& c : name) {
                             if (c == ':') c = '_';
                           }
                           return name;
                         });

}  // namespace
}  // namespace durablekv

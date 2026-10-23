// Fault injection for crash-consistency tests.
//
// Production code calls crash_point("name") at the interesting moments of flush and
// compaction. When a test arms that point, the process dies right there with _exit,
// skipping destructors and buffered I/O, exactly like a kill -9 at that instruction.
#pragma once

#include <string_view>

namespace durablekv {

constexpr int kCrashExitCode = 77;

// Kills the process if `name` is armed and has been reached the armed number of times.
void crash_point(std::string_view name);

namespace testing {
// Arms a crash point in this process: die on the nth hit (1-based). Also read from the
// environment variable DURABLEKV_CRASH_AT="name" or "name:n" on first use.
void arm_crash_point(std::string_view name, int nth = 1);
void disarm_crash_points();
}  // namespace testing

}  // namespace durablekv

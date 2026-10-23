# Engineering journal

One entry per work session. Keep it honest. A wrong hypothesis you ruled out is worth writing down.

## 2026-10-23 — Full engine build, and what the tests taught

**What I did**

Built the whole stack in one pass: coding helpers and CRC32C, RAII file layer, WAL, memtable, SSTables with Bloom filters, block cache, MANIFEST, leveled compaction, then the differential and crash tests and the benchmark driver.

**What broke / surprised me**

1. `Database.TombstonesShadowOlderLevelsAndAreDroppedByFullCompaction` failed: the bytes on disk after a full compaction were *larger* than before (131,566 vs 35,917). The engine was fine. The test measured `bytes_per_level[0] + [1]` before compaction, but after the first `compact()` and the later flush the data sat in deeper levels, so "before" undercounted. Fix: sum every level.
2. The logic tests took 17 to 44 seconds each. Cause: `sync_writes` was on, so every one of ~20,000 puts paid an `fdatasync`. The tests were checking logic, not durability. Fix: logic tests run with sync off (they finish in about 5 seconds); `crash_test` keeps sync on because that is where the guarantee is tested.
3. Mutation check on the crash harness: I deleted the MANIFEST write from the flush path. 5 of 7 crash tests failed, as they should. But `Crash.ThousandAckedWritesSurviveKill9` still passed. It uses one kill, and later compactions rewrite the MANIFEST and so repair the missing commit. The repeated-crash and crash-point tests are the strong ones; the single-kill test is a smoke test, not a proof.

**How I diagnosed it**

For (1), printed the two sums and compared against the per-level breakdown: the missing bytes were in L2+. For (3), reasoned about which later code path rewrites the MANIFEST, rather than just trusting the green result.

**What I learned**

- A passing crash test only means something if breaking the code makes it fail. Mutation-test the harness.
- Keep slow durability (fsync) out of logic tests and concentrate it in the crash suite.
- "Defaults" matter for tests: the right options for a test depend on what it is checking.

**Open questions**

- Power loss: cannot be tested with process kills. A dm-flakey or QEMU-based fault injection setup would be the next step.
- Group commit would raise durable write throughput well beyond one `fdatasync` per write (702/s measured).
- Mid-log WAL corruption currently truncates replay; could scan ahead for valid records.

---

<!-- Copy this block for each new entry -->
## YYYY-MM-DD — <short title>

**What I did**

**What broke / surprised me**

**How I diagnosed it** (commands, hypotheses, what ruled each one out)

**What I learned**

**Open questions**

---

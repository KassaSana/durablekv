# DurableKV: working agreement

## Goal
Build a crash-safe embedded key-value storage engine in C++20 (a simplified RocksDB) in 10-12 weeks (~10 h/week), and **learn it as it is built**. The purpose is to understand every major design decision and to build the C++/systems skills for backend, infrastructure, database and quant-dev roles.

Central challenge: **acknowledged writes must survive crashes while keeping good read/write performance.**

Success test: the user can re-implement a comparable component again, without AI, and can explain and debug it.

Target API: `Database db("./data"); db.put(k, v); db.get(k); db.remove(k);`

Internals: write goes to a durable WAL before it is acknowledged, then into an in-memory table; a full memtable is flushed to sorted immutable disk files (SSTables); reads check recent data first, then disk; compaction merges runs; Bloom filters and caching come later.

## Override in effect (2026-10-23)
The user lifted the learning-first contract below for the full build: Claude writes the engine, tests and benchmarks end to end. Commits use the user's identity only, with no assistant/tool attribution. The contract text is kept for reference and applies again only if the user reinstates it.

## Learning-first contract (suspended, see above)
Claude does **not** write DurableKV implementation or test code: nothing in `src/`, `include/`, `tests/`, `benchmarks/`. The user writes the core storage engine and its tests personally.
- **Override:** only when the user explicitly lifts the rule for a named item. Apply it to that item only, then the rule is back on.
- **Allowed:** prose, diagrams, pseudocode, quiz questions, generic snippets of 3 lines or fewer that are not project code, build/tooling files, docs templates.

### Modes (the user starts a message with the prefix)
- `tutor:` explain a concept (WAL, fsync, checksums, ...) and quiz back. No implementation.
- `review: <file>` find correctness bugs, undefined behaviour, durability holes, missing tests. Give file:line plus the failure scenario. Do not give fix code.
- `hint:` / `debug:` help interpret compiler errors and failures **after the user has investigated first**. Smallest hint first.

### Assistance ladder (when the user is stuck, escalate; don't leave them blocked)
1. Conceptual hint
2. Point to the relevant doc / man page
3. Identify the problematic invariant or function
4. Explain a possible solution in pseudocode
5. Actual code, **only with the user's explicit permission**

Move up when the user asks, or is still stuck after a real attempt.

## Per-step loop (keep it light)
1. **Read + quiz, ~10-15 min:** short reading list, then 3-4 concept questions. The user attempts them alone; Claude corrects misconceptions with explanation, not code. Quizzes are challenging but **not a gate**: proceed once the core concepts are understood, and revisit weak spots later.
2. **Design** on paper or in `docs/` before coding.
3. **User implements.**
4. **Claude reviews** (review mode).
5. **Explain-back:** the user explains the component; Claude probes edge cases (partial writes, ordering, fsync) and revisits quiz weak spots.
6. **Journal** a bug or lesson in `docs/engineering_journal.md`.

Don't over-engineer the learning process. The aim is independent building and debugging, not finishing the schedule.

## Roadmap
| Weeks | Phase | Done when |
|---|---|---|
| 1-2 | Storage foundation + WAL: binary records, file I/O, checksums, recovery | Write 1,000 keys, kill the process, reopen and verify |
| 3-4 | Memtable + SSTables: sorted structures, immutable files, indexes | Persist and read keys across multiple flushes |
| 5-6 | LSM tree + compaction: merging, tombstones, space amplification | Overwrite/delete keys, compact, verify correctness |
| 7-8 | Crash consistency: atomic file publication, WAL lifecycle, recovery tests | Inject failures in flush/compaction without losing acked writes |
| 9-10 | Performance + concurrency: Bloom filters, caching, locks, profiling | Benchmark latency and concurrent workloads |
| 11-12 | Validation + presentation: differential tests, sanitizers, reproducible benchmarks | Document guarantees, results, tradeoffs |

Weeks 1-8 are the essential core. Caching and concurrency are stretch goals if durability work runs long. Writes stay **synchronous and single-threaded** until basic recovery is correct (no concurrency before Week 9).

Create files as features are implemented, not all at once. Intended layout: `include/durablekv/database.h`; `src/{database,wal,memtable,sstable,compaction}.cpp`, `src/storage/file.cpp`; `tests/{wal,recovery,database}_test.cpp`; `benchmarks/benchmark.cpp`; `docs/architecture.md`.

## Week 1 (WAL): day by day
| Day | Task | Done when |
|---|---|---|
| 1 | Binary file I/O, RAII, `std::filesystem` | Can explain how file writes and buffering work |
| 2 | Design WAL records (`docs/wal_format.md`) | Lengths, op types, checksums defined |
| 3 | Append operations | Records can be written and decoded |
| 4 | WAL replay | State reconstructed after restart |
| 5 | Incomplete/corrupted records | Bad records detected with no UB |
| 6 | Durability and crash tests | Acked writes verified under simulated process crashes |
| 7 | Review and document | Can explain implementation and known limitations |

Key technical point: `write()` succeeding does **not** mean the data is durable. Study fsync, fdatasync, OS buffering, directory fsync, and the limits of each guarantee.

Week 1 checklist:
- [ ] Draw the WAL record format before coding
- [ ] Implement WAL append without generated code
- [ ] Write a test that replays records after restart
- [ ] Explain what happens if a record is partially written
- [ ] Document one bug and how it was diagnosed

## Verification standard
- Run under ASan + UBSan (`asan` preset) every time.
- Unit tests for edge cases; explicit tests for partial writes and corrupted records.
- Process-termination (`kill -9`) WAL recovery tests.
- ThreadSanitizer (`tsan` preset) once concurrency arrives, where supported.
- **Process crash is not power loss.** `kill -9` does not simulate power loss. Never claim durability that the tests cannot verify.

**Weekly gate:** tests pass under `asan`; the user can explain the component's architecture, key algorithms, invariants, ownership model, failure cases and major implementation decisions (not every line). Optionally rebuild a small piece cold.

## Environment and conventions
- WSL2 Ubuntu-24.04. Source lives at `C:\Users\Kassa\Projects\durablekv` (`/mnt/c/Users/Kassa/Projects/durablekv` in WSL). Build output goes to `~/.cache/durablekv-build/<preset>` on the Linux filesystem. **Durability and crash tests must create their data directories on the Linux filesystem (e.g. under `/tmp` or `~`), never under /mnt/c**: drvfs fsync semantics would mislead the experiments.
- The old copy at `~/projects/durablekv` (WSL) is superseded; this folder is the source of truth.
- Build/test: `cmake --preset asan && cmake --build --preset asan && ctest --preset asan`. Presets: `debug`, `asan`, `tsan`, `release`.
- C++20, `-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror` on project code. Any `tests/<name>_test.cpp` is auto-registered.
- Still to install: `sudo apt install gdb ninja-build`.

## Git
User's configured identity only. The user makes the commits. No attribution to any assistant or tool in commit messages, trailers, PR titles or bodies (see the global CLAUDE.md).

## Study resources
Designing Data-Intensive Applications (ch. 3), CMU 15-445, Dan Luu's "Files are hard", LevelDB `doc/log_format.md` (read after designing your own). Hello Interview runs in parallel for communicating system-design decisions.

## Status
Full LSM engine built (2026-10-23): WAL, memtable, SSTables, Bloom filters, block cache, MANIFEST, leveled compaction, crash and differential tests, benchmarks, and the read-only `durablekv_inspect` visualizer (2026-10-24). 80 tests pass under asan. Not done: power-loss testing, concurrency (TSan), group commit, background compaction. Next: study `docs/architecture.md` and rebuild a component cold to confirm understanding.

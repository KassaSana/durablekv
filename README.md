# DurableKV

An embedded, crash-safe key-value storage engine in C++20: a log-structured merge tree with a write-ahead log, SSTables, leveled compaction, Bloom filters and a block cache. About 3,000 lines of engine code with no dependencies beyond the standard library and POSIX.

```cpp
#include "durablekv/database.h"

durablekv::Database db("./data");
db.put("user:42", "ada");
std::optional<std::string> v = db.get("user:42");   // "ada"
db.remove("user:42");

std::vector<std::pair<std::string, std::string>> rows;
db.scan("user:", "user;", &rows);                    // range scan, key order
```

`put`, `remove`, `get`, and `scan` also have `Status`-returning forms for code that avoids exceptions (`Database::open`).

## Guarantee

With `sync_writes` on (the default), **once `put` or `remove` returns OK, the write survives a process crash**, including a crash in the middle of a memtable flush or a compaction. Every on-disk structure is CRC32C-checksummed; recovery drops torn records and never returns corrupt data.

Power-loss durability is designed in (`fdatasync` on the log, `fsync` on tables and the MANIFEST, directory `fsync` after every create and rename) but is **not verified by the tests**, because a process kill cannot discard the OS page cache. See [docs/architecture.md](docs/architecture.md#guarantees-and-non-guarantees).

## Design

| layer | what it does |
|---|---|
| WAL | checksummed append-only log; replay stops at a torn tail; new log after every recovery |
| MemTable | ordered buffer with tombstones; flushed at 4 MiB |
| SSTable | 4 KiB prefix-compressed blocks, index, Bloom filter, checksummed footer |
| MANIFEST | atomic snapshot of live files (tmp, fsync, rename, fsync dir); the commit point for flush and compaction |
| Compaction | leveled (L0 → L1 → … ×10 per level), tombstones dropped only at the bottom |
| Reads | memtable → L0 newest-first → one file per deeper level; Bloom filter and LRU block cache in front of disk |

Full detail, file formats, and a crash-point-by-crash-point recovery table: [docs/architecture.md](docs/architecture.md) and [docs/wal_format.md](docs/wal_format.md).

## Results

Measured on an i5-12500H laptop under WSL2, 1M keys, 16-byte keys, 100-byte values, single thread, release build ([full table and caveats](docs/benchmarks.md)):

| workload | throughput | p50 | p99 |
|---|---:|---:|---:|
| sequential writes (sync off) | 444K ops/s | 0.77 µs | 1.95 µs |
| random writes (sync off) | 202K ops/s | 0.99 µs | 2.54 µs |
| random writes, **fdatasync per write** | 702 ops/s | 900 µs | 12.3 ms |
| random point reads | 227K ops/s | 4.0 µs | 9.1 µs |
| lookups of absent keys, Bloom on / off | 2.26M / 41K ops/s | 0.30 / 18.4 µs | 4.6 / 96.6 µs |

Write amplification 8.4 after overwrites and a full compaction; space amplification 1.00 after compaction.

## Visualizer

`durablekv_inspect` turns a database directory into one self-contained HTML page: the LSM tree (SSTables positioned by key range, so L0 overlap and L1+ tiling are visible), WAL and memtable fill, level fill against compaction triggers, and a flush/compaction timeline. It is read-only, separate from the engine, takes no lock, and works on a live database (`--watch`). The only engine change is an optional event log that is off by default and never touches `put`/`get` (about 1.1 µs per event, roughly 240 events per million writes). See [docs/visualizer.md](docs/visualizer.md).

```sh
durablekv_inspect ./data --events ./events.jsonl --html view.html --watch
```

## Testing

80 tests, all run under AddressSanitizer + UndefinedBehaviorSanitizer:

- WAL truncated at **every byte offset** and with **every single bit flipped**
- randomised differential test against `std::map` (8 seeds × 30,000 operations with flush, compact and reopen mixed in)
- crash tests: a forked child is killed with `SIGKILL` at random moments or `_exit`ed at injected crash points inside flush and compaction, then the directory is reopened and checked against the acknowledged writes; 500 consecutive kill-and-recover cycles passed on one directory (`DURABLEKV_CRASH_ITERS=500`)
- corruption tests for SSTable blocks, footers, truncated files and the MANIFEST

## Build

Requires CMake ≥ 3.25 and a C++20 compiler (developed on g++ 13, Linux/WSL2).

```sh
cmake --preset asan            # Debug + ASan/UBSan
cmake --build --preset asan
ctest --preset asan

cmake --preset release && cmake --build --preset release
~/.cache/durablekv-build/release/benchmarks/durablekv_bench --num=1000000
```

Presets: `debug`, `asan`, `tsan`, `release`. Build output goes to `~/.cache/durablekv-build/<preset>`. Crash tests create their data under `/tmp` on purpose: filesystems mounted from Windows (`/mnt/c`) have different `fsync` behaviour.

## Limitations

Single writer behind one mutex; flush and compaction run on the calling thread; no group commit (durable throughput is one `fdatasync` per write); no snapshots, transactions or batches; no compression; mid-log WAL corruption is treated as a torn tail unless `strict_wal_recovery` is set.

## Docs

- [docs/architecture.md](docs/architecture.md): data flow, formats, recovery, invariants, test strategy
- [docs/wal_format.md](docs/wal_format.md): record layout and durability decisions
- [docs/benchmarks.md](docs/benchmarks.md): measured results and caveats
- [docs/visualizer.md](docs/visualizer.md): the inspector and why it does not affect performance
- [docs/engineering_journal.md](docs/engineering_journal.md): bugs and lessons

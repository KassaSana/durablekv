# DurableKV

An embedded, crash-safe key-value storage engine in C++20, built from scratch as a learning project: a write-ahead log, memtable, SSTables, LSM compaction, and fault-injection recovery testing. Think of it as a much smaller RocksDB.

Status: Week 1 (write-ahead log).

## Build and test

```sh
cmake --preset asan            # configure (Debug + ASan/UBSan)
cmake --build --preset asan    # build
ctest --preset asan            # run tests
```

Other presets: `debug`, `tsan`, `release` (RelWithDebInfo, for benchmarks).

Tests: any `tests/<name>_test.cpp` file becomes a GoogleTest executable automatically.

## Docs

- [docs/wal_format.md](docs/wal_format.md): WAL record format and durability decisions
- [docs/engineering_journal.md](docs/engineering_journal.md): bugs, diagnoses, lessons

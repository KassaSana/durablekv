# Architecture

DurableKV is a single-process, single-writer LSM-tree key-value store. All public operations are serialised by one mutex.

```
 put / remove                                         get / scan
      │                                                   │
      ▼                                                   ▼
 ┌─────────┐  1. append + fdatasync   ┌────────────┐   memtable (newest)
 │   WAL   │◄─────────────────────────│  Database  │──► L0 files, newest first
 └─────────┘                          └─────┬──────┘──► L1 … L6: one file per level
      │ 2. apply                            │               (Bloom → index → block cache)
      ▼                                     │ flush when memtable ≥ 4 MiB
 ┌──────────┐   sorted stream   ┌───────────▼───────────┐
 │ MemTable │──────────────────►│ SSTable (L0, immutable)│
 └──────────┘                   └───────────┬───────────┘
                                            │ leveled compaction (merge + drop shadowed/tombstones)
                                            ▼
                                   L1 … L6 (sorted, non-overlapping)
```

## Source map

| file | role |
|---|---|
| `include/durablekv/database.h` | public API: `Options`, `Stats`, `Database` |
| `src/database.cpp` | recovery, write path, flush, read path, scan |
| `src/wal.{h,cpp}` | record encode, append, replay |
| `src/memtable.{h,cpp}` | ordered in-memory buffer with tombstones |
| `src/sstable.{h,cpp}` | block builder/parser, table writer/reader, iterators |
| `src/bloom.{h,cpp}` | Bloom filter (MurmurHash64A, double hashing) |
| `src/cache.h` | byte-bounded LRU block cache |
| `src/version.{h,cpp}` | `VersionState` and the MANIFEST |
| `src/compaction.{h,cpp}` | compaction policy: what to merge |
| `src/iterator.{h,cpp}` | `Iterator` interface and k-way merging iterator |
| `src/storage/file.{h,cpp}` | RAII file descriptors, `fsync`, atomic replace, directory lock |
| `src/events.{h,cpp}` | optional JSON-lines event log (flush, compaction, open) for the visualizer |
| `src/util/` | little-endian coding, CRC32C, crash-point injection |
| `tools/inspect.cpp`, `tools/viewer_template.h` | `durablekv_inspect`: read-only snapshot as JSON or self-contained HTML |

## On-disk files

| file | contents |
|---|---|
| `NNNNNN.wal` | write-ahead log (see [wal_format.md](wal_format.md)) |
| `NNNNNN.sst` | immutable sorted table |
| `MANIFEST` | snapshot of live tables per level, `next_file_no`, `last_seq`, `log_no` |
| `LOCK` | `flock`ed for the lifetime of an open database |

File numbers come from one counter, so every name is unique and never reused.

## SSTable format

```
[data block 0][crc] … [data block n][crc] [filter][crc] [index block][crc] [footer 52 B]
```

- **Data blocks** (~4 KiB): prefix-compressed entries with a restart point every 16 entries. A lookup binary-searches the restart array, then scans at most 16 entries. Each entry stores `seq << 8 | type`.
- **Index block:** one entry per data block (last key → offset, size). Held in memory after open.
- **Filter:** one Bloom filter over every key in the table (10 bits/key, 6 probes, about 1% false positives; measured in tests). Held in memory.
- **Footer:** handles for index and filter, entry count, a checksum of those fields, and a magic number.
- Every block is followed by a masked CRC32C; a mismatch is reported as `Corruption`, never returned as data.

## Write path

1. Validate sizes.
2. Append the record to the WAL and `fdatasync` (when `sync_writes`). **This is the acknowledgement point.** If it fails, the database becomes read-only.
3. Insert into the memtable.
4. If the memtable reaches `memtable_bytes`, flush:
   1. Stream the memtable into a new SSTable; `fsync` it; `fsync` the directory. *(crash point `flush:after_table`)*
   2. Create the next WAL, so the log numbered `log_no` starts empty. *(crash point `flush:after_new_wal`)*
   3. Write the new MANIFEST atomically. **This rename is the commit point.** *(crash point `flush:after_manifest`)*
   4. Delete WALs numbered below `log_no`, open the new table, clear the memtable.
5. Run compactions while any level's score is ≥ 1.

## Read path

1. Memtable (a tombstone here means "deleted").
2. L0 files whose range contains the key, **newest file first** (L0 files may overlap).
3. For L1 and deeper, binary-search the level for the single file whose range contains the key.
4. In each table: Bloom filter → index binary search → block (via the cache) → in-block search.

The first hit wins. A tombstone hit means "not found" and stops the search, so a deleted key never reappears from an older level.

## Compaction

Leveled. L0 is compacted into L1 when it has 4 files (L0 files overlap, so all of them move together). Level *n* ≥ 1 is compacted when its size exceeds its target (L1 = 10 MiB, ×10 per level). One file is picked per round, rotating through the key space via a per-level pointer, and merged with the overlapping files from the next level through the merging iterator, which keeps only the highest-sequence version of each key. Output is split at about 2 MiB per file.

**Tombstones are dropped only when no deeper level overlaps the compaction's key range.** Dropping one earlier would resurrect an older value stored below it. A file with nothing to merge against just changes level in the MANIFEST (a trivial move, no I/O).

`compact()` merges every table into the deepest non-empty level and drops all tombstones.

## Recovery (`Database::open`)

1. Create the directory if allowed; take the `LOCK` (a second opener gets `Busy`).
2. Read the MANIFEST (absent means a new database). A checksum failure aborts the open.
3. Scan the directory: delete `*.tmp`; delete `.sst` files the MANIFEST does not list (outputs of a flush or compaction that crashed before its commit); delete WALs below `log_no`. Advance `next_file_no` past every number on disk.
4. Open every listed table; a missing one is `Corruption`.
5. Replay remaining WALs in order into a fresh memtable, recording bytes discarded from torn tails.
6. If anything was recovered, flush it to an L0 table and start a new WAL; otherwise just start a new WAL. Either way no append ever follows a torn record.

## Crash-point analysis

| crash at | on disk | recovery |
|---|---|---|
| mid-WAL-append | torn record at WAL tail | tail discarded; the write was never acknowledged |
| after WAL fsync, before memtable | complete record | replayed; the write was acknowledged and survives |
| `flush:after_table` | orphan `.sst`, MANIFEST unchanged | orphan deleted; WAL replayed |
| `flush:after_new_wal` | orphan `.sst`, new empty WAL, old MANIFEST | orphan deleted; both WALs replayed |
| `flush:after_manifest` | MANIFEST committed, old WAL not yet deleted | old WAL is below `log_no`, deleted |
| `compaction:after_tables` | orphan outputs, MANIFEST unchanged | orphans deleted; inputs still live |
| `compaction:after_manifest` | MANIFEST committed, inputs not yet deleted | inputs are unlisted, deleted |

The invariant behind all of it: **a file becomes reachable only through a MANIFEST rename, and nothing is deleted until the MANIFEST that stops referencing it is durable.**

## Invariants

- Sequence numbers increase strictly in commit order; the memtable keeps the highest per key.
- L1+ are sorted and non-overlapping; for any key, a version at level *n* is newer than one at level *n+1*.
- L0 file numbers order versions: higher is newer.
- A tombstone is never dropped while a deeper level might hold an older version of its key.
- Every block read from disk is checksum-verified before use.
- No WAL record is appended after a record that failed to write.

## Testing

| suite | what it checks |
|---|---|
| `coding_test`, `file_test` | varints, CRC32C test vectors, RAII, atomic replace, directory lock |
| `wal_test` | round trips; truncation at **every byte offset**; **every single-bit flip**; zero-filled tails; huge length fields; checksum-valid but undecodable record |
| `sstable_test` | memtable, Bloom false-positive rate, LRU cache, table lookups/scans/seeks, corrupt block/footer/truncated file |
| `database_test` | reopen, many flushes and compactions, overwrites, tombstones, scans, lock contention, torn WAL tail, orphan cleanup, corrupt MANIFEST, Bloom effectiveness, compaction policy |
| `differential_test` | 8 seeds × 30,000 random operations (put/delete/get/scan/flush/compact/reopen) compared against `std::map` |
| `crash_test` | forked child workload with `sync_writes` on, killed by `SIGKILL` at random points or by `_exit` at 5 injected crash points, repeated on the same directory; checks every acknowledged write is present, no phantom data, and the in-flight write is applied atomically or not at all |

The `asan` preset (AddressSanitizer + UBSan, `-fno-sanitize-recover`) is the default for every run. Project code compiles with `-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror`.

**Mutation check:** deleting the MANIFEST write from the flush path makes 5 of the 7 crash tests fail, confirming the harness detects a real durability bug. (`Crash.ThousandAckedWritesSurviveKill9` did *not* fail under that mutation: with a single kill and later compactions rewriting the MANIFEST, it is weaker than the repeated-crash tests.)

## Guarantees and non-guarantees

**Guaranteed (and tested against process crashes):** with `sync_writes = true`, once `put`/`remove` returns OK the write survives a process kill, including a kill during flush or compaction. Recovery never exposes a torn record, and a corrupt block is reported rather than returned.

**Not guaranteed / not tested:**
- Power loss or kernel crash. The design issues the right `fsync` calls, but tests cannot simulate losing the page cache, and some storage devices ignore flush requests.
- Concurrency beyond a single mutex; there is no multi-threaded stress test or TSan run.
- Snapshots, transactions, atomic multi-key batches.
- Background compaction: flushes and compactions run on the calling thread, so the unlucky write pays for them.
- Mid-log WAL corruption that is followed by valid records (see [wal_format.md](wal_format.md)).
- Compression, encryption, backup, and online format upgrades.

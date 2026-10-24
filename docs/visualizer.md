# Visualizer: `durablekv_inspect`

A read-only tool that turns a database directory into one self-contained HTML page (or JSON), so you can *see* the LSM tree, the write path and the flush/compaction history.

## Use

```sh
cmake --preset release && cmake --build --preset release

# 1. One-off snapshot of any database directory
~/.cache/durablekv-build/release/tools/durablekv_inspect ./data --html view.html

# 2. Live view: rewrites view.html every second; the page refreshes itself
~/.cache/durablekv-build/release/tools/durablekv_inspect ./data --html view.html --watch

# 3. Add the event timeline: open the database with Options::event_log_path set,
#    then point the tool at that file
~/.cache/durablekv-build/release/tools/durablekv_inspect ./data --html view.html \
    --events ./data-events.jsonl --watch

# Plain-text summary or machine-readable output
durablekv_inspect ./data
durablekv_inspect ./data --json
```

To see a realistic tree quickly, run the benchmark and keep its output (`--keep` also skips the final full compaction so the tree keeps the shape the workload gave it):

```sh
durablekv_bench --num=300000 --dir=/tmp/dkv-demo/db --event_log=/tmp/dkv-demo/events.jsonl --keep
durablekv_inspect /tmp/dkv-demo/db/random --events /tmp/dkv-demo/events.jsonl --html /tmp/dkv-demo/view.html
```

Options: `--memtable-bytes=N`, `--l0-trigger=N`, `--l1-bytes=N`, `--multiplier=N` tell the tool what compaction thresholds the database was opened with (defaults match `Options`); they only affect the "levels vs triggers" bars.

## What the page shows

| section | reads from | what to look for |
|---|---|---|
| Summary cards | MANIFEST, event log | entries, tables, bytes, last sequence, flush and compaction counts |
| Write path | live WAL | records and bytes not yet flushed, which approximates memtable fill; torn-tail bytes recovery would discard |
| LSM tree | MANIFEST | one row per level. Each box is an SSTable, positioned by its key range. **L0 boxes overlap** (stacked in lanes); **L1 and deeper tile without overlap**. Shade shows size. Click a box for its entry count, size and key range |
| Levels vs triggers | MANIFEST | fill bar per level against its compaction trigger; red means a compaction is due |
| Timeline | event log | one bar per flush (blue), compaction (orange) or trivial move (grey); bar height grows with bytes; the table lists the latest events with inputs, outputs and durations |

Horizontal position uses the **rank** of each file's boundary keys, not byte values, so overlap and tiling are always exact even for keys that share long prefixes. It means box width shows how many distinct key boundaries a table spans, not its byte size; size is shown by shade and in the tooltip.

## Why it costs the engine nothing

1. **It is a separate program.** The engine library contains no inspector code. It reads the files the engine already writes: the MANIFEST (replaced atomically, so always consistent), the WAL (replay is read-only), and the optional event log.
2. **It never opens the database.** No lock is taken and nothing in the directory is written, so it can watch a live database. A test (`Inspect.DoesNotModifyTheDatabaseDirectory`) checks the directory listing and file sizes are identical before and after, and another runs it against a database that is still open.
3. **The only engine change is the optional event log**, enabled by `Options::event_log_path` (off by default). It fires on flushes, compactions and opens: about once per 4 MiB of writes. Nothing was added to `put` or `get`. With the log off the cost is one null-pointer check per event; with it on, one small buffered `write()` (no fsync, errors ignored, outside the commit path).

The measured overhead is in [benchmarks.md](benchmarks.md#event-log-overhead).

## Limitations

- The page is a snapshot, not a stream; `--watch` refreshes once a second.
- The memtable's exact size is not on disk, so the write-path bar uses WAL bytes as a proxy.
- Keys are shown with non-printable bytes as `·`, truncated at 28 characters.
- The event log only contains events from databases opened with `event_log_path` set; earlier history is not reconstructed.

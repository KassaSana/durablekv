# Benchmarks

All numbers below were measured, not estimated. Raw output is reproduced verbatim from one run.

## Setup

| | |
|---|---|
| CPU | 12th Gen Intel Core i5-12500H (16 logical cores visible to WSL2) |
| RAM | 11 GiB visible to WSL2 |
| OS | WSL2 Ubuntu 24.04, kernel 6.18.33.2-microsoft-standard-WSL2 |
| Compiler / build | g++ 13.3, `release` preset (`RelWithDebInfo`, `-O2 -g`) |
| Storage | ext4 virtual disk inside WSL2 (`/tmp`), not `/mnt/c` |
| Workload | 1,000,000 keys, 16-byte keys, 100-byte random values, single thread |
| Engine config | defaults: 4 MiB memtable, 4 KiB blocks, 10-bit Bloom filters, 8 MiB block cache, L0 trigger 4, L1 target 10 MiB, ×10 per level |

Reproduce:

```sh
cmake --preset release && cmake --build --preset release
~/.cache/durablekv-build/release/benchmarks/durablekv_bench --num=1000000 --reads=200000 --sync_num=5000
```

Each operation is timed individually with `steady_clock`, so the percentiles include timer overhead (tens of nanoseconds).

## Results (1M keys)

| workload | ops | ops/sec | avg µs | p50 µs | p99 µs | p99.9 µs | notes |
|---|---:|---:|---:|---:|---:|---:|---|
| fillseq (sync off) | 1,000,000 | 444,040 | 2.23 | 0.77 | 1.95 | 11.43 | write-amp 3.11, 12 compactions |
| fillrandom (sync off) | 1,000,000 | 202,292 | 4.92 | 0.99 | 2.54 | 14.71 | write-amp 6.76, 50 compactions |
| overwrite (sync off) | 1,000,000 | 146,771 | 6.79 | 1.00 | 3.00 | 15.41 | cumulative write-amp 7.91, files/level 0/5/51/10/0/0/0 |
| readrandom (hits, 8 MiB cache) | 200,000 | 226,559 | 4.39 | 3.99 | 9.05 | 43.28 | 200,000 found, block-cache hit rate 6.6% |
| readmissing (Bloom on) | 200,000 | 2,264,738 | 0.42 | 0.30 | 4.59 | 7.00 | 0.025 data blocks touched/lookup, 0.016 read from disk |
| readmissing (Bloom off) | 200,000 | 41,116 | 24.26 | 18.36 | 96.55 | 1068.50 | 4.614 data blocks touched/lookup, 3.111 read from disk |
| scan 100 keys | 2,000 | 15,944 | 62.68 | 51.40 | 280.28 | 1223.35 | 1,594,423 keys/sec |
| fillrandom (sync on, fdatasync per write) | 5,000 | 702 | 1423.38 | 900.44 | 12347.95 | 13967.47 | |

After full compaction: 110.9 MiB on disk for 110.6 MiB of live key+value data (space amplification 1.00), cumulative write amplification 8.41.

## What the numbers say

- **Bloom filters.** Lookups for absent keys (odd numbers, which fall inside every table's key range so range checks can't help) run **55× faster** with filters (2.26M vs 41.1K ops/s) and p99 latency drops from 96.6 µs to 4.6 µs. A lookup touches 0.025 data blocks with filters versus 4.6 without.
- **Durable writes cost a disk flush each.** With `fdatasync` before every acknowledgement, throughput is 702 writes/s versus 202,292 with sync off. That is the price of the guarantee, and it is dominated by the virtual disk's flush latency (p50 0.9 ms). Group commit would be the next optimisation; it is not implemented.
- **Block cache hit rate is only 6.6% on uniform random reads.** The 8 MiB cache covers about 7% of the 111 MiB dataset, and uniform random access has no locality to exploit. Reported as measured; a skewed (Zipfian) workload would show a higher hit rate but was not benchmarked.
- **Write amplification** is 3.1 for sequential fill (the WAL plus flush plus a few merges), 6.8 for random fill, and 8.4 cumulative after overwrites and a full compaction. These are bytes written to disk per user byte, from engine counters.
- **Tail latency on writes** (p99.9 ≈ 15 µs) is low because flushes and compactions run inline on the writing thread: the occasional write that triggers one pays for it, and that cost is concentrated beyond p99.9 and in the maximum, which is not reported here. A background compaction thread is not implemented.

## Caveats

- Single run on one laptop under WSL2; no repetition or confidence intervals. Treat ratios as meaningful and absolute figures as indicative.
- `sync off` runs use the OS page cache and do not survive a crash; they measure engine overhead, not durability.
- Not compared against RocksDB or LevelDB on this machine, so no claim is made about relative speed.
- Single-threaded: there is no concurrent-reader or multi-writer benchmark.

## Event-log overhead

The visualizer's only engine change is the optional event log ([visualizer.md](visualizer.md)). It adds nothing to `put` or `get`; it fires on flushes, compactions and opens. Two measurements:

**1. Direct cost of one event** (100,000 `EventLog::emit` calls of a flush event, including the `write()` syscall, three runs): **1.12 to 1.14 µs per event**. A 1M-key fillrandom plus overwrite run produced 239 events, so the log's total cost is about **0.3 ms** over a run lasting several seconds, and each event is about 0.005% of the 15 to 30 ms flush that triggers it. With the log off the cost is a null-pointer check per event.

**2. End-to-end A/B, which turned out too noisy to resolve small differences.** Three rounds of `durablekv_bench --num=1000000` for: the engine at the commit before the event log (`base`), the current engine with the log off (`off`), and with it on (`on`). Ops/sec per round:

| workload | base | off | on |
|---|---|---|---|
| fillseq | 292,810 / 135,078 / 242,001 | 157,035 / 177,781 / 193,252 | 202,568 / 126,165 / 252,346 |
| fillrandom (sync off) | 144,535 / 63,115 / 120,326 | 150,999 / 81,153 / 85,250 | 104,994 / 92,833 / 122,473 |
| overwrite (sync off) | 51,379 / 46,306 / 89,956 | 74,294 / 44,058 / 87,473 | 85,764 / 85,784 / 91,665 |
| readrandom (never touches the log) | 204,101 / 104,632 / 136,792 | 183,817 / 125,345 / 132,640 | 114,151 / 133,735 / 139,676 |

The same configuration varies by about 2× from round to round (this series ran on a noisier machine state than the main results above, so absolute numbers are lower), and the spread on `readrandom`, which cannot touch the log, is as large as on the writes. The medians do not move consistently in either direction. **This A/B therefore shows no large effect but cannot demonstrate an effect under roughly 2×; the claim of negligible overhead rests on measurement 1 and on the design (no code added to the put/get path).**

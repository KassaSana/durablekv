# WAL design

Implementation: [src/wal.h](../src/wal.h), [src/wal.cpp](../src/wal.cpp). Tests: [tests/wal_test.cpp](../tests/wal_test.cpp).

## 1. Record layout

```
offset  size  field
0       4     crc      masked CRC32C of bytes [4, 8 + len)   (len field + payload)
4       4     len      payload length in bytes
8       1     type     0 = delete (tombstone), 1 = put
9       8     seq      sequence number, assigned in commit order
17      v     klen     varint
..      klen  key
..      v     vlen     varint (0 for deletes)
..      vlen  value
```

- **Header** is 8 bytes (`crc`, `len`); **payload** is `len` bytes starting at offset 8.
- Smallest legal payload is 11 bytes (type + seq + two one-byte varints), which lets replay reject `len = 0` (a zero-filled tail) without computing a checksum.
- **Limits:** keys up to 64 KiB and values up to 64 MiB are accepted; larger inputs return `InvalidArgument` before anything is written. Both fit comfortably in a 32-bit `len`.
- **Operation type** is one byte. A delete carries an empty value and is stored as a tombstone, so it can shadow older versions in SSTables.
- **Variable-length integers** (LEB128) for key and value lengths, because most keys and values are short. The two fixed-width fields (`crc`, `len`) stay fixed so replay can read the header without parsing.

## 2. Byte order

All integers are **little-endian on disk**, decided explicitly so files are portable across hosts. Values are assembled byte by byte in [src/util/coding.h](../src/util/coding.h), never by casting a `char*` to a wider type, which would be undefined behaviour (strict aliasing, alignment).

## 3. Checksum

- **CRC32C** (Castagnoli), software slicing-by-8, checked against the RFC 3720 test vectors. Chosen for its strong burst-error detection and because it is the polynomial with hardware support on x86 and ARM if speed is ever needed.
- It covers the **length field and the whole payload**. If the length were excluded, a corrupted `len` could point at a different span of bytes whose own checksum was never verified. Including it means any damaged length is caught.
- The checksum is **masked** before storage so a CRC taken over data that itself contains CRCs does not degrade.
- It sits at the **front** of the record so replay can fail fast on the header.
- Not covered: nothing. Every byte of a record is either the CRC itself or covered by it. A flipped bit in the CRC field fails the comparison; the test suite flips every bit of a log and checks each one is caught.

## 4. Recovery

Replay reads records in order and stops at the first record that cannot be accepted:

| situation | what it looks like | outcome |
|---|---|---|
| Fewer than 8 bytes left | truncated header | stop, tail discarded |
| `len` smaller than minimum | zero-filled or garbage tail | stop, tail discarded |
| `len` larger than the bytes left | torn write cut the record short | stop, tail discarded |
| Checksum mismatch | torn or corrupted record | stop, tail discarded |
| Checksum matches but payload does not decode | genuine corruption or a bug | **error**, open fails |

- **Partial record at the end** (4 KiB claimed, 100 bytes present): a crash interrupted the append. The record was never acknowledged, so dropping it loses nothing that was promised.
- **Bad checksum followed by valid records:** a different situation in principle. Mid-log damage may mean acknowledged writes after it exist, but replay cannot tell damage from a torn tail, so by default it **stops at the first bad record and ignores everything after it**. `Options::strict_wal_recovery = true` makes `open()` fail instead, reporting the offset, so a human decides. This is a documented limitation (section 6).
- **Bytes after the bad tail:** recovery never appends behind them. After replay, the recovered entries are flushed to an SSTable and a **fresh WAL** is started; the old WAL is deleted once the new MANIFEST is durable. Nothing is ever appended after a torn record.

## 5. Durability policy

- A `put()` is **acknowledged** when `write()` has returned and then `fdatasync()` has returned on the WAL file, in that order, before the memtable is updated. With `sync_writes = false` the acknowledgement comes after `write()` only and there is no crash guarantee.
- **`fdatasync` vs `fsync`:** appends need the data and the new file size, which `fdatasync` provides; it skips timestamp-only metadata updates and is cheaper. Files that are published by rename (SSTables, MANIFEST) use `fsync`.
- **New files:** when a WAL is created, its directory is fsynced so the directory entry survives a crash. SSTables are fsynced, then the directory is fsynced, then the MANIFEST that names them is written atomically (tmp file, fsync, rename, fsync directory).
- **After any WAL I/O error** the writer refuses further appends, and the database goes read-only. A partially written record may now be at the tail, and anything appended after it would be unreachable on replay; a failed `fsync` can also leave the page cache and disk disagreeing, so retrying is unsafe.
- **Process crash (`kill -9`) vs power loss:** the test suite verifies process crashes only. After a process crash the kernel still holds the page cache, so the tests demonstrate correct *ordering and recovery logic*, not that bytes reached stable media. Power-loss safety rests on the `fdatasync`/`fsync`/directory-fsync sequence above and on the storage honouring flushes; it is **not tested here** and not claimed.

## 6. Known limitations

- Mid-log corruption is indistinguishable from a torn tail, so valid records after a damaged one are dropped in non-strict mode.
- One WAL record per write; no batching and no group commit, so durable throughput is bounded by one `fdatasync` per write.
- No log compression or encryption.
- Power-loss behaviour depends on the filesystem and device honouring flush requests; not verified by tests.

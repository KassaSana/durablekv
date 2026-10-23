// Write-ahead log.
//
// Record layout (all integers little-endian):
//
//   +---------+---------+------+---------+-----------+-----+-----------+-------+
//   | crc  u32| len  u32| type | seq  u64| klen var  | key | vlen var  | value |
//   +---------+---------+------+---------+-----------+-----+-----------+-------+
//   |<- header (8) ---->|<----------------------- payload (len bytes) -------->|
//
// crc is the masked CRC32C of the len field plus the payload, so a corrupted length
// is detected rather than trusted. A record is acknowledged only after it has been
// written and fdatasync has returned (when sync is enabled).
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>

#include "durablekv/status.h"
#include "format.h"
#include "storage/file.h"

namespace durablekv {

constexpr size_t kWalHeaderSize = 8;
constexpr size_t kWalMinPayload = 1 + 8 + 1 + 1;  // type + seq + two empty varints

struct WalRecord {
  uint64_t seq = 0;
  ValueType type = ValueType::kValue;
  std::string_view key;
  std::string_view value;
};

// Appends one encoded record (header + payload) to dst.
void encode_wal_record(std::string* dst, uint64_t seq, ValueType type, std::string_view key,
                       std::string_view value);

class WalWriter {
 public:
  WalWriter() = default;

  // Creates a new, empty log at path and makes its directory entry durable.
  static Status create(const fs::path& path, bool sync, WalWriter* out);

  // Appends a record and, if sync is on, fdatasyncs before returning. After any I/O
  // error the writer refuses further appends: a partially written record may now sit
  // at the tail, and anything appended after it would be unreachable on replay.
  Status add(uint64_t seq, ValueType type, std::string_view key, std::string_view value);

  Status sync();
  Status close();

  uint64_t bytes_written() const { return bytes_written_; }
  const fs::path& path() const { return file_.path(); }

 private:
  File file_;
  bool sync_ = true;
  std::string buf_;
  uint64_t bytes_written_ = 0;
  Status error_;
};

struct WalReplayStats {
  uint64_t records = 0;
  uint64_t valid_bytes = 0;  // offset just past the last intact record
  uint64_t file_bytes = 0;
  std::string stop_reason;  // empty if the whole file was intact
};

// Calls fn for every intact record in order. Replay stops at the first record that is
// truncated or fails its checksum: that is what a torn write at the tail looks like.
// Bytes past valid_bytes are reported, not deleted; the caller decides what to do.
// A record whose checksum matches but which does not decode is a Corruption error.
Status replay_wal(const fs::path& path, const std::function<Status(const WalRecord&)>& fn,
                  WalReplayStats* stats);

}  // namespace durablekv

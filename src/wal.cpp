#include "wal.h"

#include "util/coding.h"
#include "util/crc32c.h"

#include <utility>

namespace durablekv {

void encode_wal_record(std::string* dst, uint64_t seq, ValueType type, std::string_view key,
                       std::string_view value) {
  const size_t header_at = dst->size();
  dst->append(kWalHeaderSize, '\0');
  dst->push_back(static_cast<char>(type));
  put_fixed64(dst, seq);
  put_length_prefixed(dst, key);
  put_length_prefixed(dst, value);

  const size_t payload_len = dst->size() - header_at - kWalHeaderSize;
  char* header = dst->data() + header_at;
  encode_fixed32(header + 4, static_cast<uint32_t>(payload_len));
  const uint32_t crc = crc32c::extend(0, header + 4, 4 + payload_len);
  encode_fixed32(header, crc32c::mask(crc));
}

Status WalWriter::create(const fs::path& path, bool sync, WalWriter* out) {
  WalWriter w;
  w.sync_ = sync;
  Status s = File::open(path, File::Mode::kTruncate, &w.file_);
  // The new file's directory entry must be durable, or a crash could lose the whole log.
  if (s.ok()) s = sync_dir(path.parent_path());
  if (s.ok()) *out = std::move(w);
  return s;
}

Status WalWriter::add(uint64_t seq, ValueType type, std::string_view key,
                      std::string_view value) {
  if (!error_.ok()) return error_;
  buf_.clear();
  encode_wal_record(&buf_, seq, type, key, value);
  Status s = file_.append(buf_);
  if (s.ok() && sync_) s = file_.sync();
  if (!s.ok()) {
    error_ = s;
    return s;
  }
  bytes_written_ += buf_.size();
  return s;
}

Status WalWriter::sync() {
  if (!error_.ok()) return error_;
  Status s = file_.sync();
  if (!s.ok()) error_ = s;
  return s;
}

Status WalWriter::close() { return file_.close(); }

namespace {

bool decode_payload(std::string_view payload, WalRecord* rec) {
  if (payload.size() < 9) return false;
  const auto type = static_cast<uint8_t>(payload[0]);
  if (!valid_value_type(type)) return false;
  rec->type = static_cast<ValueType>(type);
  payload.remove_prefix(1);
  if (!get_fixed64(&payload, &rec->seq)) return false;
  if (!get_length_prefixed(&payload, &rec->key)) return false;
  if (!get_length_prefixed(&payload, &rec->value)) return false;
  return payload.empty();
}

}  // namespace

Status replay_wal(const fs::path& path, const std::function<Status(const WalRecord&)>& fn,
                  WalReplayStats* stats) {
  *stats = WalReplayStats{};
  std::string data;
  Status s = read_file(path, &data);
  if (!s.ok()) return s;
  stats->file_bytes = data.size();

  size_t pos = 0;
  while (pos < data.size()) {
    const size_t left = data.size() - pos;
    if (left < kWalHeaderSize) {
      stats->stop_reason = "truncated header";
      break;
    }
    const char* header = data.data() + pos;
    const uint32_t len = decode_fixed32(header + 4);
    if (len < kWalMinPayload || len > left - kWalHeaderSize) {
      // Either a torn write cut the record short, or the length itself is garbage
      // (e.g. a zero-filled tail). The checksum below cannot be computed either way.
      stats->stop_reason = len < kWalMinPayload ? "invalid length" : "truncated record";
      break;
    }
    const uint32_t expected = crc32c::unmask(decode_fixed32(header));
    const uint32_t actual = crc32c::extend(0, header + 4, 4 + size_t{len});
    if (expected != actual) {
      stats->stop_reason = "checksum mismatch";
      break;
    }
    WalRecord rec;
    if (!decode_payload(std::string_view(header + kWalHeaderSize, len), &rec)) {
      return Status::Corruption("WAL record with valid checksum does not decode at offset " +
                                std::to_string(pos) + " in " + path.string());
    }
    s = fn(rec);
    if (!s.ok()) return s;
    pos += kWalHeaderSize + len;
    stats->records++;
    stats->valid_bytes = pos;
  }
  return Status::OK();
}

}  // namespace durablekv

#include "version.h"

#include "storage/file.h"
#include "util/coding.h"
#include "util/crc32c.h"

namespace durablekv {
namespace {

constexpr std::string_view kManifestMagic = "DKVMAN01";

}  // namespace

uint64_t VersionState::level_bytes(int level) const {
  uint64_t total = 0;
  for (const FileMeta& f : levels[static_cast<size_t>(level)]) total += f.size;
  return total;
}

std::string encode_manifest(const VersionState& v) {
  std::string out(kManifestMagic);
  put_varint64(&out, v.next_file_no);
  put_varint64(&out, v.last_seq);
  put_varint64(&out, v.log_no);
  for (const auto& level : v.levels) {
    put_varint64(&out, level.size());
    for (const FileMeta& f : level) {
      put_varint64(&out, f.number);
      put_varint64(&out, f.size);
      put_varint64(&out, f.entries);
      put_length_prefixed(&out, f.smallest);
      put_length_prefixed(&out, f.largest);
    }
  }
  put_fixed32(&out, crc32c::mask(crc32c::value(out)));
  return out;
}

Status decode_manifest(std::string_view data, VersionState* v) {
  if (data.size() < kManifestMagic.size() + 4 || data.substr(0, kManifestMagic.size()) != kManifestMagic) {
    return Status::Corruption("bad manifest header");
  }
  const std::string_view body = data.substr(0, data.size() - 4);
  if (crc32c::unmask(decode_fixed32(data.data() + body.size())) != crc32c::value(body)) {
    return Status::Corruption("manifest checksum mismatch");
  }
  std::string_view in = body.substr(kManifestMagic.size());
  VersionState out;
  bool ok = get_varint64(&in, &out.next_file_no) && get_varint64(&in, &out.last_seq) &&
            get_varint64(&in, &out.log_no);
  for (auto& level : out.levels) {
    uint64_t count = 0;
    ok = ok && get_varint64(&in, &count) && count <= in.size();
    for (uint64_t i = 0; ok && i < count; ++i) {
      FileMeta f;
      std::string_view lo;
      std::string_view hi;
      ok = get_varint64(&in, &f.number) && get_varint64(&in, &f.size) &&
           get_varint64(&in, &f.entries) && get_length_prefixed(&in, &lo) &&
           get_length_prefixed(&in, &hi);
      f.smallest.assign(lo);
      f.largest.assign(hi);
      level.push_back(std::move(f));
    }
  }
  if (!ok || !in.empty()) return Status::Corruption("manifest does not decode");
  *v = std::move(out);
  return Status::OK();
}

Status write_manifest(const std::filesystem::path& dir, const VersionState& v) {
  return write_file_atomic(dir / kManifestName, encode_manifest(v));
}

Status read_manifest(const std::filesystem::path& dir, VersionState* v, bool* exists) {
  std::string data;
  Status s = read_file(dir / kManifestName, &data);
  if (s.is_not_found()) {
    *exists = false;
    return Status::OK();
  }
  if (!s.ok()) return s;
  *exists = true;
  return decode_manifest(data, v);
}

std::vector<FileMeta> overlapping_files(const std::vector<FileMeta>& level, std::string_view lo,
                                        std::string_view hi) {
  std::vector<FileMeta> out;
  for (const FileMeta& f : level) {
    if (ranges_overlap(f.smallest, f.largest, lo, hi)) out.push_back(f);
  }
  return out;
}

}  // namespace durablekv

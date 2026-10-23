// The set of live SSTables, and the MANIFEST file that makes it durable.
//
// The whole state is small (one line per file), so the manifest is a full snapshot
// rewritten on every change via write-tmp/fsync/rename/fsync-dir. The rename is the
// commit point of every flush and compaction: before it, new tables are invisible
// orphans; after it, the old inputs are garbage.
//
// Level invariants:
//   L0: files may overlap; a higher file number is newer.
//   L1+: files are sorted by key and do not overlap.
//   For any key, a version in Ln is newer than any version in Ln+1.
#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "durablekv/status.h"
#include "format.h"

namespace durablekv {

struct FileMeta {
  uint64_t number = 0;
  uint64_t size = 0;
  uint64_t entries = 0;
  std::string smallest;
  std::string largest;
};

struct VersionState {
  uint64_t next_file_no = 1;
  uint64_t last_seq = 0;
  uint64_t log_no = 0;  // WAL files numbered below this are obsolete
  std::array<std::vector<FileMeta>, kNumLevels> levels;

  uint64_t level_bytes(int level) const;
};

constexpr char kManifestName[] = "MANIFEST";

std::string encode_manifest(const VersionState& v);
Status decode_manifest(std::string_view data, VersionState* v);

Status write_manifest(const std::filesystem::path& dir, const VersionState& v);
// Sets *exists = false (and returns OK) if there is no manifest yet.
Status read_manifest(const std::filesystem::path& dir, VersionState* v, bool* exists);

inline bool ranges_overlap(std::string_view a_lo, std::string_view a_hi, std::string_view b_lo,
                           std::string_view b_hi) {
  return !(a_hi < b_lo || b_hi < a_lo);
}

// Files in a sorted, non-overlapping level that intersect [lo, hi].
std::vector<FileMeta> overlapping_files(const std::vector<FileMeta>& level, std::string_view lo,
                                        std::string_view hi);

}  // namespace durablekv

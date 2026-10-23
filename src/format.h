// Types and limits shared by the WAL, memtable and SSTables.
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

namespace durablekv {

enum class ValueType : uint8_t {
  kDeletion = 0,  // tombstone: the key was removed at this sequence number
  kValue = 1,
};

inline bool valid_value_type(uint8_t t) { return t <= 1; }

// Limits keep every length comfortably inside a 32-bit record length.
constexpr size_t kMaxKeySize = 64 * 1024;
constexpr size_t kMaxValueSize = 64 * 1024 * 1024;

constexpr int kNumLevels = 7;

// Sequence numbers fit in 56 bits so (seq << 8 | type) fits in one fixed64 tag.
constexpr uint64_t kMaxSequence = (uint64_t{1} << 56) - 1;

inline uint64_t pack_tag(uint64_t seq, ValueType type) {
  return (seq << 8) | static_cast<uint64_t>(type);
}

inline std::string file_name(uint64_t number, const char* ext) {
  std::string n = std::to_string(number);
  if (n.size() < 6) n.insert(0, 6 - n.size(), '0');
  return n + "." + ext;
}

inline std::filesystem::path wal_path(const std::filesystem::path& dir, uint64_t n) {
  return dir / file_name(n, "wal");
}

inline std::filesystem::path table_path(const std::filesystem::path& dir, uint64_t n) {
  return dir / file_name(n, "sst");
}

}  // namespace durablekv

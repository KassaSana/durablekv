#include "bloom.h"

#include <algorithm>

#include "util/coding.h"

namespace durablekv {

// MurmurHash64A. Blocks are read with decode_fixed64, so results do not depend on the
// host's endianness and no unaligned loads happen.
uint64_t bloom_hash(std::string_view key) {
  constexpr uint64_t m = 0xc6a4a7935bd1e995ull;
  constexpr int r = 47;
  uint64_t h = 0x9747b28c5f3a1e27ull ^ (static_cast<uint64_t>(key.size()) * m);

  const char* p = key.data();
  size_t n = key.size();
  while (n >= 8) {
    uint64_t k = decode_fixed64(p);
    k *= m;
    k ^= k >> r;
    k *= m;
    h ^= k;
    h *= m;
    p += 8;
    n -= 8;
  }
  if (n > 0) {
    uint64_t tail = 0;
    for (size_t i = 0; i < n; ++i) {
      tail |= static_cast<uint64_t>(static_cast<unsigned char>(p[i])) << (8 * i);
    }
    h ^= tail;
    h *= m;
  }
  h ^= h >> r;
  h *= m;
  h ^= h >> r;
  return h;
}

namespace {

inline uint64_t second_hash(uint64_t h) { return ((h >> 32) | (h << 32)) | 1; }

}  // namespace

std::string BloomFilterBuilder::finish() const {
  if (bits_per_key_ <= 0) return {};
  // k = bits_per_key * ln(2) minimises the false-positive rate.
  const int k = std::clamp(bits_per_key_ * 69 / 100, 1, 30);
  const uint64_t bits =
      std::max<uint64_t>(64, static_cast<uint64_t>(hashes_.size()) *
                                 static_cast<uint64_t>(bits_per_key_));
  const uint64_t bytes = (bits + 7) / 8;
  const uint64_t nbits = bytes * 8;

  std::string out(static_cast<size_t>(bytes), '\0');
  for (uint64_t h : hashes_) {
    const uint64_t delta = second_hash(h);
    for (int i = 0; i < k; ++i) {
      const uint64_t pos = h % nbits;
      char& byte = out[static_cast<size_t>(pos / 8)];
      byte = static_cast<char>(byte | (1 << (pos % 8)));
      h += delta;
    }
  }
  out.push_back(static_cast<char>(k));
  return out;
}

bool bloom_may_contain(std::string_view filter, std::string_view key) {
  if (filter.size() < 2) return true;
  const int k = static_cast<unsigned char>(filter.back());
  if (k < 1 || k > 30) return true;  // unknown encoding: never produce a false negative
  const uint64_t nbits = static_cast<uint64_t>(filter.size() - 1) * 8;
  uint64_t h = bloom_hash(key);
  const uint64_t delta = second_hash(h);
  for (int i = 0; i < k; ++i) {
    const uint64_t pos = h % nbits;
    if ((static_cast<unsigned char>(filter[static_cast<size_t>(pos / 8)]) & (1u << (pos % 8))) ==
        0) {
      return false;
    }
    h += delta;
  }
  return true;
}

}  // namespace durablekv

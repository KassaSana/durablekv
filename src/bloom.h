// Bloom filter: lets a point lookup skip an SSTable that definitely lacks the key.
//
// Layout: [bit array][k: 1 byte]. Probes use double hashing over one 64-bit hash
// (Kirsch-Mitzenmacher): position_i = h1 + i * h2 (mod m). With 10 bits per key and
// k = 6 the theoretical false-positive rate is about 0.8%.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace durablekv {

uint64_t bloom_hash(std::string_view key);

class BloomFilterBuilder {
 public:
  explicit BloomFilterBuilder(int bits_per_key) : bits_per_key_(bits_per_key) {}

  void add_key(std::string_view key) { hashes_.push_back(bloom_hash(key)); }
  size_t num_keys() const { return hashes_.size(); }

  // Returns the encoded filter, or an empty string if filters are disabled.
  std::string finish() const;

 private:
  int bits_per_key_;
  std::vector<uint64_t> hashes_;
};

// False means the key is definitely absent. An empty or malformed filter matches all.
bool bloom_may_contain(std::string_view filter, std::string_view key);

}  // namespace durablekv

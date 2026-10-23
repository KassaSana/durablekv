// CRC32C (Castagnoli), software slicing-by-8.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace durablekv::crc32c {

// Returns the CRC32C of data, continuing from a previous crc (0 to start).
uint32_t extend(uint32_t crc, const char* data, size_t n);

inline uint32_t value(std::string_view data) { return extend(0, data.data(), data.size()); }

// A CRC stored next to the data it covers is masked, so that computing a CRC over a
// region that itself contains CRCs does not produce degenerate values.
constexpr uint32_t kMaskDelta = 0xa282ead8u;

inline uint32_t mask(uint32_t crc) { return ((crc >> 15) | (crc << 17)) + kMaskDelta; }

inline uint32_t unmask(uint32_t masked) {
  const uint32_t rot = masked - kMaskDelta;
  return (rot >> 17) | (rot << 15);
}

}  // namespace durablekv::crc32c

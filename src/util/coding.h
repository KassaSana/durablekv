// Little-endian fixed-width and varint encoding.
//
// Every multi-byte integer on disk goes through these helpers. They assemble values
// byte by byte, so they are independent of host endianness and never cast a char* to
// a wider type (no strict-aliasing or alignment UB).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace durablekv {

inline void encode_fixed32(char* dst, uint32_t v) {
  for (int i = 0; i < 4; ++i) {
    dst[i] = static_cast<char>((v >> (8 * i)) & 0xffu);
  }
}

inline void encode_fixed64(char* dst, uint64_t v) {
  for (int i = 0; i < 8; ++i) {
    dst[i] = static_cast<char>((v >> (8 * i)) & 0xffu);
  }
}

inline uint32_t decode_fixed32(const char* src) {
  const auto* p = reinterpret_cast<const unsigned char*>(src);
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

inline uint64_t decode_fixed64(const char* src) {
  const auto* p = reinterpret_cast<const unsigned char*>(src);
  uint64_t v = 0;
  for (int i = 0; i < 8; ++i) {
    v |= static_cast<uint64_t>(p[i]) << (8 * i);
  }
  return v;
}

inline void put_fixed32(std::string* dst, uint32_t v) {
  char buf[4];
  encode_fixed32(buf, v);
  dst->append(buf, sizeof(buf));
}

inline void put_fixed64(std::string* dst, uint64_t v) {
  char buf[8];
  encode_fixed64(buf, v);
  dst->append(buf, sizeof(buf));
}

// LEB128-style varint: 7 payload bits per byte, high bit set on all but the last byte.
inline void put_varint64(std::string* dst, uint64_t v) {
  while (v >= 0x80) {
    dst->push_back(static_cast<char>((v & 0x7f) | 0x80));
    v >>= 7;
  }
  dst->push_back(static_cast<char>(v));
}

inline void put_varint32(std::string* dst, uint32_t v) { put_varint64(dst, v); }

// Consumes a varint from the front of *input. Returns false (and leaves *input
// untouched) on truncation or on an encoding longer than 10 bytes.
inline bool get_varint64(std::string_view* input, uint64_t* value) {
  uint64_t result = 0;
  for (size_t i = 0; i < input->size() && i < 10; ++i) {
    const auto byte = static_cast<uint64_t>(static_cast<unsigned char>((*input)[i]));
    result |= (byte & 0x7f) << (7 * i);
    if ((byte & 0x80) == 0) {
      input->remove_prefix(i + 1);
      *value = result;
      return true;
    }
  }
  return false;
}

inline bool get_varint32(std::string_view* input, uint32_t* value) {
  uint64_t v = 0;
  std::string_view copy = *input;
  if (!get_varint64(&copy, &v) || v > UINT32_MAX) return false;
  *input = copy;
  *value = static_cast<uint32_t>(v);
  return true;
}

inline bool get_fixed64(std::string_view* input, uint64_t* value) {
  if (input->size() < 8) return false;
  *value = decode_fixed64(input->data());
  input->remove_prefix(8);
  return true;
}

inline bool get_fixed32(std::string_view* input, uint32_t* value) {
  if (input->size() < 4) return false;
  *value = decode_fixed32(input->data());
  input->remove_prefix(4);
  return true;
}

inline void put_length_prefixed(std::string* dst, std::string_view s) {
  put_varint64(dst, s.size());
  dst->append(s.data(), s.size());
}

inline bool get_length_prefixed(std::string_view* input, std::string_view* out) {
  std::string_view copy = *input;
  uint64_t len = 0;
  if (!get_varint64(&copy, &len) || len > copy.size()) return false;
  *out = copy.substr(0, static_cast<size_t>(len));
  copy.remove_prefix(static_cast<size_t>(len));
  *input = copy;
  return true;
}

}  // namespace durablekv

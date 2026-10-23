#include <gtest/gtest.h>

#include <cstdint>
#include <random>
#include <string>
#include <vector>

#include "util/coding.h"
#include "util/crc32c.h"

namespace durablekv {
namespace {

TEST(Coding, Fixed32IsLittleEndian) {
  std::string s;
  put_fixed32(&s, 0x04030201u);
  ASSERT_EQ(s.size(), 4u);
  EXPECT_EQ(s, std::string("\x01\x02\x03\x04", 4));
  EXPECT_EQ(decode_fixed32(s.data()), 0x04030201u);
}

TEST(Coding, Fixed64RoundTrip) {
  std::string s;
  const std::vector<uint64_t> values = {0, 1, 255, 256, UINT32_MAX, uint64_t{1} << 63,
                                        UINT64_MAX};
  for (uint64_t v : values) put_fixed64(&s, v);
  std::string_view in = s;
  for (uint64_t v : values) {
    uint64_t got = 0;
    ASSERT_TRUE(get_fixed64(&in, &got));
    EXPECT_EQ(got, v);
  }
  EXPECT_TRUE(in.empty());
}

TEST(Coding, VarintRoundTripAndLengths) {
  std::mt19937_64 rng(42);
  std::vector<uint64_t> values = {0, 1, 127, 128, 16383, 16384, UINT32_MAX, UINT64_MAX};
  for (int i = 0; i < 1000; ++i) values.push_back(rng() >> (rng() % 64));
  std::string s;
  for (uint64_t v : values) put_varint64(&s, v);
  std::string_view in = s;
  for (uint64_t v : values) {
    uint64_t got = 0;
    ASSERT_TRUE(get_varint64(&in, &got));
    EXPECT_EQ(got, v);
  }
  EXPECT_TRUE(in.empty());

  std::string one;
  put_varint64(&one, 127);
  EXPECT_EQ(one.size(), 1u);
  std::string max;
  put_varint64(&max, UINT64_MAX);
  EXPECT_EQ(max.size(), 10u);
}

TEST(Coding, TruncatedVarintIsRejectedWithoutConsuming) {
  std::string s;
  put_varint64(&s, uint64_t{1} << 40);
  for (size_t cut = 0; cut < s.size(); ++cut) {
    std::string_view in(s.data(), cut);
    uint64_t v = 0;
    EXPECT_FALSE(get_varint64(&in, &v)) << "cut=" << cut;
    EXPECT_EQ(in.size(), cut);
  }
}

TEST(Coding, OverlongVarintIsRejected) {
  const std::string s(11, '\x80');
  std::string_view in = s;
  uint64_t v = 0;
  EXPECT_FALSE(get_varint64(&in, &v));
}

TEST(Coding, Varint32RejectsValuesAbove32Bits) {
  std::string s;
  put_varint64(&s, uint64_t{1} << 33);
  std::string_view in = s;
  uint32_t v = 0;
  EXPECT_FALSE(get_varint32(&in, &v));
  EXPECT_EQ(in.size(), s.size());
}

TEST(Coding, LengthPrefixedRejectsLengthPastEnd) {
  std::string s;
  put_length_prefixed(&s, "hello");
  std::string_view in(s.data(), s.size() - 1);
  std::string_view out;
  EXPECT_FALSE(get_length_prefixed(&in, &out));
  in = s;
  ASSERT_TRUE(get_length_prefixed(&in, &out));
  EXPECT_EQ(out, "hello");
}

// Known-answer vectors from RFC 3720 (iSCSI) section B.4.
TEST(Crc32c, StandardVectors) {
  EXPECT_EQ(crc32c::value("123456789"), 0xe3069283u);
  EXPECT_EQ(crc32c::value(std::string(32, '\0')), 0x8a9136aau);
  EXPECT_EQ(crc32c::value(std::string(32, '\xff')), 0x62a8ab43u);
  std::string ascending(32, '\0');
  for (int i = 0; i < 32; ++i) ascending[static_cast<size_t>(i)] = static_cast<char>(i);
  EXPECT_EQ(crc32c::value(ascending), 0x46dd794eu);
}

TEST(Crc32c, ExtendMatchesOneShot) {
  std::string data;
  std::mt19937 rng(7);
  for (int i = 0; i < 1000; ++i) data.push_back(static_cast<char>(rng()));
  const uint32_t whole = crc32c::value(data);
  for (size_t split = 0; split <= data.size(); split += 37) {
    const uint32_t a = crc32c::extend(0, data.data(), split);
    EXPECT_EQ(crc32c::extend(a, data.data() + split, data.size() - split), whole);
  }
}

TEST(Crc32c, MaskRoundTripsAndChangesValue) {
  const uint32_t crc = crc32c::value("foo");
  EXPECT_NE(crc32c::mask(crc), crc);
  EXPECT_EQ(crc32c::unmask(crc32c::mask(crc)), crc);
  EXPECT_EQ(crc32c::unmask(crc32c::mask(crc32c::mask(crc))), crc32c::mask(crc));
}

TEST(Crc32c, DetectsEverySingleBitFlip) {
  const std::string data = "the quick brown fox jumps over the lazy dog";
  const uint32_t crc = crc32c::value(data);
  for (size_t i = 0; i < data.size(); ++i) {
    for (int bit = 0; bit < 8; ++bit) {
      std::string corrupt = data;
      corrupt[i] = static_cast<char>(corrupt[i] ^ (1 << bit));
      EXPECT_NE(crc32c::value(corrupt), crc);
    }
  }
}

}  // namespace
}  // namespace durablekv

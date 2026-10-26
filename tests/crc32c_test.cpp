// CRC32C (src/internal/crc32c.h): published check values, continuation across ranges, and the
// hardware path (where the build has one) against the software tables.
#include "internal/crc32c.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "doctest/doctest.h"

namespace {

using fe::detail::crc32c;
using fe::detail::crc32c_software;

std::uint32_t of_text(const std::string& text) {
  return crc32c(text.data(), text.size());
}

// A deterministic non-trivial byte pattern (xorshift).
std::vector<std::uint8_t> noise(std::size_t size, std::uint32_t seed) {
  std::vector<std::uint8_t> bytes(size);
  std::uint32_t state = seed;
  for (std::uint8_t& byte : bytes) {
    state ^= state << 13U;
    state ^= state >> 17U;
    state ^= state << 5U;
    byte = static_cast<std::uint8_t>(state & 0xFFU);
  }
  return bytes;
}

}  // namespace

TEST_CASE("CRC32C matches the published check values") {
  // "123456789" is the standard CRC check input; the 32-byte vectors are those of RFC 3720
  // appendix B.4 (iSCSI CRC32C).
  CHECK(of_text("123456789") == 0xE3069283U);
  CHECK(crc32c(nullptr, 0) == 0U);
  CHECK(of_text("") == 0U);
  CHECK(of_text("a") == 0xC1D04330U);
  const std::vector<std::uint8_t> zeros(32, 0x00);
  CHECK(crc32c(zeros.data(), zeros.size()) == 0x8A9136AAU);
  const std::vector<std::uint8_t> ones(32, 0xFF);
  CHECK(crc32c(ones.data(), ones.size()) == 0x62A8AB43U);
  std::vector<std::uint8_t> up(32);
  std::vector<std::uint8_t> down(32);
  for (std::size_t i = 0; i < 32; ++i) {
    up[i] = static_cast<std::uint8_t>(i);
    down[i] = static_cast<std::uint8_t>(31 - i);
  }
  CHECK(crc32c(up.data(), up.size()) == 0x46DD794EU);
  CHECK(crc32c(down.data(), down.size()) == 0x113FDB5CU);
}

TEST_CASE("CRC32C continues across ranges") {
  const std::vector<std::uint8_t> bytes = noise(1000, 7);
  const std::uint32_t whole = crc32c(bytes.data(), bytes.size());
  for (const std::size_t split : {std::size_t{0}, std::size_t{1}, std::size_t{7}, std::size_t{8},
                                  std::size_t{9}, std::size_t{500}, std::size_t{1000}}) {
    CAPTURE(split);
    const std::uint32_t first = crc32c(bytes.data(), split);
    CHECK(crc32c(bytes.data() + split, bytes.size() - split, first) == whole);
  }
}

TEST_CASE("CRC32C of unaligned and odd-sized ranges is the same in software and hardware") {
  const std::vector<std::uint8_t> bytes = noise(4096 + 16, 99);
  for (std::size_t offset = 0; offset < 9; ++offset) {
    for (const std::size_t size :
         {std::size_t{0}, std::size_t{1}, std::size_t{3}, std::size_t{8}, std::size_t{15},
          std::size_t{16}, std::size_t{17}, std::size_t{255}, std::size_t{4096}}) {
      CAPTURE(offset);
      CAPTURE(size);
      CHECK(crc32c(bytes.data() + offset, size) == crc32c_software(bytes.data() + offset, size));
    }
  }
}

TEST_CASE("CRC32C detects a single flipped bit anywhere in a chunk") {
  std::vector<std::uint8_t> bytes = noise(300, 5);
  const std::uint32_t good = crc32c(bytes.data(), bytes.size());
  for (std::size_t index = 0; index < bytes.size(); ++index) {
    bytes[index] ^= 0x10U;
    CHECK(crc32c(bytes.data(), bytes.size()) != good);
    bytes[index] ^= 0x10U;
  }
  CHECK(crc32c(bytes.data(), bytes.size()) == good);
}

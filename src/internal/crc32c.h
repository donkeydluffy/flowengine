// CRC32C (Castagnoli, polynomial 0x1EDC6F41, reflected 0x82F63B78) of byte ranges: the
// per-chunk checksum of the process plugin protocol from version 6 (E3, FR-DATA-021;
// src/process_plugin/protocol.h). Self-written, no third-party code. Software slicing-by-8
// everywhere; hardware instructions where the target has them: AArch64 builds with the CRC32
// extension (__ARM_FEATURE_CRC32, always on for Apple silicon; chosen at compile time) and
// x86-64 under GCC and Clang (SSE4.2, chosen at run time by the CPU). Other builds (MSVC, 32-bit
// x86, ARM without the extension) use the tables. All give the same value.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(__ARM_FEATURE_CRC32) && defined(__aarch64__)
#include <arm_acle.h>
#define FE_CRC32C_ARM 1
#elif defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <nmmintrin.h>
#define FE_CRC32C_X86 1
#endif

namespace fe::detail {

namespace crc32c_impl {

inline constexpr std::uint32_t kPolynomial = 0x82F63B78U;

// Table n, byte b: the CRC register after b followed by n zero bytes.
using Tables = std::array<std::array<std::uint32_t, 256>, 8>;

constexpr Tables make_tables() {
  Tables tables{};
  for (std::uint32_t i = 0; i < 256; ++i) {
    std::uint32_t value = i;
    for (int bit = 0; bit < 8; ++bit) {
      value = (value & 1U) != 0 ? (value >> 1U) ^ kPolynomial : value >> 1U;
    }
    tables[0][i] = value;
  }
  for (std::size_t n = 1; n < tables.size(); ++n) {
    for (std::size_t i = 0; i < 256; ++i) {
      tables[n][i] = (tables[n - 1][i] >> 8U) ^ tables[0][tables[n - 1][i] & 0xFFU];
    }
  }
  return tables;
}

inline constexpr Tables kTables = make_tables();

// Advances the (not yet inverted) register over `size` bytes, eight at a time.
inline std::uint32_t update_software(std::uint32_t crc, const std::uint8_t* data,
                                     std::size_t size) noexcept {
  const Tables& t = kTables;
  while (size >= 8) {
    std::uint32_t low = 0;
    std::uint32_t high = 0;
    std::memcpy(&low, data, 4);
    std::memcpy(&high, data + 4, 4);
    // The tables assume little-endian loads, as the whole protocol does (packet_codec.h).
    low ^= crc;
    crc = t[7][low & 0xFFU] ^ t[6][(low >> 8U) & 0xFFU] ^ t[5][(low >> 16U) & 0xFFU] ^
          t[4][low >> 24U] ^ t[3][high & 0xFFU] ^ t[2][(high >> 8U) & 0xFFU] ^
          t[1][(high >> 16U) & 0xFFU] ^ t[0][high >> 24U];
    data += 8;
    size -= 8;
  }
  while (size > 0) {
    crc = (crc >> 8U) ^ t[0][(crc ^ *data) & 0xFFU];
    ++data;
    --size;
  }
  return crc;
}

#ifdef FE_CRC32C_ARM
inline std::uint32_t update_hardware(std::uint32_t crc, const std::uint8_t* data,
                                     std::size_t size) noexcept {
  while (size >= 8) {
    std::uint64_t word = 0;
    std::memcpy(&word, data, 8);
    crc = __crc32cd(crc, word);
    data += 8;
    size -= 8;
  }
  while (size > 0) {
    crc = __crc32cb(crc, *data);
    ++data;
    --size;
  }
  return crc;
}
inline bool have_hardware() noexcept {
  return true;
}
#endif

#ifdef FE_CRC32C_X86
__attribute__((target("sse4.2"))) inline std::uint32_t update_hardware(std::uint32_t crc,
                                                                       const std::uint8_t* data,
                                                                       std::size_t size) noexcept {
  std::uint64_t wide = crc;
  while (size >= 8) {
    std::uint64_t word = 0;
    std::memcpy(&word, data, 8);
    wide = _mm_crc32_u64(wide, word);
    data += 8;
    size -= 8;
  }
  crc = static_cast<std::uint32_t>(wide);
  while (size > 0) {
    crc = _mm_crc32_u8(crc, *data);
    ++data;
    --size;
  }
  return crc;
}
inline bool have_hardware() noexcept {
  static const bool supported = __builtin_cpu_supports("sse4.2") != 0;
  return supported;
}
#endif

}  // namespace crc32c_impl

// The CRC32C of `size` bytes at `data`, continuing a checksum: pass the value an earlier call
// returned as `crc` to checksum several ranges as one (crc32c(b, nb, crc32c(a, na)) equals the
// CRC32C of a followed by b). 0 for no bytes. crc32c("123456789") = 0xE3069283.
inline std::uint32_t crc32c(const void* data, std::size_t size, std::uint32_t crc = 0) noexcept {
  const auto* bytes = static_cast<const std::uint8_t*>(data);
#if defined(FE_CRC32C_ARM) || defined(FE_CRC32C_X86)
  if (crc32c_impl::have_hardware()) {
    return ~crc32c_impl::update_hardware(~crc, bytes, size);
  }
#endif
  return ~crc32c_impl::update_software(~crc, bytes, size);
}

// As crc32c(), always the software implementation (tests compare the two).
inline std::uint32_t crc32c_software(const void* data, std::size_t size,
                                     std::uint32_t crc = 0) noexcept {
  return ~crc32c_impl::update_software(~crc, static_cast<const std::uint8_t*>(data), size);
}

}  // namespace fe::detail

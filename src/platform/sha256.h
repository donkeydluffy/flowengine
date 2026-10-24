// SHA-256 through the platform's cryptography API (FR-SEC-005 plugin allowlist, file
// artifact checksums; no cryptography of our own):
// CommonCrypto on Apple platforms, CNG (BCrypt) on Windows, the kernel crypto API (AF_ALG)
// on Linux and Android. One implementation per platform is compiled; elsewhere hashing is
// Unimplemented.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>

#include "flowengine/status.h"

namespace fe::platform {

using Sha256Digest = std::array<std::uint8_t, 32>;

// Incremental SHA-256.
class Sha256 {
 public:
  Sha256() = default;
  virtual ~Sha256() = default;
  Sha256(const Sha256&) = delete;
  Sha256& operator=(const Sha256&) = delete;
  Sha256(Sha256&&) = delete;
  Sha256& operator=(Sha256&&) = delete;

  // Unimplemented when the platform offers no SHA-256 (or, on Linux, the kernel crypto API
  // is unavailable), with the reason.
  static Result<std::unique_ptr<Sha256>> create();

  virtual Status update(const std::uint8_t* data, std::size_t size) = 0;
  // Ends the computation; the object cannot be used afterwards.
  virtual Result<Sha256Digest> finish() = 0;
};

}  // namespace fe::platform

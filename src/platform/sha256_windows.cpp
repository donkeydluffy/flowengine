// Windows: Cryptography API: Next Generation (BCrypt).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>

#include "flowengine/status.h"

#include "platform/sha256.h"
#include <windows.h>
// windows.h first: bcrypt.h depends on its types.
#include <bcrypt.h>

namespace fe::platform {
namespace {

bool succeeded(NTSTATUS status) {
  return status >= 0;
}

std::string ntstatus_text(NTSTATUS status) {
  return "NTSTATUS " + std::to_string(static_cast<unsigned long>(status));
}

class CngSha256 final : public Sha256 {
 public:
  CngSha256(BCRYPT_ALG_HANDLE algorithm, BCRYPT_HASH_HANDLE hash) noexcept
      : algorithm_(algorithm), hash_(hash) {}
  CngSha256(const CngSha256&) = delete;
  CngSha256& operator=(const CngSha256&) = delete;
  CngSha256(CngSha256&&) = delete;
  CngSha256& operator=(CngSha256&&) = delete;
  ~CngSha256() override {
    if (hash_ != nullptr) {
      BCryptDestroyHash(hash_);
    }
    BCryptCloseAlgorithmProvider(algorithm_, 0);
  }

  Status update(const std::uint8_t* data, std::size_t size) override {
    while (size > 0) {
      const std::size_t piece = std::min<std::size_t>(size, std::numeric_limits<ULONG>::max());
      // BCryptHashData does not modify the input despite its non-const parameter.
      const NTSTATUS status =
          BCryptHashData(hash_, const_cast<PUCHAR>(data),  // NOLINT(*-const-cast)
                         static_cast<ULONG>(piece), 0);
      if (!succeeded(status)) {
        return internal_error("BCryptHashData failed: " + ntstatus_text(status));
      }
      data += piece;
      size -= piece;
    }
    return {};
  }

  Result<Sha256Digest> finish() override {
    Sha256Digest digest{};
    const NTSTATUS status =
        BCryptFinishHash(hash_, digest.data(), static_cast<ULONG>(digest.size()), 0);
    if (!succeeded(status)) {
      return internal_error("BCryptFinishHash failed: " + ntstatus_text(status));
    }
    return digest;
  }

 private:
  BCRYPT_ALG_HANDLE algorithm_;
  BCRYPT_HASH_HANDLE hash_;
};

}  // namespace

Result<std::unique_ptr<Sha256>> Sha256::create() {
  BCRYPT_ALG_HANDLE algorithm = nullptr;
  NTSTATUS status = BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
  if (!succeeded(status)) {
    return Status(
        StatusCode::Unimplemented,
        "SHA-256 is unavailable (BCryptOpenAlgorithmProvider: " + ntstatus_text(status) + ")");
  }
  BCRYPT_HASH_HANDLE hash = nullptr;
  status = BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0);
  if (!succeeded(status)) {
    BCryptCloseAlgorithmProvider(algorithm, 0);
    return internal_error("BCryptCreateHash failed: " + ntstatus_text(status));
  }
  return std::unique_ptr<Sha256>(new CngSha256(algorithm, hash));
}

}  // namespace fe::platform

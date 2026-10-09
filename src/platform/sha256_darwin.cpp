// Apple platforms: CommonCrypto.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>

#include "flowengine/status.h"

#include "platform/sha256.h"
#include <CommonCrypto/CommonDigest.h>

namespace fe::platform {
namespace {

class CommonCryptoSha256 final : public Sha256 {
 public:
  CommonCryptoSha256() noexcept { CC_SHA256_Init(&context_); }

  Status update(const std::uint8_t* data, std::size_t size) override {
    // CC_LONG is 32-bit: feed large inputs in pieces.
    while (size > 0) {
      const std::size_t piece = std::min<std::size_t>(size, std::numeric_limits<CC_LONG>::max());
      CC_SHA256_Update(&context_, data, static_cast<CC_LONG>(piece));
      data += piece;
      size -= piece;
    }
    return {};
  }

  Result<Sha256Digest> finish() override {
    Sha256Digest digest{};
    CC_SHA256_Final(digest.data(), &context_);
    return digest;
  }

 private:
  CC_SHA256_CTX context_{};
};

}  // namespace

Result<std::unique_ptr<Sha256>> Sha256::create() {
  return std::unique_ptr<Sha256>(new CommonCryptoSha256());
}

}  // namespace fe::platform

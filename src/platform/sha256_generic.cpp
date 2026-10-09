// Platforms without a supported cryptography API: hashing is unavailable, so a configured
// SHA-256 allowlist makes every load fail (never skipped silently).
#include <memory>

#include "flowengine/status.h"

#include "platform/sha256.h"

namespace fe::platform {

Result<std::unique_ptr<Sha256>> Sha256::create() {
  return Status(StatusCode::Unimplemented, "SHA-256 is unavailable on this platform");
}

}  // namespace fe::platform

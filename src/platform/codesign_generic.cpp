// Platforms without a code signing API (Linux, Android, iOS, others): every file is reported
// Unsupported, so a required signature refuses every load (never skipped silently) and the
// SHA-256 allowlist is the way to pin a library.
#include <string>

#include "flowengine/status.h"

#include "platform/codesign.h"

namespace fe::platform {

Result<CodeSignature> verify_code_signature(const std::string& /*path*/,
                                            const std::string& /*requirement*/) {
  return CodeSignature{CodeSignatureStatus::Unsupported,
                       {},
                       "this platform has no code signing API (pin the library with its "
                       "SHA-256 instead)"};
}

}  // namespace fe::platform

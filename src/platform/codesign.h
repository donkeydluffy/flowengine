// Code signature verification of a file through the platform's code signing API (FR-SEC-005
// plugin signatures; no cryptography of our own): Security.framework (SecStaticCode) on
// macOS, WinVerifyTrust (Authenticode) on Windows. Linux, Android and iOS have no such API:
// there every check reports CodeSignatureStatus::Unsupported. Revocation is never checked over
// the network (offline-friendly; see docs/plugin-sdk.md "Signatures").
#pragma once

#include <cstdint>
#include <string>

#include "flowengine/status.h"

namespace fe::platform {

// Values of fe::PluginSignatureStatus (flowengine/plugin_loader.h).
enum class CodeSignatureStatus : std::uint8_t {
  Unsupported = 1,
  Unsigned = 2,
  Invalid = 3,
  Untrusted = 4,
  Signed = 5,
};

struct CodeSignature {
  CodeSignatureStatus status = CodeSignatureStatus::Unsupported;
  // The signer when the signature is valid: macOS the leaf certificate's subject and team ID,
  // or "ad-hoc"; Windows the signer certificate's subject and SHA-256. Never a path.
  std::string signer;
  // Why the status is not Signed.
  std::string detail;
};

// Verifies the code signature of the file at `path`. `requirement` (platform-specific, see
// PluginLoaderOptions::signature_requirement) is what a valid signature must meet; empty =
// the platform's default trust (macOS: an Apple-issued certificate, "anchor apple generic";
// Windows: a certificate chain to a trusted root). An ad-hoc signature (no certificate) is
// never Signed. InvalidArgument for a requirement the platform cannot parse, NotFound when the
// file cannot be read; every verdict on the file itself is a status, not an error.
Result<CodeSignature> verify_code_signature(const std::string& path,
                                            const std::string& requirement);

}  // namespace fe::platform

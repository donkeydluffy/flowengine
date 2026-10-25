// macOS: Security.framework static code validation (SecStaticCodeCheckValidityWithErrors)
// against a code requirement, every architecture of a universal file, strict validation,
// and no network access (revocation is not checked online).
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <type_traits>

#include "flowengine/status.h"

#include "platform/codesign.h"
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>

namespace fe::platform {
namespace {

// The default requirement: a certificate chain to Apple's root (Developer ID, Apple
// Development, Mac App Store), which an ad-hoc or self-signed signature never meets.
constexpr const char* kDefaultRequirement = "anchor apple generic";

struct CfRelease {
  void operator()(CFTypeRef object) const noexcept { CFRelease(object); }
};
template <typename T>
using CfPtr = std::unique_ptr<std::remove_pointer_t<T>, CfRelease>;

std::string utf8(CFStringRef text) {
  if (text == nullptr) {
    return {};
  }
  const CFIndex length = CFStringGetLength(text);
  const CFIndex size = CFStringGetMaximumSizeForEncoding(length, kCFStringEncodingUTF8) + 1;
  std::string out(static_cast<std::size_t>(size), '\0');
  if (CFStringGetCString(text, out.data(), size, kCFStringEncodingUTF8) == 0) {
    return {};
  }
  out.resize(out.find('\0'));
  return out;
}

std::string message(OSStatus status) {
  const CfPtr<CFStringRef> text(SecCopyErrorMessageString(status, nullptr));
  std::string out = utf8(text.get());
  return (out.empty() ? "Security framework error" : out) + " (OSStatus " + std::to_string(status) +
         ")";
}

std::string hex(CFDataRef data) {
  static constexpr const char* kDigits = "0123456789abcdef";
  std::string out;
  if (data == nullptr) {
    return out;
  }
  const UInt8* bytes = CFDataGetBytePtr(data);
  const CFIndex size = CFDataGetLength(data);
  for (CFIndex i = 0; i < size; ++i) {
    out.push_back(kDigits[bytes[i] >> 4U]);    // NOLINT(*-pointer-arithmetic)
    out.push_back(kDigits[bytes[i] & 0x0FU]);  // NOLINT(*-pointer-arithmetic)
  }
  return out;
}

// The signer of a valid signature, and whether it is ad-hoc (no certificate).
void describe_signer(SecStaticCodeRef code, CodeSignature& out, bool& adhoc) {
  adhoc = false;
  CFDictionaryRef raw = nullptr;
  if (SecCodeCopySigningInformation(code, kSecCSSigningInformation, &raw) != errSecSuccess ||
      raw == nullptr) {
    return;
  }
  const CfPtr<CFDictionaryRef> info(raw);
  const auto* flags = static_cast<CFNumberRef>(CFDictionaryGetValue(info.get(), kSecCodeInfoFlags));
  std::uint32_t value = 0;
  if (flags != nullptr && CFNumberGetValue(flags, kCFNumberSInt32Type, &value) != 0 &&
      (value & kSecCodeSignatureAdhoc) != 0) {
    adhoc = true;
    const auto* cdhash =
        static_cast<CFDataRef>(CFDictionaryGetValue(info.get(), kSecCodeInfoUnique));
    out.signer = "ad-hoc, cdhash " + hex(cdhash);
    return;
  }
  const auto* certificates =
      static_cast<CFArrayRef>(CFDictionaryGetValue(info.get(), kSecCodeInfoCertificates));
  if (certificates != nullptr && CFArrayGetCount(certificates) > 0) {
    // The leaf certificate comes first.
    // CF containers hand out const pointers to their (mutable) elements.
    const void* first = CFArrayGetValueAtIndex(certificates, 0);
    auto* leaf = static_cast<SecCertificateRef>(const_cast<void*>(first));  // NOLINT(*-const-cast)
    const CfPtr<CFStringRef> subject(SecCertificateCopySubjectSummary(leaf));
    out.signer = utf8(subject.get());
  }
  const auto* team =
      static_cast<CFStringRef>(CFDictionaryGetValue(info.get(), kSecCodeInfoTeamIdentifier));
  if (team != nullptr) {
    out.signer += (out.signer.empty() ? "team " : ", team ") + utf8(team);
  }
}

}  // namespace

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): the file, then the requirement.
Result<CodeSignature> verify_code_signature(const std::string& path,
                                            const std::string& requirement) {
  const std::string text = requirement.empty() ? std::string(kDefaultRequirement) : requirement;
  const CfPtr<CFStringRef> requirement_text(CFStringCreateWithBytes(
      kCFAllocatorDefault,
      reinterpret_cast<const UInt8*>(text.data()),  // NOLINT(*-reinterpret-cast)
      static_cast<CFIndex>(text.size()), kCFStringEncodingUTF8, static_cast<Boolean>(false)));
  SecRequirementRef raw_requirement = nullptr;
  OSStatus status = requirement_text == nullptr
                        ? errSecParam
                        : SecRequirementCreateWithString(requirement_text.get(), kSecCSDefaultFlags,
                                                         &raw_requirement);
  const CfPtr<SecRequirementRef> parsed(raw_requirement);
  if (status != errSecSuccess) {
    return invalid_argument_error("code signing requirement '" + text +
                                  "' is invalid: " + message(status));
  }
  const CfPtr<CFURLRef> url(CFURLCreateFromFileSystemRepresentation(
      kCFAllocatorDefault,
      reinterpret_cast<const UInt8*>(path.data()),  // NOLINT(*-reinterpret-cast)
      static_cast<CFIndex>(path.size()), static_cast<Boolean>(false)));
  if (url == nullptr) {
    return not_found_error("cannot read '" + path + "'");
  }
  SecStaticCodeRef raw_code = nullptr;
  status = SecStaticCodeCreateWithPath(url.get(), kSecCSDefaultFlags, &raw_code);
  const CfPtr<SecStaticCodeRef> code(raw_code);
  if (status != errSecSuccess) {
    if (status == errSecCSStaticCodeNotFound) {
      return not_found_error("cannot read '" + path + "'");
    }
    // Not code the framework knows (not a Mach-O file, a malformed one).
    return CodeSignature{CodeSignatureStatus::Invalid, {}, message(status)};
  }
  const SecCSFlags flags =
      kSecCSCheckAllArchitectures | kSecCSStrictValidate | kSecCSNoNetworkAccess;
  status = SecStaticCodeCheckValidityWithErrors(code.get(), flags, parsed.get(), nullptr);
  CodeSignature out;
  if (status == errSecCSUnsigned) {
    out.status = CodeSignatureStatus::Unsigned;
    out.detail = "the file has no code signature";
    return out;
  }
  if (status != errSecSuccess && status != errSecCSReqFailed) {
    out.status = CodeSignatureStatus::Invalid;
    out.detail = message(status);
    return out;
  }
  bool adhoc = false;
  describe_signer(code.get(), out, adhoc);
  if (adhoc) {
    out.status = CodeSignatureStatus::Untrusted;
    out.detail = "an ad-hoc signature has no signing certificate";
  } else if (status == errSecCSReqFailed) {
    out.status = CodeSignatureStatus::Untrusted;
    out.detail = "the signature does not meet the requirement '" + text + "'";
  } else {
    out.status = CodeSignatureStatus::Signed;
  }
  return out;
}

}  // namespace fe::platform

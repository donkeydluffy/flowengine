// Windows: Authenticode through WinVerifyTrust (WINTRUST_ACTION_GENERIC_VERIFY_V2), without
// UI and without revocation checks or URL retrieval (offline-friendly: a machine without
// network access verifies the same way). The signer is the leaf certificate of the first
// signer; a requirement pins it by the SHA-256 of its DER encoding.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>

#include "flowengine/status.h"

#include "platform/codesign.h"
#include "platform/sha256.h"
#include <windows.h>
// windows.h first: the CryptoAPI and WinTrust headers depend on its types.
#include <wincrypt.h>
#include <wintrust.h>
// softpub.h needs wintrust.h.
#include <softpub.h>

namespace fe::platform {
namespace {

std::wstring widen(const std::string& text) {
  if (text.empty()) {
    return {};
  }
  const int size =
      MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
  std::wstring wide(static_cast<std::size_t>(size > 0 ? size : 0), L'\0');
  if (size > 0) {
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), size);
  }
  return wide;
}

std::string narrow(const std::wstring& text) {
  if (text.empty()) {
    return {};
  }
  const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                       nullptr, 0, nullptr, nullptr);
  std::string out(static_cast<std::size_t>(size > 0 ? size : 0), '\0');
  if (size > 0) {
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size,
                        nullptr, nullptr);
  }
  return out;
}

std::string hresult_text(LONG code) {
  char buffer[16] = {};
  std::snprintf(buffer, sizeof(buffer), "0x%08lX", static_cast<unsigned long>(code));
  return std::string("WinVerifyTrust ") + buffer;
}

std::string hex(const Sha256Digest& digest) {
  static constexpr const char* kDigits = "0123456789abcdef";
  std::string out;
  for (const std::uint8_t byte : digest) {
    out.push_back(kDigits[byte >> 4U]);
    out.push_back(kDigits[byte & 0x0FU]);
  }
  return out;
}

bool valid_thumbprint(const std::string& text) {
  if (text.size() != 64) {
    return false;
  }
  for (const char c : text) {
    if (std::isxdigit(static_cast<unsigned char>(c)) == 0) {
      return false;
    }
  }
  return true;
}

std::string lowercase(std::string text) {
  for (char& c : text) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return text;
}

// Subject and SHA-256 of the first signer's leaf certificate ("" when unavailable).
void describe_signer(HANDLE state, std::string& subject, std::string& thumbprint) {
  CRYPT_PROVIDER_DATA* provider = WTHelperProvDataFromStateData(state);
  CRYPT_PROVIDER_SGNR* signer =
      provider != nullptr ? WTHelperGetProvSignerFromChain(provider, 0, FALSE, 0) : nullptr;
  CRYPT_PROVIDER_CERT* leaf = signer != nullptr ? WTHelperGetProvCertFromChain(signer, 0) : nullptr;
  if (leaf == nullptr || leaf->pCert == nullptr) {
    return;
  }
  const PCCERT_CONTEXT certificate = leaf->pCert;
  const DWORD size =
      CertGetNameStringW(certificate, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr, nullptr, 0);
  if (size > 1) {
    std::wstring name(size, L'\0');
    CertGetNameStringW(certificate, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr, name.data(), size);
    name.resize(size - 1);
    subject = narrow(name);
  }
  Result<std::unique_ptr<Sha256>> hash = Sha256::create();
  if (hash.ok() && (*hash)->update(certificate->pbCertEncoded, certificate->cbCertEncoded).ok()) {
    const Result<Sha256Digest> digest = (*hash)->finish();
    if (digest.ok()) {
      thumbprint = hex(*digest);
    }
  }
}

}  // namespace

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): the file, then the requirement.
Result<CodeSignature> verify_code_signature(const std::string& path,
                                            const std::string& requirement) {
  if (!requirement.empty() && !valid_thumbprint(requirement)) {
    return invalid_argument_error("code signing requirement '" + requirement +
                                  "' is invalid: on Windows it is the SHA-256 of the signer "
                                  "certificate (64 hex digits)");
  }
  const std::wstring wide = widen(path);
  if (GetFileAttributesW(wide.c_str()) == INVALID_FILE_ATTRIBUTES) {
    return not_found_error("cannot read '" + path + "'");
  }
  WINTRUST_FILE_INFO file{};
  file.cbStruct = sizeof(file);
  file.pcwszFilePath = wide.c_str();
  WINTRUST_DATA data{};
  data.cbStruct = sizeof(data);
  data.dwUIChoice = WTD_UI_NONE;
  data.fdwRevocationChecks = WTD_REVOKE_NONE;
  data.dwUnionChoice = WTD_CHOICE_FILE;
  data.pFile = &file;
  data.dwStateAction = WTD_STATEACTION_VERIFY;
  data.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL | WTD_REVOCATION_CHECK_NONE;
  GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
  // INVALID_HANDLE_VALUE as the window: never any UI.
  const LONG result = WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &action, &data);

  CodeSignature out;
  bool valid = false;
  switch (result) {
    case ERROR_SUCCESS:
      valid = true;
      break;
    case TRUST_E_NOSIGNATURE:
    case TRUST_E_SUBJECT_FORM_UNKNOWN:
    case TRUST_E_PROVIDER_UNKNOWN:
      out.status = CodeSignatureStatus::Unsigned;
      out.detail = "the file has no Authenticode signature (" + hresult_text(result) + ")";
      break;
    case CERT_E_UNTRUSTEDROOT:
    case CERT_E_CHAINING:
    case CERT_E_EXPIRED:
    case CERT_E_REVOKED:
    case CERT_E_WRONG_USAGE:
    case TRUST_E_EXPLICIT_DISTRUST:
    case CRYPT_E_SECURITY_SETTINGS:
      // The signature verifies, but its certificate is not trusted here.
      out.status = CodeSignatureStatus::Untrusted;
      out.detail = "the signing certificate is not trusted (" + hresult_text(result) + ")";
      break;
    default:
      out.status = CodeSignatureStatus::Invalid;
      out.detail = "the signature does not verify (" + hresult_text(result) + ")";
      break;
  }
  std::string subject;
  std::string thumbprint;
  if (valid || out.status == CodeSignatureStatus::Untrusted) {
    describe_signer(data.hWVTStateData, subject, thumbprint);
    out.signer = subject;
    if (!thumbprint.empty()) {
      out.signer += (subject.empty() ? "sha256 " : ", sha256 ") + thumbprint;
    }
  }
  data.dwStateAction = WTD_STATEACTION_CLOSE;
  WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &action, &data);

  if (valid) {
    if (!requirement.empty() && thumbprint != lowercase(requirement)) {
      out.status = CodeSignatureStatus::Untrusted;
      out.detail =
          "the signer certificate does not match the requirement " + lowercase(requirement);
    } else {
      out.status = CodeSignatureStatus::Signed;
    }
  }
  return out;
}

}  // namespace fe::platform

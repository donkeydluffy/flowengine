// Windows (FE_WITH_SANDBOX): the engine started this process with a restricted token (every
// privilege but SeChangeNotifyPrivilege removed) at low integrity, in a Job Object that
// refuses child processes and UI access (ChildProcess::spawn). This reports what the
// process observes of that. Low integrity keeps writes to objects labelled low, so the
// scratch directory must carry a low integrity label; reads are not restricted, and a
// network restriction needs an AppContainer or a WFP filter, neither of which is
// implemented: network none and outbound, and strict's reads, are reported unsupported.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "platform/sandbox.h"
#include <windows.h>
// windows.h first: aclapi.h depends on its types.
#include <aclapi.h>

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

// The token information `kind` of the process token; empty when it cannot be read.
std::vector<std::uint8_t> token_information(TOKEN_INFORMATION_CLASS kind) {
  HANDLE token = nullptr;
  if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) == FALSE) {
    return {};
  }
  DWORD size = 0;
  GetTokenInformation(token, kind, nullptr, 0, &size);
  std::vector<std::uint8_t> data(size);
  if (size == 0 || GetTokenInformation(token, kind, data.data(), size, &size) == FALSE) {
    data.clear();
  }
  CloseHandle(token);
  return data;
}

// The integrity RID of the process token (SECURITY_MANDATORY_*_RID); 0 when unknown.
DWORD integrity_level() {
  const std::vector<std::uint8_t> data = token_information(TokenIntegrityLevel);
  if (data.empty()) {
    return 0;
  }
  // NOLINTNEXTLINE(*-reinterpret-cast): the buffer holds a TOKEN_MANDATORY_LABEL.
  const auto* label = reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(data.data());
  const DWORD count = *GetSidSubAuthorityCount(label->Label.Sid);
  return count == 0 ? 0 : *GetSidSubAuthority(label->Label.Sid, count - 1);
}

// Privileges the process token holds besides SeChangeNotifyPrivilege; -1 when unknown.
int extra_privileges() {
  const std::vector<std::uint8_t> data = token_information(TokenPrivileges);
  if (data.empty()) {
    return -1;
  }
  // NOLINTNEXTLINE(*-reinterpret-cast): the buffer holds a TOKEN_PRIVILEGES.
  const auto* privileges = reinterpret_cast<const TOKEN_PRIVILEGES*>(data.data());
  LUID change_notify{};
  LookupPrivilegeValueW(nullptr, L"SeChangeNotifyPrivilege", &change_notify);
  int count = 0;
  for (DWORD i = 0; i < privileges->PrivilegeCount; ++i) {
    // NOLINTNEXTLINE(*-pointer-arithmetic): the ANYSIZE_ARRAY of the structure.
    const LUID& luid = privileges->Privileges[i].Luid;
    if (luid.LowPart != change_notify.LowPart || luid.HighPart != change_notify.HighPart) {
      ++count;
    }
  }
  return count;
}

// Whether `path` carries a low (or untrusted) integrity label that lets this process write.
bool labelled_low(const std::string& path) {
  PACL sacl = nullptr;
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  std::wstring wide = widen(path);
  if (GetNamedSecurityInfoW(wide.data(), SE_FILE_OBJECT, LABEL_SECURITY_INFORMATION, nullptr,
                            nullptr, nullptr, &sacl, &descriptor) != ERROR_SUCCESS) {
    return false;
  }
  bool low = false;
  for (DWORD i = 0; sacl != nullptr && i < sacl->AceCount; ++i) {
    void* ace = nullptr;
    if (GetAce(sacl, i, &ace) == FALSE) {
      continue;
    }
    // NOLINTNEXTLINE(*-reinterpret-cast): an ACE starts with its header.
    const auto* header = reinterpret_cast<const ACE_HEADER*>(ace);
    if (header->AceType != SYSTEM_MANDATORY_LABEL_ACE_TYPE) {
      continue;
    }
    // NOLINTNEXTLINE(*-reinterpret-cast): the header said which ACE it is.
    auto* label = reinterpret_cast<SYSTEM_MANDATORY_LABEL_ACE*>(ace);
    PSID sid = &label->SidStart;
    const DWORD count = *GetSidSubAuthorityCount(sid);
    low = count != 0 && *GetSidSubAuthority(sid, count - 1) <= SECURITY_MANDATORY_LOW_RID;
  }
  LocalFree(descriptor);
  return low;
}

}  // namespace

SandboxReport apply_sandbox_to_self(const SandboxPolicy& policy) {
  SandboxReport report;
  if (policy.level == SandboxLevel::None) {
    report.enforced = true;
    return report;
  }
  bool enforced = true;
  const DWORD level = integrity_level();
  if (level != 0 && level <= SECURITY_MANDATORY_LOW_RID) {
    report.applied.emplace_back(
        "low integrity level: writes only to objects labelled low (restricted token)");
  } else {
    report.unsupported.emplace_back(
        "low integrity level: the process was not started at low integrity");
    enforced = false;
  }
  if (extra_privileges() == 0) {
    report.applied.emplace_back("privileges removed (restricted token)");
  }
  JOBOBJECT_BASIC_LIMIT_INFORMATION limits{};
  JOBOBJECT_BASIC_UI_RESTRICTIONS ui{};
  const bool known = QueryInformationJobObject(nullptr, JobObjectBasicLimitInformation, &limits,
                                               sizeof(limits), nullptr) != FALSE;
  if (known && (limits.LimitFlags & JOB_OBJECT_LIMIT_ACTIVE_PROCESS) != 0 &&
      limits.ActiveProcessLimit == 1) {
    report.applied.emplace_back(
        "no program or child process started (Job Object active process limit 1)");
  } else {
    report.unsupported.emplace_back(
        "no program started: the process is not in a Job Object limited to one process");
    enforced = false;
  }
  if (QueryInformationJobObject(nullptr, JobObjectBasicUIRestrictions, &ui, sizeof(ui), nullptr) !=
          FALSE &&
      ui.UIRestrictionsClass != 0) {
    report.applied.emplace_back("no desktop, clipboard or global UI access (Job Object)");
  }
  if (!policy.scratch_dir.empty() && !labelled_low(policy.scratch_dir)) {
    // Stricter than asked, not weaker: reported, not counted against the level.
    report.unsupported.push_back("writes in " + policy.scratch_dir +
                                 ": the directory has no low integrity label (icacls <dir> "
                                 "/setintegritylevel (OI)(CI)low)");
  }
  if (policy.network != SandboxNetwork::Any) {
    report.unsupported.emplace_back(
        "network restriction: needs an AppContainer or a WFP filter, not implemented on "
        "Windows");
    enforced = false;
  }
  if (policy.level == SandboxLevel::Strict) {
    report.unsupported.emplace_back(
        "read restriction: low integrity does not restrict reads on Windows");
    enforced = false;
  }
  report.enforced = enforced;
  return report;
}

}  // namespace fe::platform

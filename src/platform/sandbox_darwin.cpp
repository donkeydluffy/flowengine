// macOS: sandbox_init with an SBPL profile string (FE_WITH_SANDBOX). The API is deprecated
// but has no replacement (sandbox_init_with_parameters is private): the profile is built as
// text with the paths quoted in it. It starts from (allow default) and denies what the
// level and the needs forbid, so dyld, the shared cache and the system services the host
// already uses keep working; a refused call fails with EPERM.
#include <array>
#include <cstdint>
#include <string>

#include "platform/sandbox.h"
#include <sandbox.h>

namespace fe::platform {
namespace {

// `text` as an SBPL string literal.
std::string quoted(const std::string& text) {
  std::string out = "\"";
  for (const char c : text) {
    if (c == '"' || c == '\\') {
      out.push_back('\\');
    }
    out.push_back(c);
  }
  return out + "\"";
}

// Directories every process reads: dyld's shared cache and the system's libraries, data and
// time zones, and the random and null devices.
constexpr std::array kSystemReads = {
    "(subpath \"/usr/lib\")",
    "(subpath \"/usr/share\")",
    "(subpath \"/System\")",
    "(subpath \"/Library/Apple\")",
    "(subpath \"/private/var/db/dyld\")",
    "(subpath \"/private/var/db/timezone\")",
    "(literal \"/dev/null\")",
    "(literal \"/dev/random\")",
    "(literal \"/dev/urandom\")",
    "(literal \"/dev/dtracehelper\")",
};

}  // namespace

SandboxReport apply_sandbox_to_self(const SandboxPolicy& policy) {
  SandboxReport report;
  if (policy.level == SandboxLevel::None) {
    report.enforced = true;
    return report;
  }
  const bool strict = policy.level == SandboxLevel::Strict;
  std::string profile = "(version 1)\n(allow default)\n(deny process-exec*)\n";
  if (strict) {
    profile += "(deny process-fork)\n";
  }
  if (policy.network != SandboxNetwork::Any) {
    profile += "(deny network-inbound (local ip))\n(deny network-bind (local ip))\n";
  }
  if (policy.network == SandboxNetwork::None) {
    // No connection to a Unix socket other than the engine's, already connected: local
    // services behind one can start programs.
    profile +=
        "(deny network-outbound (remote ip))\n(deny network-outbound (remote unix-socket))\n";
  }
  if (strict) {
    profile += "(deny signal)\n(allow signal (target self))\n";
  }
  // Later rules win: deny every write, then allow the null device and the scratch directory.
  profile += "(deny file-write*)\n(allow file-write* (literal \"/dev/null\")";
  if (!policy.scratch_dir.empty()) {
    profile += " (subpath " + quoted(policy.scratch_dir) + ")";
  }
  profile += ")\n";
  if (strict) {
    profile += "(deny file-read-data)\n(allow file-read-data";
    for (const char* rule : kSystemReads) {
      profile += std::string(" ") + rule;
    }
    if (!policy.scratch_dir.empty()) {
      profile += " (subpath " + quoted(policy.scratch_dir) + ")";
    }
    for (const std::string& path : policy.read_paths) {
      profile += " (subpath " + quoted(path) + ")";
    }
    profile += ")\n";
  }

  char* error = nullptr;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
  const int result = sandbox_init(profile.c_str(), 0, &error);
#pragma clang diagnostic pop
  if (result != 0) {
    report.unsupported.push_back("sandbox_init: " +
                                 std::string(error != nullptr ? error : "failed without a reason"));
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    sandbox_free_error(error);
#pragma clang diagnostic pop
    return report;
  }
  report.applied.emplace_back("sandbox_init profile: no program started (process-exec denied)");
  if (strict) {
    report.applied.emplace_back("sandbox_init profile: no child process (process-fork denied)");
    report.applied.emplace_back(
        "sandbox_init profile: signals to this process only (signal to others denied)");
  }
  if (policy.network == SandboxNetwork::None) {
    report.applied.emplace_back(
        "sandbox_init profile: network none (IP sockets and new Unix socket connections "
        "denied)");
  } else if (policy.network == SandboxNetwork::Outbound) {
    report.applied.emplace_back(
        "sandbox_init profile: network outbound only (IP bind and inbound denied)");
  }
  report.applied.push_back("sandbox_init profile: writes only in " +
                           (policy.scratch_dir.empty() ? std::string("/dev/null")
                                                       : policy.scratch_dir + " and /dev/null"));
  if (strict) {
    report.applied.emplace_back(
        "sandbox_init profile: reads only from the system's libraries and the allowed paths");
  }
  report.enforced = true;
  return report;
}

}  // namespace fe::platform

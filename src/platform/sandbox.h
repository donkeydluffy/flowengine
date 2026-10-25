// OS sandbox of a plugin host process (D13, FR-SEC-006; build option FE_WITH_SANDBOX,
// docs/sandbox-admission.md). The process confines itself once, before the plugin's code is
// loaded and before it starts any thread:
//   Linux    an unprivileged user and network namespace when the network need is none and
//            the kernel allows one, no_new_privs, Landlock (writes, and for strict reads,
//            limited to the allowed paths; TCP bind/connect), and a seccomp-bpf allowlist
//            written by hand (sandbox_linux.cpp)
//   macOS    sandbox_init with an SBPL profile (deprecated, still the only API;
//            sandbox_darwin.cpp)
//   Windows  the parent starts the process with a restricted token at low integrity in a
//            Job Object that refuses child processes and UI access (process_windows.cpp);
//            the process reports what it observes (sandbox_windows.cpp)
// Other platforms, and builds without the option, compile sandbox_generic.cpp, which
// reports every measure unsupported.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace fe::platform {

// fe::SandboxLevel and fe::SandboxNetwork (flowengine/process_plugin.h), by value.
enum class SandboxLevel : std::uint8_t {
  None = 0,
  Standard = 1,
  Strict = 2,
};

enum class SandboxNetwork : std::uint8_t {
  None = 0,
  Outbound = 1,
  Any = 2,
};

struct SandboxPolicy {
  SandboxLevel level = SandboxLevel::None;
  SandboxNetwork network = SandboxNetwork::None;
  // Absolute paths. The directory the process may write in (empty: none), and what strict
  // lets it read besides the system's libraries (the plugin's and the host's directories
  // included by the caller).
  std::string scratch_dir;
  std::vector<std::string> read_paths;
  // Linux, network none: the process may still open AF_ALG sockets (the kernel crypto API,
  // through which the host checks a pinned library's SHA-256).
  bool kernel_crypto = false;
};

struct SandboxReport {
  // "seccomp-bpf allowlist (aarch64): ...", ...
  std::vector<std::string> applied;
  // Measures that could not be applied, with the reason. Some are extra layers whose
  // restriction another measure already enforces; `enforced` tells.
  std::vector<std::string> unsupported;
  // Every restriction the level and the needs call for is in effect.
  bool enforced = false;
};

// Confines the calling process per `policy` (level None: nothing) and reports what is in
// effect. Irreversible. Linux: call it while the process has a single thread (a user
// namespace needs that). Windows: reports what the parent applied when it started the
// process (ChildProcess::spawn with SpawnOptions::sandbox).
SandboxReport apply_sandbox_to_self(const SandboxPolicy& policy);

}  // namespace fe::platform

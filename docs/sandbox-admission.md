# OS sandbox extension: PRD §24.3 admission report

Slice D13 (`docs/plan-milestone-d.md`), FR-SEC-006 with FR-SEC-009/010. Build option
`FE_WITH_SANDBOX`, **OFF by default on every platform**. This report records what was checked
for each admission item of PRD §24.3 and what is still open. The extension stays off by
default until the open items below are closed.

## Verdict

| | |
|---|---|
| Recommendation | Keep `FE_WITH_SANDBOX=OFF` by default. Enforcement observed on macOS (sandbox_init) and on Linux aarch64 in Docker (seccomp-bpf, Landlock; user namespaces only with a relaxed container profile). Linux x86_64 has not been compiled; Windows has been compiled (mingw, syntax only) but never run. |
| Measured benefit | Not a performance extension: the benefit is containment. A plugin that writes outside its scratch directory, opens a TCP connection, starts a program or (strict) reads outside the allowed paths is refused on macOS and Linux: see [Enforcement](#enforcement). |
| Open before a default change | Windows build and run (`sandbox (windows-latest)` CI job, whose tests are non-blocking until then: network restriction there needs an AppContainer, not implemented, so sandboxed hosts refuse to start), Linux x86_64 build and run (`sandbox (ubuntu-latest)`, `sandbox (ubuntu-latest, address)`), the syscall allowlist reviewed against glibc and sanitizer runtimes on more distributions, a security review sign-off. Decided: the trust rule (untrusted = no SHA-256 pin) is kept; revisit it when the default changes, since that makes every unpinned process plugin sandboxed. |

## What the extension does

- **Levels and needs.** `ProcessPluginOptions::sandbox` (`flowengine/process_plugin.h`) has a
  level (`None`, `Standard`, `Strict`), the plugin's network need (`None`, `Outbound`, `Any`),
  its one writable scratch directory, further read paths for strict, and a failure policy
  (`Fail`, the default, or `Degrade`). [plugin-sdk.md](plugin-sdk.md#process-plugins)
  ("Sandbox") has the per-platform table.
- **Trust (FR-SEC-006).** In a build with the option, a plugin whose library no SHA-256
  allowlist pins is untrusted and runs at least at `Standard`. Pinning is the trust signal the
  loader already has; D14 adds signatures.
- **Where it is applied.** The engine sends the sandbox in its Hello (protocol version 5,
  appended like D12's limits). The host applies it after the resource limits and before it
  starts its worker threads or loads the plugin's library, so no plugin code runs unconfined.
  On Windows the engine starts the host with a restricted low integrity token in a Job Object
  limited to one process, and the host reports what it observes.
- **Reporting.** `ProcessPluginInfo::sandbox` (level in force), `sandbox_applied` (one line per
  measure) and `sandbox_unsupported` (what could not be applied, with the reason). The
  compile report shows the sandbox of each process boundary. Under `Fail`, any restriction
  the level needs that cannot be enforced fails the load with `FailedPrecondition`; extra
  layers (the Linux network namespace) are reported but do not count.
- **Remote hosts** are not sandboxed by the engine: they listen on the network and run their
  plugin in their own process ([remote-nodes.md](remote-nodes.md#limits)).

## §24.3 items

| §24.3 item | Status | Evidence |
|---|---|---|
| Built, packaged and license-reviewed on the target platforms | macOS: built, tested. Linux aarch64: built, tested in Docker. Linux x86_64: not compiled. Windows: syntax-checked with mingw, never built with MSVC or run | [Platforms](#platforms) |
| Process crash | Pass (macOS, Linux aarch64) | [Process crash and abnormal exit](#process-crash-and-abnormal-exit) |
| Abnormal exit | Pass (macOS, Linux aarch64) | same |
| Version coexistence | Pass (macOS, Linux aarch64) | [Version coexistence](#version-coexistence) |
| Resource cleanup | Pass, with one known limit | [Resource cleanup](#resource-cleanup) |
| Measurable benefit over the baseline | Containment observed; no performance claim | [Enforcement](#enforcement) |
| Can be turned off completely; no effect on the Core public API and the plugin ABI | Partly: off switch and plugin ABI pass; the C++ API gains fields in both builds | [Off switch, API and ABI](#off-switch-api-and-abi) |
| No change to Execution Domain, cancellation, backpressure and state semantics | Pass | [Semantics](#semantics) |
| No extension concept leaks into the public graph model | Pass | [Semantics](#semantics) |
| Upgrade regression and rollback plan | Defined | [Upgrade and rollback](#upgrade-and-rollback) |

### Platforms

- macOS 26.3 (Apple M1, Apple clang 17): Debug builds with the option OFF and ON, ON with
  `FE_WITH_SHM_IPC`, AddressSanitizer with the option ON and ThreadSanitizer with it OFF pass
  the full test suite (counts in the PR). `sandbox_init` with a string profile still works.
- Linux aarch64 (Docker Desktop's LinuxKit kernel 7.0, Ubuntu 24.04 image, GCC 13, glibc
  2.39): the option OFF and ON pass the full suite in three container configurations
  (default seccomp profile, `--security-opt seccomp=unconfined`, `--privileged`), and
  `process_sandbox_test` passes under AddressSanitizer with the option ON. Landlock ABI 8 is
  available in all three; unprivileged user namespaces only without Docker's seccomp profile.
  AF_ALG is refused in all three, so the SHA-256 checks (pinned libraries) were skipped there.
- Linux x86_64: not compiled (no x86_64 toolchain locally). The allowlist uses only system
  call names x86_64 has; the x32 bit check is x86_64-only code. CI job
  `sandbox (ubuntu-latest)` covers it.
- Windows: `sandbox_windows.cpp`, `process_windows.cpp` and `ipc_windows.cpp` pass a mingw-w64
  syntax check with and without the option; they have never been built with MSVC or run.
  CI job `sandbox (windows-latest)`.
- Sanitizers: LeakSanitizer's exit check needs `ptrace` and a non-thread `clone`, which the
  sandbox refuses: a sandboxed host under ASan on Linux prints "LeakSanitizer has encountered
  a fatal error" when it exits, and its leaks go unchecked (the tests still pass; the engine
  side is still checked). ThreadSanitizer's background thread makes the user namespace
  unavailable (reported, an extra layer).
- Android, iOS: not offered (the option depends on process plugins).
- Packaging and license: no third-party code (OS APIs only, the BPF program written by hand),
  no new installed artefact. A security review sign-off is still to be done.

### Enforcement

Observed with `tests/process_sandbox_test.cpp` (fe.test.slow's `escape` parameter) and a
direct probe of `apply_sandbox_to_self()`. "Refused" means the plugin's call failed with
`EPERM` or `EACCES` (or, Linux strict outside the allowlist, the host ended with `SIGSYS`).

| Measure | macOS 26.3 | Linux, Docker default | Linux, seccomp=unconfined | Linux, --privileged | Windows |
|---|---|---|---|---|---|
| write outside the scratch directory (standard, strict) | refused (sandbox_init) | refused (Landlock) | refused | refused | not run |
| write inside the scratch directory | works | works | works (with the user namespace's id mapping) | works | not run |
| read outside the allowed paths (strict) | refused | refused (Landlock) | refused | refused | reported unsupported |
| TCP connect, network none | refused | refused (seccomp socket filter; Landlock) | refused | refused | reported unsupported |
| TCP connect, network outbound | works | works | works | works | reported unsupported |
| start a program (`posix_spawn` /bin/sh) | refused | refused (seccomp; strict also clone) | refused | refused | not run (Job Object limit) |
| connect to another Unix socket (network none) | refused | refused (no new socket) | refused | refused | not run |
| signal another process (SIGCONT to the engine) | standard: works; strict: refused | standard: works; strict: refused | same | same | not run |
| system call outside the allowlist (`ptrace`) | n/a | standard: EPERM; strict: host ends (SIGSYS) | same | same | n/a |
| empty network namespace | n/a | reported unsupported (EPERM from Docker's seccomp profile) | applied | applied | n/a |
| no_new_privs | n/a | applied | applied | applied | n/a |
| restricted token, low integrity | n/a | n/a | n/a | n/a | compiled only |
| strict run of graphs, D8 artifact reads | pass | pass | pass | pass | not run |
| strict run with shared memory (`FE_WITH_SHM_IPC`) | pass | not built | not built | not built | not run |

### Process crash and abnormal exit

| Case | Test (`tests/process_sandbox_test.cpp`) | Result |
|---|---|---|
| Plugin aborts under strict | "A host that crashes under the sandbox is restarted by the failure policy" | Restart policy: the packet is lost, the run goes on on a new host, sandboxed the same way (`info.sandbox == Strict` after the restart) |
| A system call outside the strict allowlist (Linux) | "Strict on Linux: a system call outside the allowlist ends the host" | The host ends with `SIGSYS`; FailRun fails the run with "signal 31 (SIGSYS)"; the next run gets a new host |
| Existing crash isolation suites under a forced `Standard` | `process_plugin_test`, `process_limits_test`, `shm_ipc_test` in builds with the option | Pass: every unpinned test plugin runs sandboxed in those builds |

### Version coexistence

| Engine | Plugin host | Result | Test |
|---|---|---|---|
| with a sandbox request | protocol version 1 to 4 | `Fail`: the load fails ("speaks protocol version N, which has no sandbox"); `Degrade`: runs unconfined, reported | `process_transport_test`, `artifact_read_test` and `process_plugin_test` (bad_host `old`, under `Degrade`) |
| with a sandbox request | version 5 that answers without the sandbox | `Fail`: refused ("answered without the sandbox it was asked for") | bad_host default mode under `Degrade` in the same suites |
| version 1 to 4 | version 5 | no sandbox requested; the host reads no sandbox fields | `process_transport_test` "The plugin host answers each engine protocol version it speaks" |
| either | remote host | sandbox reported unsupported by the host; `RemoteNodeOptions` has none | code review |

### Resource cleanup

- The sandbox holds no resource: it ends with the host process. Landlock rulesets, the
  seccomp filter and the namespaces are the process's; the macOS profile and the Windows
  token likewise.
- Known limit: a sandboxed host cannot remove the engine's shared memory segments after the
  engine was killed (`FE_WITH_SHM_IPC`): its writes to the registry directory are refused. The
  next engine's start-up reaping removes them (`reap_stale_segments()`).

### Off switch, API and ABI

- **Build switch.** `FE_WITH_SANDBOX` (default OFF, needs `FE_WITH_PROCESS_PLUGINS`). Off,
  `sandbox_generic.cpp` reports every requested level unsupported, the trust rule does not
  apply, and behaviour is that of `main`: the full suite passes with only test edits that are
  inert in that build (a scratch directory and `Degrade` declared where a sandbox build needs
  them).
- **Public API.** Added in every build so that a build without the option can be asked for a
  level and say no: `SandboxLevel`, `SandboxNetwork`, `SandboxFailurePolicy`, `SandboxOptions`
  and `ProcessPluginOptions::sandbox`, three `ProcessPluginInfo` fields, `NodeOrigin::sandbox`
  (Core, default `"none"`) and `ReportBoundary::sandbox`. The compile report's JSON gains a
  `sandbox` key on process boundaries; its text form shows it only when not `none`.
- **ABI.** The plugin C ABI (`flowengine/plugin/`) is unchanged. The protocol moves to version
  5 with appended fields; versions 1 to 4 are still spoken.

### Semantics

- Execution domains, scheduling, cancellation, backpressure, checkpoints and state are
  untouched: the sandbox changes what system calls the host may make, not the protocol.
- Worker placement and QoS still apply in the host (the allowlist keeps `sched_setaffinity`,
  `setpriority` and `sched_setattr`).
- Artifact reads (D8) go over the channel and work under strict; so does shared memory
  (`FE_WITH_SHM_IPC`): the host maps the segments read-only.
- The graph model is unchanged; the sandbox is a property of a plugin host, shown in the
  compile report like the other boundary properties.

### Upgrade and rollback

- Upgrade: protocol version 5. An engine that asks for a sandbox refuses an older host under
  `Fail`; an engine that does not ask works with any host.
- Rollback, from least to most invasive: `SandboxFailurePolicy::Degrade` (runs where a measure
  is missing); pin the library with a SHA-256 allowlist (no forced sandbox); rebuild with
  `FE_WITH_SANDBOX=OFF` (the default); revert the D13 merge commit (the new fields go away
  with it, so code that sets them must be reverted too).

## Known limits

- Network `Outbound` or `Any`: the plugin can connect to local Unix sockets (seccomp cannot
  inspect paths, Landlock has no right for it), and services behind them (D-Bus, systemd's
  user manager, Docker) can start programs or write files outside the sandbox. Network
  `None` (the default, and what untrusted plugins get unless they declare more) refuses
  every new socket. `Outbound` does not prevent UDP bind.
- Linux `Standard`: the plugin can signal other processes of the user and change their CPU
  affinity and scheduling policy (`sched_setaffinity`, `sched_setscheduler`, `sched_setattr`
  on any process ID of the user); `Strict` limits signals to the host; affinity and policy
  stay open at both levels (the host's own threads need them).
- A host older than protocol version 5 loads the plugin during its handshake, before the
  engine can see its version and refuse it under `Fail`: the plugin's initialisation runs
  unconfined in that case, then the host is stopped.
- Linux: the seccomp allowlist is for x86_64 and little-endian aarch64; other architectures
  report it unsupported. A newer C library that uses a system call missing from the allowlist
  gets `EPERM` at `Standard` and is ended at `Strict`.
- Linux: a sanitizer runtime that starts threads before the host's handshake (TSan) makes the
  user namespace unavailable (reported); LeakSanitizer's exit check needs `ptrace`, which the
  sandbox refuses (see Platforms).
- macOS: `sandbox_init` is deprecated; the profile starts from `(allow default)`, so it
  restricts files, network, exec, fork and (strict) signals but not Mach services: a plugin
  can still ask launchd or LaunchServices to start an application. "No program started"
  means this process cannot exec one.
- Windows: no network restriction (needs an AppContainer or WFP); reads are not restricted;
  the scratch directory must carry a low integrity label. To check in the first Windows run:
  whether the console host (`conhost.exe`) counts against the Job Object's one-process
  limit. The low-labelled pipe is still accepted only from the host's process ID.

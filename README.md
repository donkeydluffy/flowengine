# FlowEngine

FlowEngine is a C++17 dataflow engine SDK for embedding multi-input/multi-output processing
graphs in applications. Nodes are local C++ classes registered by type ID; graphs are built
with a typed C++ Builder API or loaded from versioned JSON documents and run in-process on
named execution domains.

Milestone A (this release) covers:

- typed nodes and ports, immutable graph revisions, bounded edges with eight queue-full
  policies (including spill to disk), zero-copy fan-out of shared buffers;
- Input Groups with seven built-in matchers (ExactKey, NearestTimestamp, ZipByOrder,
  LatestValue/LatestBefore, WindowJoin, AnyInput, BarrierAll);
- SingleShot, FiniteBatch and ContinuousStream runs, watermarks, end-of-stream and aligned
  barriers, graceful/immediate/abort stops, timeouts;
- Run Plans (Prepare, Main, Finalize, Cleanup) with phase bindings, retries and rollback;
- typed parameters with Hot/Warm/Cold updates, config transactions with a Config Epoch,
  operations, state stores and checkpoints;
- revision cutover of a running graph instance (state carried over at a checkpoint barrier,
  the old run kept on failure, an explicit stop/start downgrade for incompatible state) and
  Warm updates of an execution domain's workers and CPU placement
  ([docs/cutover.md](docs/cutover.md)); devices joining and leaving a running device
  template through a cutover to the next Membership Epoch
  ([docs/membership.md](docs/membership.md));
- the optional `fe_text` module: JSON documents, static validation, compile report and
  semantic diff, and the `flowengine` CLI;
- the optional `fe_plugins` module: dynamic library plugins through a versioned pure-C ABI
  (Windows, macOS, Linux; see [docs/plugin-sdk.md](docs/plugin-sdk.md));
- the optional `fe_process_plugins` module and `flowengine-plugin-host`: the same plugins run
  in a separate host process over a copy-based local IPC channel, with crash isolation and
  restart/bypass/fail policies ([docs/plugin-sdk.md](docs/plugin-sdk.md#process-plugins));
- the optional `fe_remote` module and `flowengine-remote-host`: remote nodes, the same plugins
  served by a host on another machine over a fixed-peer TCP session with flow control,
  timeouts, cancellation and disconnect errors; the engine side runs on all five platforms
  ([docs/remote-nodes.md](docs/remote-nodes.md));
- the optional `fe_recording` module: recordings ([docs/recording-format.md](docs/recording-format.md))
  and their replay into a graph with playback control, time modes, mid-graph injection,
  side-effect isolation and version comparison ([docs/replay.md](docs/replay.md)), and shadow
  runs: a graph revision fed a live production instance's packets beside it, its outputs
  compared online ([docs/shadow-run.md](docs/shadow-run.md));
- the Control API (`fe_control`, `include/flowengine/control/`): document repository with
  publish and rollback, deployments with run control, config transactions, Operations, Run
  Plan runs, recording control, events, role-based permissions, an audit log and redacted
  diagnostic bundles, used by the CLI (`flowengine control`, `flowengine run`);
- the optional `fe_service` module and `flowengine-service`: the Control API over a
  self-written HTTP/1.1 + Server-Sent Events endpoint with token authentication, loopback by
  default ([docs/control-api.md](docs/control-api.md));
- Web Studio (`web/studio/`), served by `flowengine-service` at `/`: workspace, Run Plan and
  graph editors, Deployment Profile and CPU views, publish-to-start flow, run control and
  on-graph monitoring, recording timeline, debugger and version comparison
  ([docs/web-studio.md](docs/web-studio.md));
- debug sessions (`debug.h`) on graph instances and Run Plan Runs: breakpoints (before/after
  a node's activation, on an edge, conditional, by packet ID, before a phase), stepping by
  packet, bundle, activation and phase, data inspection, packet injection, replacement,
  dropping and duplication, the debug-tainted mark of a run, a production safe mode and
  minimal repro bundles of a recorded problem packet that the Node Test Harness runs
  (`flowengine repro`; [docs/debugging.md](docs/debugging.md));
- the Node Test Harness (`node_test_harness.h`) for testing one node type in isolation.
- `flowengine-soak` and `flowengine-bench`: long-run stability (no sustained RSS / handle /
  thread growth) and the reference throughput graph ([docs/benchmarking.md](docs/benchmarking.md)).

Out of scope for milestone A: dynamic plugins, process/remote nodes, recording/replay, the
web studio, CPU Restrict/Prefer placement (only Automatic; the capability query reports the
others as unsupported) and YAML. See [docs/plan-milestone-a.md](docs/plan-milestone-a.md)
(plan) and [docs/prd.md](docs/prd.md) (requirements).

## Layout

| Path | Contents |
|---|---|
| `include/flowengine/` | public C++ API (`flowengine.h` is the core umbrella header) |
| `include/flowengine/text/` | `fe_text` API: `json.h`, `documents.h`, `validation.h`, `diff.h` |
| `include/flowengine/plugin/` | the plugin C ABI (`abi.h`); `include/flowengine/plugin_loader.h` and `plugin_sdk.h` are the host and plugin-author C++ sides, `include/flowengine/process_plugin.h` runs plugins out of process, `include/flowengine/remote_node.h` uses node types of remote hosts |
| `src/` | `fe_core` implementation; `src/text/` is `fe_text`, `src/plugin/` is `fe_plugins`, `src/process_plugin/` is `fe_process_plugins` (with `fe_proxy_nodes`, the engine side it shares with remote nodes), `src/remote/` is `fe_remote` and the remote host, `src/reference/` the reference nodes |
| `tools/cli/` | the `flowengine` command-line tool |
| `tools/plugin_host/` | `flowengine-plugin-host`, the process that runs a process plugin |
| `tools/remote_host/` | `flowengine-remote-host`, the TCP host that serves remote nodes |
| `include/flowengine/control/`, `src/control/` | `fe_control`: the in-process Control API and its JSON commands |
| `include/flowengine/service/`, `src/service/`, `tools/service/` | `fe_service` and `flowengine-service`: HTTP/1.1 + SSE transport of the Control API |
| `examples/basic_graph/` | per-platform minimal example (C++) and its JSON documents |
| `examples/plugin/` | example dynamic plugin and a run plan that uses it |
| `scanner/` | `fe_scanner`: the 3D laser scanner pipeline (math, camera model, simulator, `scan.sim_source` node) and `fe_scan_sim`; see [scanner/README.md](scanner/README.md) |
| `tests/` | doctest unit tests and CLI tests |
| `tools/ci/` | CI helper scripts (public header check, plugin ABI layout check, supply-chain manifest, emulator/simulator smoke runs) |

## Build options

| Option | Default | Effect |
|---|---|---|
| `FE_BUILD_TESTS` | ON when top level | unit tests (doctest, vendored in `tests/third_party/`) |
| `FE_BUILD_EXAMPLES` | ON when top level | `examples/` and the `fe_reference_nodes` library |
| `FE_WITH_TEXT` | ON | optional `fe_text` module; `fe_core` never depends on it |
| `FE_BUILD_CLI` | ON when top level and `FE_WITH_TEXT` | the `flowengine` CLI (needs `fe_text`, links the reference nodes) |
| `FE_WITH_PLUGINS` | ON on Windows, macOS, Linux; OFF on Android, iOS | optional `fe_plugins` module (dynamic library plugins); `fe_core` never depends on it |
| `FE_WITH_PROCESS_PLUGINS` | as `FE_WITH_PLUGINS` (needs it) | optional `fe_process_plugins` module and `flowengine-plugin-host` (process plugins); `fe_core` never depends on it |
| `FE_WITH_REMOTE` | ON | optional `fe_remote` module (remote nodes, every platform) and, with `FE_WITH_PROCESS_PLUGINS`, `flowengine-remote-host` ([docs/remote-nodes.md](docs/remote-nodes.md)); `fe_core` never depends on it |
| `FE_WITH_DEBUG` | ON | the debugger (breakpoints, stepping, inspection, packet intervention, [docs/debugging.md](docs/debugging.md)) in `fe_core`; OFF compiles its hooks out of the scheduler and every debug entry point reports `Unimplemented` (public headers and ABI unchanged) |
| `FE_WITH_RECORDING` | ON | optional `fe_recording` module (recorder, reader, replay) and the CLI's `run --record` (with `--record-capacity`), `recording`, `replay` and `repro`; `fe_core` never depends on it |
| `FE_WITH_SERVICE` | ON on Windows, macOS, Linux (needs `FE_WITH_TEXT`); OFF on Android, iOS | optional `fe_service` module and `flowengine-service` ([docs/control-api.md](docs/control-api.md)); `fe_control` is built with it or the CLI; `fe_core` depends on neither |
| `FE_BUILD_TOOLS` | ON when top level on Windows, macOS, Linux; OFF on Android, iOS | `flowengine-soak` and `flowengine-bench` (long-run stability and reference throughput, [docs/benchmarking.md](docs/benchmarking.md)); need only `fe_core` |
| `FE_BUILD_SCANNER` | ON when top level | `scanner/`: the `fe_scanner` library, `fe_scan_sim` and, with `FE_BUILD_TESTS`, their tests ([docs/scanner-pipeline-design.md](docs/scanner-pipeline-design.md)); needs only `fe_core` |
| `FE_SANITIZE` | empty | `address`, `undefined` or `thread` for all targets |
| `FE_DEBUG_BUFFER_TRACKING` | OFF | buffer allocation/reference tracking and leak reports |
| `FE_NO_EXCEPTIONS` | OFF | build the libraries with exceptions disabled |

`fe_core` needs only a C++17 toolchain, CMake 3.20+ and threads; it has no third-party
dependencies. With every optional module off (`-DFE_WITH_TEXT=OFF -DFE_WITH_PLUGINS=OFF
-DFE_WITH_REMOTE=OFF`; the plugins switch also turns `FE_WITH_PROCESS_PLUGINS` off) the core,
the reference nodes and the basic example still build and run (FR-DEP-001).

## Building and testing

Desktop (Linux, macOS, Windows with a Visual Studio developer prompt):

```bash
cmake -S . -B build -G Ninja -DFE_BUILD_TESTS=ON
cmake --build build
ctest --test-dir build --output-on-failure
./build/examples/fe_basic_graph
```

Variants used in CI:

```bash
# sanitizers (thread, address, undefined), with buffer tracking
cmake -S . -B build-tsan -G Ninja -DFE_BUILD_TESTS=ON -DFE_SANITIZE=thread -DFE_DEBUG_BUFFER_TRACKING=ON
# exceptions disabled
cmake -S . -B build-noexc -G Ninja -DFE_BUILD_TESTS=ON -DFE_NO_EXCEPTIONS=ON
# optional modules off
cmake -S . -B build-min -G Ninja -DFE_BUILD_TESTS=ON -DFE_WITH_TEXT=OFF -DFE_WITH_PLUGINS=OFF
```

Android (NDK cross-compile; `arm64-v8a` and `x86_64` are built in CI):

```bash
cmake -S . -B build-android -G Ninja -DFE_BUILD_TESTS=ON \
  -DCMAKE_TOOLCHAIN_FILE=$ANDROID_NDK/build/cmake/android.toolchain.cmake \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-24 -DANDROID_STL=c++_static
cmake --build build-android
# on a device or emulator (adb): tools/ci/android_smoke.sh build-android
```

iOS (device `arm64`, or the simulator with `-DCMAKE_OSX_SYSROOT=iphonesimulator`):

```bash
cmake -S . -B build-ios -G Ninja -DFE_BUILD_TESTS=ON -DCMAKE_SYSTEM_NAME=iOS \
  -DCMAKE_OSX_SYSROOT=iphoneos -DCMAKE_OSX_ARCHITECTURES=arm64 \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=14.0 -DCMAKE_MACOSX_BUNDLE=OFF
cmake --build build-ios
# simulator build: tools/ci/ios_smoke.sh build-ios-sim
```

On iOS and Android node types are registered statically (local classes linked into the
application); the minimal example and the CLI call `fe::reference_nodes::register_all()`.

CI (`.github/workflows/ci.yml`) builds and tests on Linux (GCC, also `-O2`), macOS and
Windows (MSVC), runs the sanitizer, no-exceptions, minimal-module and lint jobs, builds
for Android (two ABIs, default and minimal modules) and iOS (device and simulator), and
runs the example, quick unit tests and the CLI on an Android x86_64 emulator and an iOS
simulator. Timing-sensitive suites run on desktop runners only.

Platform capabilities are queried at run time with `fe::Engine::capabilities()` (also
`flowengine capabilities`). In this release every platform reports Automatic CPU placement
as supported and Prefer/Restrict as unsupported; an engine or deployment requesting them
is rejected, never silently downgraded.

## Documents

Graphs, subgraphs, Run Plans, deployment profiles and run configs are JSON documents with a
`schemaVersion` (currently 1) and a `kind`; unknown fields are rejected with their JSON path.
The format is described in [include/flowengine/text/documents.h](include/flowengine/text/documents.h).
A graph:

```json
{
  "schemaVersion": 1,
  "kind": "flowengine.graph",
  "name": "basic_graph",
  "nodes": [
    {"id": "source", "type": "fe.ref.counter_source", "config": {"count": 5, "start": 1}},
    {"id": "fanout", "type": "fe.ref.fanout"},
    {"id": "add", "type": "fe.ref.add"}
  ],
  "edges": [
    {"from": "source.out", "to": "fanout.in"},
    {"from": "fanout.a", "to": "add.a"},
    {"from": "fanout.b", "to": "add.b", "options": {"policy": "DropOldest", "maxPackets": 4}}
  ],
  "outputs": [{"name": "sum", "from": "add.out"}]
}
```

A versioned subgraph (`flowengine.subgraph`: nodes, edges, external ports, parameters,
Operations and resource requirements) is used by a graph's `instances`; an instance with
`items` is a device template, expanded once per item into the flat graph the engine runs, with
node IDs `<template>__<item>__<node>` (`"cams[dev0].frames"` names one item's port,
`"cams[*].frames"` every item's). `flowengine expand` prints the flat graph. Items join and
leave a running deployment with `deployments.membership` ([docs/membership.md](docs/membership.md)).

## CLI

```text
flowengine validate <document.json> [--profile p.json] [--run-config r.json] [--secrets a,b]
                                    [--queue-budget bytes] [--format text|json]
flowengine report   <graph-or-plan.json> [--profile p.json] [--run-config r.json] [--format ...]
flowengine diff     <before.json> <after.json> [--format text|json]
flowengine expand   <graph.json> [--format text|json]
                    (validate, report, diff, expand and run take --subgraph <subgraph.json>)
flowengine run      <runplan.json> [--profile p.json] [--run-config r.json] [--format text|json]
flowengine types | capabilities | help | version
```

Exit codes: 0 success, 1 errors found / documents differ / Run not succeeded, 2 usage or
input error. `validate` reports diagnostics as `<severity> <code> <path>: <message>`;
the codes are listed in [include/flowengine/text/validation.h](include/flowengine/text/validation.h).
`run` executes a Run Plan with the reference nodes and prints its audit events and outputs;
`SecretRef` values are read from `FLOWENGINE_SECRET_<NAME>` environment variables.

```bash
cd examples/basic_graph
flowengine validate basic_plan.json --profile basic_profile.json --run-config basic_run_config.json
flowengine run basic_plan.json --profile basic_profile.json --run-config basic_run_config.json
flowengine report basic_graph.json
```

## Development

- Formatting: `clang-format` (`.clang-format`, checked with `--dry-run --Werror`).
- Static analysis: `clang-tidy` (`.clang-tidy`) over `src/`, `tools/` and `examples/`.
- `python3 tools/ci/check_public_headers.py` checks that public headers include only standard
  and `flowengine/` headers.
- `python3 tools/ci/check_abi_layout.py` compares the layout (sizes, alignments, member
  offsets) of every struct in the plugin C ABI header with `tools/ci/abi_layout_baseline.json`
  (NFR-MAINT-003; also the ctest test `abi_layout_check`). Only appending members or structs
  is allowed, and only by rerunning it with `--update-baseline`; any other change fails and
  needs a new `FE_PLUGIN_ABI_VERSION`.

## Release engineering

- **Supply-chain manifest (FR-DEP-003).** `cmake --build build --target fe_supply_chain_manifest`
  writes `build/flowengine-manifest.json` for the configured build (or run
  `python3 tools/ci/supply_chain_manifest.py --build-dir build`): project version, commit
  and source tree hash, the enabled `FE_*` options and optional modules, every third-party
  component of that build with version, license and the sha256 of its vendored files (the
  core and the optional modules have none; doctest is listed as test-only when
  `FE_BUILD_TESTS=ON`), the platform libraries the targets link, and the CVE scan status
  (not applicable while no shipped target has third-party code). CI uploads it as the
  `supply-chain-manifest-<os>` artifact.
- **Size and idle memory (NFR-LIGHT-004/005).** `tools/perf/measure_footprint.py` on a Release
  build; method and results in
  [docs/benchmarking.md](docs/benchmarking.md#footprint-core-size-increment-and-idle-memory).

cmake_minimum_required(VERSION 3.20)

project(flowengine VERSION 0.1.0 DESCRIPTION "FlowEngine dataflow engine SDK" LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
  set(FE_IS_TOP_LEVEL ON)
else()
  set(FE_IS_TOP_LEVEL OFF)
endif()

option(FE_BUILD_TESTS "Build FlowEngine unit tests" ${FE_IS_TOP_LEVEL})
option(FE_DEBUG_BUFFER_TRACKING "Track buffer allocation/reference/release and report leaks" OFF)
option(FE_NO_EXCEPTIONS "Compile fe_core with C++ exceptions disabled" OFF)
option(FE_WITH_TEXT "Build the optional fe_text module (JSON documents, validation, report, diff)" ON)
# Dynamic library plugins are a desktop capability (PRD §21): on by default on Windows,
# macOS and Linux, off on Android, iOS and other targets.
if(WIN32 OR (APPLE AND NOT IOS AND NOT CMAKE_SYSTEM_NAME MATCHES "^(iOS|tvOS|watchOS|visionOS)$")
   OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(FE_PLUGINS_DEFAULT ON)
else()
  set(FE_PLUGINS_DEFAULT OFF)
endif()
option(FE_WITH_PLUGINS "Build the optional fe_plugins module (dynamic library plugins, C ABI)"
       ${FE_PLUGINS_DEFAULT})
# The debugger (breakpoints, stepping, inspection, packet injection; flowengine/debug.h). Off,
# fe_core is built without its hooks (nothing is tested on the scheduler hot path) and every
# debug entry point reports Unimplemented; the public headers and ABI do not change.
option(FE_WITH_DEBUG "Build the debugger into fe_core (NFR-LIGHT-002)" ON)
option(FE_WITH_RECORDING "Build the optional fe_recording module (recording container, recorder, reader)" ON)
include(CMakeDependentOption)
# Process plugins (plugin host processes with copy-based IPC) are a desktop capability like
# dynamic plugins (PRD §21: conditional on Android, not a baseline on iOS); they reuse the
# dynamic plugin loader.
cmake_dependent_option(FE_WITH_PROCESS_PLUGINS
                       "Build the optional fe_process_plugins module and flowengine-plugin-host (needs FE_WITH_PLUGINS)"
                       ${FE_PLUGINS_DEFAULT} "FE_WITH_PLUGINS" OFF)
# Remote nodes (fixed-peer remote hosts over TCP, PRD §15.4): the client side is on every
# platform (Android and iOS connect to remote hosts as well); flowengine-remote-host, which
# runs plugins with the process plugin host, is built where process plugins are (desktop).
option(FE_WITH_REMOTE "Build the optional fe_remote module (remote nodes) and, with process plugins, flowengine-remote-host" ON)
# Zero-copy payloads between the engine and its plugin hosts through shared memory (C13,
# FR-IPC-004; docs/shm-ipc-admission.md): an optional extension, off everywhere until it has
# passed the PRD §24.3 admission on reference hardware. Desktop only, like process plugins.
# Off, the public API and ABI are those of a build without it.
cmake_dependent_option(FE_WITH_SHM_IPC
                       "Build zero-copy shared memory transfer for process plugins (needs FE_WITH_PROCESS_PLUGINS)"
                       OFF "FE_WITH_PROCESS_PLUGINS" OFF)
# OS sandbox of plugin hosts (D13, FR-SEC-006; docs/sandbox-admission.md): seccomp-bpf and
# Landlock on Linux, sandbox_init on macOS, a restricted low integrity token on Windows. An
# optional extension, off everywhere until it has passed the PRD §24.3 admission. Off, a
# requested sandbox level is reported unsupported; the public API and ABI do not change.
cmake_dependent_option(FE_WITH_SANDBOX
                       "Build the OS sandbox of process plugin hosts (needs FE_WITH_PROCESS_PLUGINS)"
                       OFF "FE_WITH_PROCESS_PLUGINS" OFF)
# Metal device backend (D15, FR-DATA-010; docs/gpu-metal-admission.md): a DeviceBackend on the
# system's Metal device, called from C++ through the Objective-C runtime (no Objective-C
# sources, no third-party headers). An optional extension in a library of its own
# (fe_gpu_metal), off everywhere until it has passed the PRD §24.3 admission; fe_core never
# links Metal. Apple platforms only: asking for it elsewhere is a configuration error.
option(FE_WITH_GPU_METAL "Build the Metal device backend fe_gpu_metal (macOS, iOS)" OFF)
if(FE_WITH_GPU_METAL AND NOT APPLE)
  message(FATAL_ERROR "FE_WITH_GPU_METAL needs an Apple platform (macOS or iOS); Metal is "
                      "not available on ${CMAKE_SYSTEM_NAME}")
endif()
# CUDA device backend (D16, FR-DATA-010; docs/gpu-cuda-admission.md): a DeviceBackend on an
# NVIDIA GPU through the CUDA driver API, which is loaded at run time (no CUDA toolkit or header
# is needed to build). An optional extension in a library of its own (fe_gpu_cuda), off
# everywhere until it has passed the PRD §24.3 admission. Linux and Windows only: asking for it
# elsewhere is a configuration error.
option(FE_WITH_GPU_CUDA "Build the CUDA device backend fe_gpu_cuda (Linux, Windows)" OFF)
if(FE_WITH_GPU_CUDA AND NOT (CMAKE_SYSTEM_NAME STREQUAL "Linux" OR WIN32))
  message(FATAL_ERROR "FE_WITH_GPU_CUDA needs Linux or Windows; the CUDA driver is not "
                      "available on ${CMAKE_SYSTEM_NAME}")
endif()
cmake_dependent_option(FE_BUILD_CLI "Build the flowengine CLI (tools/cli, needs FE_WITH_TEXT)"
                       ${FE_IS_TOP_LEVEL} "FE_WITH_TEXT" OFF)
# fe_service (flowengine-service: HTTP/1.1 + SSE in front of the Control API) is a desktop
# capability like plugins: on by default on Windows, macOS and Linux, off on mobile targets.
cmake_dependent_option(FE_WITH_SERVICE
                       "Build the optional fe_service module and flowengine-service (needs FE_WITH_TEXT)"
                       ${FE_PLUGINS_DEFAULT} "FE_WITH_TEXT" OFF)
option(FE_BUILD_EXAMPLES "Build the examples (examples/), linked against fe_reference_nodes" ${FE_IS_TOP_LEVEL})
# flowengine-soak and flowengine-bench (tools/perf, docs/benchmarking.md) need only fe_core,
# unlike the CLI (fe_text), so they have their own switch; desktop only, like plugins: they
# sample processes and drive reference workloads that mobile targets do not run.
if(FE_IS_TOP_LEVEL AND FE_PLUGINS_DEFAULT)
  set(FE_TOOLS_DEFAULT ON)
else()
  set(FE_TOOLS_DEFAULT OFF)
endif()
option(FE_BUILD_TOOLS "Build flowengine-soak and flowengine-bench (tools/perf)" ${FE_TOOLS_DEFAULT})
# The 3D laser scanner pipeline (scanner/, docs/scanner-pipeline-design.md): fe_scanner, its
# simulator and the fe_scan_sim tool. Needs only fe_core.
option(FE_BUILD_SCANNER "Build the scanner pipeline (scanner/: fe_scanner, fe_scan_sim)" ${FE_IS_TOP_LEVEL})
set(FE_SANITIZE "" CACHE STRING "Sanitizer for all targets: address, undefined, thread (empty = none)")
set_property(CACHE FE_SANITIZE PROPERTY STRINGS "" address undefined thread)

include(cmake/FlowEngineCompile.cmake)
fe_apply_sanitizer("${FE_SANITIZE}")

add_library(fe_core
  src/activation.cpp
  src/allocator.cpp
  src/artifact.cpp
  src/artifact_pull.cpp
  src/buffer.cpp
  src/buffer_pool.cpp
  src/buffer_view.cpp
  src/codec.cpp
  src/config.cpp
  src/copy_stats.cpp
  src/cpu.cpp
  src/cutover.cpp
  src/debug.cpp
  src/device_backend.cpp
  src/domain.cpp
  src/domain_phases.cpp
  src/edge_queue.cpp
  src/endpoint.cpp
  src/engine.cpp
  src/event_bus.cpp
  src/graph.cpp
  src/input_group.cpp
  src/input_group_custom.cpp
  src/input_group_matchers.cpp
  src/input_group_runtime.cpp
  src/instance.cpp
  src/instance_config.cpp
  src/instance_control.cpp
  src/instance_debug.cpp
  src/instance_operation.cpp
  src/instance_run.cpp
  src/instance_state.cpp
  src/log.cpp
  src/memory_transfer.cpp
  src/metrics.cpp
  src/node.cpp
  src/node_registry.cpp
  src/node_threads.cpp
  src/node_test_harness.cpp
  src/packet.cpp
  src/packet_codec.cpp
  src/phase_context.cpp
  src/ready_queue.cpp
  src/run.cpp
  src/run_plan.cpp
  src/schema_registry.cpp
  src/snapshot_ledger.cpp
  src/spill_store.cpp
  src/state.cpp
  src/state_services.cpp
  src/status.cpp
  src/warmup.cpp
  src/platform/aligned_alloc.cpp
  src/platform/linux_topology.cpp
)
add_library(flowengine::core ALIAS fe_core)

# CPU topology, affinity and QoS: one implementation per platform (src/platform/cpu.h).
if(WIN32)
  target_sources(fe_core PRIVATE src/platform/cpu_windows.cpp)
elseif(APPLE)
  target_sources(fe_core PRIVATE src/platform/cpu_darwin.cpp)
elseif(CMAKE_SYSTEM_NAME MATCHES "^(Linux|Android)$")
  target_sources(fe_core PRIVATE src/platform/cpu_linux.cpp)
else()
  target_sources(fe_core PRIVATE src/platform/cpu_generic.cpp)
endif()

# NUMA node of buffer memory (src/platform/numa.h). Android keeps the generic one: an app's
# seccomp filter may not allow get_mempolicy.
if(WIN32)
  target_sources(fe_core PRIVATE src/platform/numa_windows.cpp)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_sources(fe_core PRIVATE src/platform/numa_linux.cpp)
else()
  target_sources(fe_core PRIVATE src/platform/numa_generic.cpp)
endif()

# SHA-256 (src/platform/sha256.h): file artifact checksums (fe_core) and the plugin
# allowlist (fe_plugins).
if(WIN32)
  target_sources(fe_core PRIVATE src/platform/sha256_windows.cpp)
  target_link_libraries(fe_core PRIVATE bcrypt)
elseif(APPLE)
  target_sources(fe_core PRIVATE src/platform/sha256_darwin.cpp)
elseif(CMAKE_SYSTEM_NAME MATCHES "^(Linux|Android)$")
  target_sources(fe_core PRIVATE src/platform/sha256_linux.cpp)
else()
  target_sources(fe_core PRIVATE src/platform/sha256_generic.cpp)
endif()

target_include_directories(fe_core
  PUBLIC
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
  PRIVATE
    ${PROJECT_SOURCE_DIR}/src
)
target_compile_features(fe_core PUBLIC cxx_std_17)
fe_set_warnings(fe_core)

find_package(Threads REQUIRED)
target_link_libraries(fe_core PUBLIC Threads::Threads)

if(FE_DEBUG_BUFFER_TRACKING)
  # Private on purpose: tracking lives entirely in src/ so the public ABI is identical
  # with and without it. Callers query fe::buffer_tracking_enabled() at run time.
  target_compile_definitions(fe_core PRIVATE FE_DEBUG_BUFFER_TRACKING=1)
endif()

if(FE_WITH_DEBUG)
  # Public: tests and tools built on fe_core choose between the debugger and its absence.
  # Never read by a public header, so the ABI is the same either way.
  target_compile_definitions(fe_core PUBLIC FE_HAVE_DEBUG=1)
endif()

if(FE_NO_EXCEPTIONS)
  fe_disable_exceptions(fe_core)
endif()

if(FE_WITH_SHM_IPC)
  # SharedMemory buffer pools and adopted peer payloads (src/internal/shared_memory.h). The
  # definition is private, like buffer tracking: the public headers do not change.
  target_sources(fe_core PRIVATE src/shared_memory.cpp)
  if(WIN32)
    target_sources(fe_core PRIVATE src/platform/shm_windows.cpp)
  else()
    target_sources(fe_core PRIVATE src/platform/shm_posix.cpp)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
      # shm_open lives in librt before glibc 2.34 (an empty stub after).
      target_link_libraries(fe_core PRIVATE rt)
    endif()
  endif()
  target_compile_definitions(fe_core PRIVATE FE_WITH_SHM_IPC=1)
  message(STATUS "FlowEngine: zero-copy shared memory IPC enabled (FE_WITH_SHM_IPC)")
endif()

# Optional modules. Each depends on fe_core; fe_core never depends on them.

# fe_gpu_metal: the Metal device backend (include/flowengine/gpu/metal_backend.h). Metal and
# Foundation (for NSAutoreleasePool) are system frameworks, linked only here.
if(FE_WITH_GPU_METAL)
  add_library(fe_gpu_metal src/gpu/metal/metal_backend.cpp)
  add_library(flowengine::gpu_metal ALIAS fe_gpu_metal)
  target_link_libraries(fe_gpu_metal PUBLIC fe_core
                        PRIVATE "-framework Metal" "-framework Foundation" objc)
  fe_set_warnings(fe_gpu_metal)
  if(FE_NO_EXCEPTIONS)
    fe_disable_exceptions(fe_gpu_metal)
  endif()
  message(STATUS "FlowEngine: Metal device backend enabled (FE_WITH_GPU_METAL)")
endif()

# fe_dynamic_library (internal, not installed): the platform loader
# (src/platform/dynamic_library.h), shared by fe_plugins and fe_gpu_cuda so that one executable
# can link both.
if(FE_WITH_PLUGINS OR FE_WITH_GPU_CUDA)
  if(WIN32)
    add_library(fe_dynamic_library STATIC src/platform/dynamic_library_windows.cpp)
  else()
    add_library(fe_dynamic_library STATIC src/platform/dynamic_library_posix.cpp)
    target_link_libraries(fe_dynamic_library PUBLIC ${CMAKE_DL_LIBS})
  endif()
  target_link_libraries(fe_dynamic_library PUBLIC fe_core)
  target_include_directories(fe_dynamic_library PRIVATE ${PROJECT_SOURCE_DIR}/src)
  fe_set_warnings(fe_dynamic_library)
  if(FE_NO_EXCEPTIONS)
    fe_disable_exceptions(fe_dynamic_library)
  endif()
endif()

# fe_gpu_cuda: the CUDA device backend (include/flowengine/gpu/cuda_backend.h). Links no CUDA
# library: the driver is loaded at run time.
if(FE_WITH_GPU_CUDA)
  add_library(fe_gpu_cuda src/gpu/cuda/cuda_backend.cpp)
  add_library(flowengine::gpu_cuda ALIAS fe_gpu_cuda)
  target_link_libraries(fe_gpu_cuda PUBLIC fe_core PRIVATE fe_dynamic_library)
  target_include_directories(fe_gpu_cuda PRIVATE ${PROJECT_SOURCE_DIR}/src)
  fe_set_warnings(fe_gpu_cuda)
  if(FE_NO_EXCEPTIONS)
    fe_disable_exceptions(fe_gpu_cuda)
  endif()
  message(STATUS "FlowEngine: CUDA device backend enabled (FE_WITH_GPU_CUDA)")
endif()

# fe_text: self-written JSON reader/writer, versioned documents, static validation, compile
# report and semantic diff (FR-GRAPH-004/006/011/012, FR-PROTO-002).
if(FE_WITH_TEXT)
  add_library(fe_text
    src/text/codec.cpp
    src/text/diff.cpp
    src/text/documents.cpp
    src/text/json.cpp
    src/text/report.cpp
    src/text/subgraphs.cpp
    src/text/validation.cpp
    src/text/values.cpp
  )
  add_library(flowengine::text ALIAS fe_text)
  target_link_libraries(fe_text PUBLIC fe_core)
  target_include_directories(fe_text PRIVATE ${PROJECT_SOURCE_DIR}/src)
  fe_set_warnings(fe_text)
  if(FE_NO_EXCEPTIONS)
    fe_disable_exceptions(fe_text)
  endif()
endif()

# fe_plugins: loader and host side of the dynamic plugin C ABI (PRD §15.2,
# include/flowengine/plugin/abi.h). Platform loader and code signature code lives in
# src/platform/ (SHA-256 is in fe_core).
if(FE_WITH_PLUGINS)
  add_library(fe_plugins
    src/plugin/descriptor.cpp
    src/plugin/host_api.cpp
    src/plugin/loader.cpp
    src/plugin/plugin_node.cpp
  )
  add_library(flowengine::plugins ALIAS fe_plugins)
  target_link_libraries(fe_plugins PRIVATE fe_dynamic_library)
  # Code signatures (src/platform/codesign.h): Authenticode on Windows, Security.framework on
  # macOS; other platforms have no code signing API.
  if(WIN32)
    target_sources(fe_plugins PRIVATE src/platform/codesign_windows.cpp)
    target_link_libraries(fe_plugins PRIVATE wintrust crypt32)
  elseif(APPLE AND NOT IOS AND NOT CMAKE_SYSTEM_NAME MATCHES "^(iOS|tvOS|watchOS|visionOS)$")
    target_sources(fe_plugins PRIVATE src/platform/codesign_darwin.cpp)
    target_link_libraries(fe_plugins PRIVATE "-framework Security" "-framework CoreFoundation")
  else()
    target_sources(fe_plugins PRIVATE src/platform/codesign_generic.cpp)
  endif()
  target_link_libraries(fe_plugins PUBLIC fe_core)
  target_include_directories(fe_plugins PRIVATE ${PROJECT_SOURCE_DIR}/src)
  fe_set_warnings(fe_plugins)
  if(FE_NO_EXCEPTIONS)
    fe_disable_exceptions(fe_plugins)
  endif()
  # The plugin tests include a plugin written in C: the C compile check of the ABI header.
  if(FE_BUILD_TESTS)
    enable_language(C)
  endif()
endif()

# fe_net (internal, not installed): TCP sockets (src/platform/socket.h) and the byte-stream
# transports over them (src/platform/transport.h), shared by fe_service, fe_process_plugins
# and fe_remote so that one executable can link all of them.
if(FE_WITH_PROCESS_PLUGINS OR FE_WITH_SERVICE OR FE_WITH_REMOTE)
  add_library(fe_net STATIC src/platform/transport.cpp)
  if(WIN32)
    target_sources(fe_net PRIVATE src/platform/socket_windows.cpp)
    target_link_libraries(fe_net PUBLIC ws2_32)
  else()
    target_sources(fe_net PRIVATE src/platform/socket_posix.cpp)
  endif()
  target_link_libraries(fe_net PUBLIC fe_core)
  target_include_directories(fe_net PRIVATE ${PROJECT_SOURCE_DIR}/src)
  fe_set_warnings(fe_net)
  if(FE_NO_EXCEPTIONS)
    fe_disable_exceptions(fe_net)
  endif()
endif()

# fe_proxy_nodes (internal, not installed): what process plugins and remote nodes share on
# the engine side: the self-written protocol over a byte-stream transport (a Unix domain
# socket, a named pipe or TCP), the connection to a host and the node adapter. It needs
# neither the dynamic plugin loader nor process APIs, so remote nodes build on every platform.
if(FE_WITH_PROCESS_PLUGINS OR FE_WITH_REMOTE)
  add_library(fe_proxy_nodes STATIC
    src/process_plugin/protocol.cpp
    src/process_plugin/proxy_node.cpp
    src/process_plugin/session.cpp
    src/process_plugin/transport_stats.cpp
  )
  target_link_libraries(fe_proxy_nodes PUBLIC fe_core fe_net)
  target_include_directories(fe_proxy_nodes PRIVATE ${PROJECT_SOURCE_DIR}/src)
  if(FE_WITH_SHM_IPC)
    # The shared memory link of the protocol (src/process_plugin/shm_link.h).
    target_sources(fe_proxy_nodes PRIVATE src/process_plugin/shm_link.cpp)
    target_compile_definitions(fe_proxy_nodes PRIVATE FE_WITH_SHM_IPC=1)
  endif()
  fe_set_warnings(fe_proxy_nodes)
  if(FE_NO_EXCEPTIONS)
    fe_disable_exceptions(fe_proxy_nodes)
  endif()
endif()

# fe_process_plugins: process plugins (PRD §15.3): the engine-side loader, the plugin host
# (tools/plugin_host) and the connection to it. Process, channel and socket code lives in
# src/platform/.
if(FE_WITH_PROCESS_PLUGINS)
  add_library(fe_process_plugins
    src/process_plugin/host.cpp
    src/process_plugin/loader.cpp
    src/process_plugin/process_connection.cpp
  )
  add_library(flowengine::process_plugins ALIAS fe_process_plugins)
  if(WIN32)
    target_sources(fe_process_plugins PRIVATE src/platform/ipc_windows.cpp
                                              src/platform/process_windows.cpp)
  elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_sources(fe_process_plugins PRIVATE src/platform/ipc_posix.cpp
                                              src/platform/process_posix.cpp
                                              src/platform/cgroup_linux.cpp)
  else()
    target_sources(fe_process_plugins PRIVATE src/platform/ipc_posix.cpp
                                              src/platform/process_posix.cpp
                                              src/platform/cgroup_generic.cpp)
  endif()
  if(FE_WITH_SANDBOX AND WIN32)
    target_sources(fe_process_plugins PRIVATE src/platform/sandbox_windows.cpp)
  elseif(FE_WITH_SANDBOX AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_sources(fe_process_plugins PRIVATE src/platform/sandbox_linux.cpp)
  elseif(FE_WITH_SANDBOX AND CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    target_sources(fe_process_plugins PRIVATE src/platform/sandbox_darwin.cpp)
  else()
    target_sources(fe_process_plugins PRIVATE src/platform/sandbox_generic.cpp)
  endif()
  target_link_libraries(fe_process_plugins PUBLIC fe_plugins PRIVATE fe_proxy_nodes)
  target_include_directories(fe_process_plugins PRIVATE ${PROJECT_SOURCE_DIR}/src)
  if(FE_WITH_SHM_IPC)
    target_compile_definitions(fe_process_plugins PRIVATE FE_WITH_SHM_IPC=1)
  endif()
  if(FE_WITH_SANDBOX)
    target_compile_definitions(fe_process_plugins PRIVATE FE_WITH_SANDBOX=1)
    message(STATUS "FlowEngine: OS sandbox of plugin hosts enabled (FE_WITH_SANDBOX)")
  endif()
  fe_set_warnings(fe_process_plugins)
  if(FE_NO_EXCEPTIONS)
    fe_disable_exceptions(fe_process_plugins)
  endif()
endif()

# fe_remote: remote nodes (PRD §15.4): the engine side of a session with a remote host over
# TCP (include/flowengine/remote_node.h). Every platform; the remote host itself
# (tools/remote_host) needs the process plugin host and is built with fe_process_plugins.
if(FE_WITH_REMOTE)
  add_library(fe_remote
    src/remote/remote_connection.cpp
    src/remote/remote_loader.cpp
  )
  add_library(flowengine::remote ALIAS fe_remote)
  target_link_libraries(fe_remote PUBLIC fe_core PRIVATE fe_proxy_nodes)
  target_include_directories(fe_remote PRIVATE ${PROJECT_SOURCE_DIR}/src)
  fe_set_warnings(fe_remote)
  if(FE_NO_EXCEPTIONS)
    fe_disable_exceptions(fe_remote)
  endif()
endif()

# fe_recording: recorder (packet tap, pre-record rings, bounded writer), self-designed
# chunked + indexed container format and reader (FR-REC-001..007, docs/recording-format.md).
if(FE_WITH_RECORDING)
  add_library(fe_recording
    src/recording/chunk_codecs.cpp
    src/recording/compare.cpp
    src/recording/format.cpp
    src/recording/point_distance.cpp
    src/recording/reader.cpp
    src/recording/recorder.cpp
    src/recording/replay.cpp
    src/recording/replay_graph.cpp
    src/recording/shadow.cpp
    src/recording/storage.cpp
    src/recording/subset.cpp
    src/recording/writer.cpp
    src/platform/build_info.cpp
  )
  add_library(flowengine::recording ALIAS fe_recording)
  target_link_libraries(fe_recording PUBLIC fe_core)
  target_include_directories(fe_recording PRIVATE ${PROJECT_SOURCE_DIR}/src)
  fe_set_warnings(fe_recording)
  if(FE_NO_EXCEPTIONS)
    fe_disable_exceptions(fe_recording)
  endif()
endif()

# fe_control: the in-process Control API (repository, deployments, run control, config
# transactions, Operations, recording, events, access control, audit, diagnostics) and its
# JSON commands; the CLI and fe_service call it. Built when one of them is.
if(FE_WITH_TEXT AND (FE_BUILD_CLI OR FE_WITH_SERVICE))
  add_library(fe_control
    src/control/access.cpp
    src/control/artifact_control.cpp
    src/control/commands.cpp
    src/control/control.cpp
    src/control/cutover_control.cpp
    src/control/membership_control.cpp
    src/control/debug_control.cpp
    src/control/diagnostics.cpp
    src/control/gateway.cpp
    src/control/json_forms.cpp
    src/control/recording_control.cpp
    src/control/redaction.cpp
    src/control/repository.cpp
    src/control/repro.cpp
    src/control/shadow_control.cpp
  )
  add_library(flowengine::control ALIAS fe_control)
  target_link_libraries(fe_control PUBLIC fe_text)
  if(TARGET fe_recording)
    # fe_recording also provides the build information (src/platform/build_info.cpp).
    target_link_libraries(fe_control PRIVATE fe_recording)
    target_compile_definitions(fe_control PRIVATE FE_CONTROL_RECORDING=1)
  else()
    target_sources(fe_control PRIVATE src/platform/build_info.cpp)
  endif()
  target_include_directories(fe_control PRIVATE ${PROJECT_SOURCE_DIR}/src)
  fe_set_warnings(fe_control)
  if(FE_NO_EXCEPTIONS)
    fe_disable_exceptions(fe_control)
  endif()
endif()

# fe_service: HTTP/1.1 + SSE transport of the Control API (self-written parser, no TLS:
# loopback by default, remote access through a trusted gateway). Socket code lives in
# src/platform/.
if(FE_WITH_SERVICE)
  add_library(fe_service
    src/service/engines.cpp
    src/service/http.cpp
    src/service/service.cpp
  )
  add_library(flowengine::service ALIAS fe_service)
  target_link_libraries(fe_service PUBLIC fe_control PRIVATE fe_net)
  target_include_directories(fe_service PRIVATE ${PROJECT_SOURCE_DIR}/src)
  # Web Studio (web/studio) is embedded and served at / (docs/web-studio.md).
  file(GLOB fe_studio_files CONFIGURE_DEPENDS RELATIVE ${PROJECT_SOURCE_DIR}/web/studio
       ${PROJECT_SOURCE_DIR}/web/studio/*.html ${PROJECT_SOURCE_DIR}/web/studio/*.css
       ${PROJECT_SOURCE_DIR}/web/studio/*.js ${PROJECT_SOURCE_DIR}/web/studio/*.svg)
  list(SORT fe_studio_files)
  list(TRANSFORM fe_studio_files PREPEND ${PROJECT_SOURCE_DIR}/web/studio/ OUTPUT_VARIABLE
       fe_studio_paths)
  # A ';' would split the command argument.
  string(REPLACE ";" "|" fe_studio_names "${fe_studio_files}")
  add_custom_command(
    OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/generated/studio_assets.cpp
    COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=${PROJECT_SOURCE_DIR}/web/studio
            "-DFILES=${fe_studio_names}"
            -DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/generated/studio_assets.cpp
            -P ${PROJECT_SOURCE_DIR}/cmake/EmbedStudio.cmake
    DEPENDS ${fe_studio_paths} ${PROJECT_SOURCE_DIR}/cmake/EmbedStudio.cmake
    COMMENT "Embedding Web Studio"
    VERBATIM)
  target_sources(fe_service PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated/studio_assets.cpp)
  fe_set_warnings(fe_service)
  if(FE_NO_EXCEPTIONS)
    fe_disable_exceptions(fe_service)
  endif()
endif()

# Reference nodes (not part of fe_core): built for the examples, the CLI and the service.
if(FE_BUILD_EXAMPLES OR FE_BUILD_CLI OR FE_WITH_SERVICE)
  add_library(fe_reference_nodes src/reference/reference_nodes.cpp)
  add_library(flowengine::reference_nodes ALIAS fe_reference_nodes)
  target_link_libraries(fe_reference_nodes PUBLIC fe_core)
  fe_set_warnings(fe_reference_nodes)
  if(FE_NO_EXCEPTIONS)
    fe_disable_exceptions(fe_reference_nodes)
  endif()
endif()

if(FE_BUILD_CLI)
  add_subdirectory(tools/cli)
endif()

if(FE_WITH_PROCESS_PLUGINS)
  add_subdirectory(tools/plugin_host)
endif()

if(FE_WITH_REMOTE AND FE_WITH_PROCESS_PLUGINS)
  add_subdirectory(tools/remote_host)
endif()

if(FE_WITH_SERVICE)
  add_subdirectory(tools/service)
endif()

if(FE_BUILD_TOOLS)
  add_subdirectory(tools/perf)
endif()

# Release engineering (E9; FR-DEP-003, NFR-MAINT-003): the supply-chain manifest of this
# configuration (`cmake --build <dir> --target fe_supply_chain_manifest` writes
# <dir>/flowengine-manifest.json) and, with tests, the plugin C ABI layout check
# (tools/ci/check_abi_layout.py). Both are Python 3 standard-library scripts; without Python
# the target and the tests are absent.
if(FE_IS_TOP_LEVEL)
  find_package(Python3 QUIET COMPONENTS Interpreter)
endif()
if(Python3_Interpreter_FOUND)
  add_custom_target(fe_supply_chain_manifest
    COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/ci/supply_chain_manifest.py
            --source-dir ${PROJECT_SOURCE_DIR} --build-dir ${PROJECT_BINARY_DIR}
            --output ${PROJECT_BINARY_DIR}/flowengine-manifest.json
    COMMENT "Writing the supply-chain manifest"
    VERBATIM)
endif()

if(FE_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

# After tests/: the scanner tests reuse its doctest main (fe_doctest_main).
if(FE_BUILD_SCANNER)
  add_subdirectory(scanner)
endif()

if(FE_BUILD_EXAMPLES)
  add_subdirectory(examples)
endif()

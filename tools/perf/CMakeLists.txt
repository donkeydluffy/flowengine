# Long-run stability and throughput tools (FE_BUILD_TOOLS): flowengine-soak and
# flowengine-bench, and fe_perf, the code they share (growth detection, report writer, paced
# source / forwarder / sink nodes, process resource sampling). Only fe_core is required; the
# optional modules that are built add JSON reports (fe_text), recording (fe_recording) and
# plugin nodes (fe_plugins). The FlowEngine libraries never depend on these targets.
add_library(fe_perf STATIC
  args.cpp
  growth.cpp
  nodes.cpp
  report.cpp
)
# Process resource sampling is platform code: it lives in src/platform/ like every OS call,
# but is compiled into the tools only.
if(WIN32)
  target_sources(fe_perf PRIVATE ${PROJECT_SOURCE_DIR}/src/platform/process_stats_windows.cpp)
  target_link_libraries(fe_perf PRIVATE psapi)
elseif(APPLE)
  target_sources(fe_perf PRIVATE ${PROJECT_SOURCE_DIR}/src/platform/process_stats_darwin.cpp)
elseif(CMAKE_SYSTEM_NAME MATCHES "^(Linux|Android)$")
  target_sources(fe_perf PRIVATE ${PROJECT_SOURCE_DIR}/src/platform/process_stats_linux.cpp)
else()
  target_sources(fe_perf PRIVATE ${PROJECT_SOURCE_DIR}/src/platform/process_stats_generic.cpp)
endif()
# Build identification (os/arch/compiler): fe_recording already compiles it; reuse that copy
# when it is built so a program never links two.
if(TARGET fe_recording)
  target_link_libraries(fe_perf PUBLIC fe_recording)
  target_compile_definitions(fe_perf PUBLIC FE_PERF_WITH_RECORDING=1)
else()
  target_sources(fe_perf PRIVATE ${PROJECT_SOURCE_DIR}/src/platform/build_info.cpp)
endif()
if(TARGET fe_text)
  target_link_libraries(fe_perf PUBLIC fe_text)
  target_compile_definitions(fe_perf PUBLIC FE_PERF_WITH_TEXT=1)
endif()
if(TARGET fe_plugins)
  target_link_libraries(fe_perf PUBLIC fe_plugins)
  target_compile_definitions(fe_perf PUBLIC FE_PERF_WITH_PLUGINS=1)
endif()
target_link_libraries(fe_perf PUBLIC fe_core)
target_include_directories(fe_perf
  PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}
  PRIVATE ${PROJECT_SOURCE_DIR}/src)
fe_set_warnings(fe_perf)

add_executable(fe_soak soak.cpp)
set_target_properties(fe_soak PROPERTIES OUTPUT_NAME flowengine-soak)
target_link_libraries(fe_soak PRIVATE fe_perf)
target_include_directories(fe_soak PRIVATE ${PROJECT_SOURCE_DIR}/src)
fe_set_warnings(fe_soak)

add_executable(fe_bench bench.cpp)
set_target_properties(fe_bench PROPERTIES OUTPUT_NAME flowengine-bench)
target_link_libraries(fe_bench PRIVATE fe_perf)
target_include_directories(fe_bench PRIVATE ${PROJECT_SOURCE_DIR}/src)
fe_set_warnings(fe_bench)

# flowengine-codec-bench: ratio and speed of the built-in fe.lz codec (E10).
add_executable(fe_codec_bench codec_bench.cpp)
set_target_properties(fe_codec_bench PROPERTIES OUTPUT_NAME flowengine-codec-bench)
target_link_libraries(fe_codec_bench PRIVATE fe_perf)
fe_set_warnings(fe_codec_bench)

# flowengine-ipc-bench: large frames to process plugin nodes, copied (B8) and through shared
# memory (C13, FE_WITH_SHM_IPC), for the PRD §24.3 admission (docs/shm-ipc-admission.md).
# Needs process plugins; the example plugin and the plugin host built here are its defaults.
if(TARGET fe_process_plugins)
  add_executable(fe_ipc_bench ipc_bench.cpp)
  set_target_properties(fe_ipc_bench PROPERTIES OUTPUT_NAME flowengine-ipc-bench)
  target_link_libraries(fe_ipc_bench PRIVATE fe_perf fe_process_plugins)
  target_include_directories(fe_ipc_bench PRIVATE ${PROJECT_SOURCE_DIR}/src)
  if(FE_BUILD_EXAMPLES)
    add_dependencies(fe_ipc_bench fe_example_plugin fe_plugin_host)
    set(fe_ipc_bench_plugin "$<TARGET_FILE:fe_example_plugin>")
  else()
    add_dependencies(fe_ipc_bench fe_plugin_host)
    set(fe_ipc_bench_plugin "")
  endif()
  target_compile_definitions(fe_ipc_bench PRIVATE
    FE_IPC_BENCH_PLUGIN="${fe_ipc_bench_plugin}"
    FE_IPC_BENCH_PLUGIN_HOST="$<TARGET_FILE:fe_plugin_host>")
  if(FE_WITH_SHM_IPC)
    # The shared payload counters (src/process_plugin/shm_link.h).
    target_link_libraries(fe_ipc_bench PRIVATE fe_proxy_nodes)
    target_compile_definitions(fe_ipc_bench PRIVATE FE_WITH_SHM_IPC=1)
  endif()
  fe_set_warnings(fe_ipc_bench)
endif()

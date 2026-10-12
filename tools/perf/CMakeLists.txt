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

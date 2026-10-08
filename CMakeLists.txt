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
option(FE_BUILD_EXAMPLES "Build the examples (examples/), linked against fe_reference_nodes" ${FE_IS_TOP_LEVEL})
set(FE_SANITIZE "" CACHE STRING "Sanitizer for all targets: address, undefined, thread (empty = none)")
set_property(CACHE FE_SANITIZE PROPERTY STRINGS "" address undefined thread)

include(cmake/FlowEngineCompile.cmake)
fe_apply_sanitizer("${FE_SANITIZE}")

add_library(fe_core
  src/activation.cpp
  src/allocator.cpp
  src/artifact.cpp
  src/buffer.cpp
  src/buffer_pool.cpp
  src/buffer_view.cpp
  src/config.cpp
  src/copy_stats.cpp
  src/domain.cpp
  src/edge_queue.cpp
  src/engine.cpp
  src/graph.cpp
  src/input_group.cpp
  src/input_group_matchers.cpp
  src/input_group_runtime.cpp
  src/instance.cpp
  src/instance_config.cpp
  src/instance_control.cpp
  src/instance_operation.cpp
  src/instance_run.cpp
  src/instance_state.cpp
  src/log.cpp
  src/node.cpp
  src/node_registry.cpp
  src/packet.cpp
  src/packet_codec.cpp
  src/phase_context.cpp
  src/run.cpp
  src/run_plan.cpp
  src/spill_store.cpp
  src/state.cpp
  src/state_services.cpp
  src/status.cpp
  src/platform/aligned_alloc.cpp
)
add_library(flowengine::core ALIAS fe_core)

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

if(FE_NO_EXCEPTIONS)
  fe_disable_exceptions(fe_core)
endif()

# Reference nodes (optional, not part of fe_core): built for the examples and the CLI.
if(FE_BUILD_EXAMPLES)
  add_library(fe_reference_nodes src/reference/reference_nodes.cpp)
  add_library(flowengine::reference_nodes ALIAS fe_reference_nodes)
  target_link_libraries(fe_reference_nodes PUBLIC fe_core)
  fe_set_warnings(fe_reference_nodes)
endif()

if(FE_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

if(FE_BUILD_EXAMPLES)
  add_subdirectory(examples)
endif()

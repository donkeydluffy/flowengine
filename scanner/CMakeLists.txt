# fe_scanner: the 3D laser scanner pipeline (docs/scanner-pipeline-design.md). Self-written
# math, camera model, simulator and scanner nodes; depends only on fe_core, no third-party
# code. fe_core never depends on it.

add_library(fe_scanner STATIC
  src/io/serialization.cpp
  src/math/geometry.cpp
  src/nodes/sim_source.cpp
  src/recon/ply.cpp
  src/sim/mesh.cpp
  src/sim/scene.cpp
  src/sim/simulator.cpp
  src/vision/camera.cpp
)
add_library(flowengine::scanner ALIAS fe_scanner)
target_include_directories(fe_scanner PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_link_libraries(fe_scanner PUBLIC fe_core)
fe_set_warnings(fe_scanner)
if(FE_NO_EXCEPTIONS)
  fe_disable_exceptions(fe_scanner)
endif()
# No fused multiply-add contraction: the simulator's images stay byte-identical across
# compilers and targets that would contract differently (libm is the remaining variable).
if(NOT MSVC)
  target_compile_options(fe_scanner PRIVATE -ffp-contract=off)
endif()

# fe_scan_sim: writes simulated frames (PGM), ground truth and calibration for inspection.
add_executable(fe_scan_sim tools/fe_scan_sim.cpp)
target_link_libraries(fe_scan_sim PRIVATE fe_scanner)
fe_set_warnings(fe_scan_sim)
if(FE_NO_EXCEPTIONS)
  fe_disable_exceptions(fe_scan_sim)
endif()

if(FE_BUILD_TESTS)
  # Same doctest setup as tests/CMakeLists.txt (fe_doctest_main is defined there).
  function(fe_add_scanner_test name)
    add_executable(${name} tests/${name}.cpp $<TARGET_OBJECTS:fe_doctest_main>)
    target_include_directories(${name} SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/tests/third_party)
    target_link_libraries(${name} PRIVATE fe_scanner)
    target_compile_definitions(${name} PRIVATE DOCTEST_CONFIG_USE_STD_HEADERS)
    fe_set_warnings(${name})
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
      target_compile_options(${name} PRIVATE -Wno-free-nonheap-object)
    endif()
    add_test(NAME ${name} COMMAND ${name})
  endfunction()

  fe_add_scanner_test(scanner_math_test)
  fe_add_scanner_test(scanner_camera_test)
  fe_add_scanner_test(scanner_serialization_test)
  fe_add_scanner_test(scanner_mesh_test)
  fe_add_scanner_test(scanner_simulator_test)
  fe_add_scanner_test(scanner_sim_source_test)
endif()

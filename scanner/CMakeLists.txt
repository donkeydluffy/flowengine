# fe_scanner: the 3D laser scanner pipeline (docs/scanner-pipeline-design.md). Self-written
# math, camera model, simulator and scanner nodes; depends only on fe_core, no third-party
# code. fe_core never depends on it.

add_library(fe_scanner STATIC
  graphs/main_graph.cpp
  graphs/scan_plan.cpp
  src/io/file_stream.cpp
  src/io/fragment_io.cpp
  src/io/payloads.cpp
  src/io/preview_payload.cpp
  src/io/serialization.cpp
  src/io/tracking_io.cpp
  src/math/geometry.cpp
  src/nodes/finalize_nodes.cpp
  src/nodes/fragment_nodes.cpp
  src/nodes/frame_replay.cpp
  src/nodes/node_support.cpp
  src/nodes/preview_fusion_node.cpp
  src/nodes/recognition.cpp
  src/nodes/reconstruction.cpp
  src/nodes/sim_source.cpp
  src/nodes/tracking_node.cpp
  src/recon/cloud_file.cpp
  src/recon/fragment_fusion.cpp
  src/recon/merge.cpp
  src/recon/mesher.cpp
  src/recon/ply.cpp
  src/recon/ply_writer.cpp
  src/recon/preview_fusion.cpp
  src/recon/voxel_grid.cpp
  src/sim/evaluation.cpp
  src/sim/mesh.cpp
  src/sim/scene.cpp
  src/sim/simulator.cpp
  src/track/bundle_adjust.cpp
  src/track/tracking.cpp
  src/vision/camera.cpp
  src/vision/markers.cpp
  src/vision/parallel.cpp
  src/vision/recon.cpp
  src/vision/stripes.cpp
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

# Peak RSS for fe_scan_bench and fe_scan_run: the platform's process accounting
# (src/platform/process_stats_*.cpp), compiled into these tools as into tools/perf.
if(WIN32)
  set(FE_SCAN_PROCESS_STATS ${PROJECT_SOURCE_DIR}/src/platform/process_stats_windows.cpp)
  set(FE_SCAN_PROCESS_STATS_LIBS psapi)
elseif(APPLE)
  set(FE_SCAN_PROCESS_STATS ${PROJECT_SOURCE_DIR}/src/platform/process_stats_darwin.cpp)
elseif(CMAKE_SYSTEM_NAME MATCHES "^(Linux|Android)$")
  set(FE_SCAN_PROCESS_STATS ${PROJECT_SOURCE_DIR}/src/platform/process_stats_linux.cpp)
else()
  set(FE_SCAN_PROCESS_STATS ${PROJECT_SOURCE_DIR}/src/platform/process_stats_generic.cpp)
endif()

# fe_scan_bench: per-frame time of the recognition, reconstruction and tracking functions.
add_executable(fe_scan_bench tools/fe_scan_bench.cpp ${FE_SCAN_PROCESS_STATS})
target_link_libraries(fe_scan_bench PRIVATE fe_scanner ${FE_SCAN_PROCESS_STATS_LIBS})
target_include_directories(fe_scan_bench PRIVATE ${PROJECT_SOURCE_DIR}/src)
fe_set_warnings(fe_scan_bench)
if(FE_NO_EXCEPTIONS)
  fe_disable_exceptions(fe_scan_bench)
endif()

# fe_scan_graph: throughput of the whole Main graph replaying fe_scan_sim frames.
add_executable(fe_scan_graph tools/fe_scan_graph.cpp)
target_link_libraries(fe_scan_graph PRIVATE fe_scanner)
fe_set_warnings(fe_scan_graph)
if(FE_NO_EXCEPTIONS)
  fe_disable_exceptions(fe_scan_graph)
endif()

# fe_scan_run: a whole scan through the laser_scan Run Plan, Finalize alone, and its accuracy.
add_executable(fe_scan_run tools/fe_scan_run.cpp ${FE_SCAN_PROCESS_STATS})
target_link_libraries(fe_scan_run PRIVATE fe_scanner ${FE_SCAN_PROCESS_STATS_LIBS})
target_include_directories(fe_scan_run PRIVATE ${PROJECT_SOURCE_DIR}/src)
fe_set_warnings(fe_scan_run)
if(FE_NO_EXCEPTIONS)
  fe_disable_exceptions(fe_scan_run)
endif()

# fe_scan_viewer: minimal macOS viewer of the live preview (Objective-C++, Metal; system
# frameworks only). Opt-in, not part of fe_scanner or of the tests.
option(FE_SCANNER_VIEWER "Build the macOS preview viewer (scanner/tools/viewer_macos)" OFF)
if(FE_SCANNER_VIEWER)
  if(NOT APPLE)
    message(FATAL_ERROR "FE_SCANNER_VIEWER needs macOS (Cocoa, Metal, MetalKit)")
  endif()
  enable_language(OBJCXX)
  add_executable(fe_scan_viewer tools/viewer_macos/fe_scan_viewer.mm)
  target_link_libraries(fe_scan_viewer PRIVATE fe_scanner "-framework Cocoa" "-framework Metal"
                        "-framework MetalKit" "-framework QuartzCore" "-framework ImageIO"
                        "-framework CoreGraphics")
  target_compile_options(fe_scan_viewer PRIVATE -fobjc-arc)
  fe_set_warnings(fe_scan_viewer)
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
    if(NOT ARGN)
      add_test(NAME ${name} COMMAND ${name})
      return()
    endif()
    # ACCURACY: the file also has 1600x1200 accuracy cases (doctest test suite "accuracy");
    # ACCURACY_ONLY: it has nothing else. They take about a minute each optimized and more
    # than ten unoptimized, so they are a separate ctest entry registered only for optimized
    # configurations.
    if(ARGN STREQUAL "ACCURACY")
      add_test(NAME ${name} COMMAND ${name} --test-suite-exclude=accuracy)
    endif()
    get_property(multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
    if(multi_config)
      add_test(NAME ${name}_accuracy COMMAND ${name} --test-suite=accuracy
               CONFIGURATIONS Release RelWithDebInfo MinSizeRel)
    elseif(CMAKE_BUILD_TYPE MATCHES "^(Release|RelWithDebInfo|MinSizeRel)$")
      add_test(NAME ${name}_accuracy COMMAND ${name} --test-suite=accuracy)
    endif()
  endfunction()

  fe_add_scanner_test(scanner_math_test)
  fe_add_scanner_test(scanner_camera_test)
  fe_add_scanner_test(scanner_serialization_test)
  fe_add_scanner_test(scanner_mesh_test)
  fe_add_scanner_test(scanner_simulator_test)
  fe_add_scanner_test(scanner_sim_source_test)
  fe_add_scanner_test(scanner_stripes_test ACCURACY_ONLY)
  fe_add_scanner_test(scanner_markers_test ACCURACY)
  fe_add_scanner_test(scanner_recon_test ACCURACY)
  fe_add_scanner_test(scanner_payloads_test)
  fe_add_scanner_test(scanner_nodes_test)
  fe_add_scanner_test(scanner_tracking_test ACCURACY)
  fe_add_scanner_test(scanner_graph_test)
  fe_add_scanner_test(scanner_preview_test ACCURACY)
  fe_add_scanner_test(scanner_finalize_test)
  fe_add_scanner_test(scanner_plan_test)
  fe_add_scanner_test(scanner_simd_test)
  fe_add_scanner_test(scanner_parallel_test)
  fe_add_scanner_test(scanner_ba_test)
endif()

# Unit tests. doctest v2.5.3 (single header, MIT) is vendored at
# third_party/doctest/doctest.h from
# https://raw.githubusercontent.com/doctest/doctest/v2.5.3/doctest/doctest.h
# (sha256 cfd518a3ef90f67e1f3ba514df23fb3627437de1a2feeba78cf5062a40021421).
# It is linked only into test executables, never into fe_core.

add_library(fe_doctest_main OBJECT doctest_main.cpp)
# SYSTEM keeps third-party warnings out of our -Wall/-Wpedantic/-Werror builds.
target_include_directories(fe_doctest_main SYSTEM PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/third_party)
target_compile_features(fe_doctest_main PUBLIC cxx_std_17)
# doctest forward-declares std stream types unless told to include the standard headers;
# recent MSVC standard libraries reject those declarations.
target_compile_definitions(fe_doctest_main PRIVATE DOCTEST_CONFIG_USE_STD_HEADERS)

function(fe_add_test name)
  add_executable(${name} ${name}.cpp $<TARGET_OBJECTS:fe_doctest_main>)
  target_include_directories(${name} SYSTEM PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/third_party)
  target_link_libraries(${name} PRIVATE fe_core)
  target_compile_definitions(${name} PRIVATE DOCTEST_CONFIG_USE_STD_HEADERS)
  fe_set_warnings(${name})
  add_test(NAME ${name} COMMAND ${name})
endfunction()

# White-box tests that drive internal components directly (src/internal headers).
function(fe_add_internal_test name)
  fe_add_test(${name})
  target_include_directories(${name} PRIVATE ${PROJECT_SOURCE_DIR}/src)
endfunction()

fe_add_test(status_test)
fe_add_test(buffer_pool_test)
fe_add_test(write_lease_test)
fe_add_test(buffer_view_test)
fe_add_test(packet_test)
fe_add_test(fanout_test)
fe_add_test(refcount_stress_test)
fe_add_test(buffer_tracking_test)
fe_add_test(graph_builder_test)
fe_add_test(engine_basic_test)
fe_add_test(queue_policy_test)
fe_add_test(engine_fanout_test)
fe_add_test(concurrency_test)
fe_add_test(async_stress_test)
fe_add_internal_test(input_group_test)
fe_add_internal_test(edge_control_test)
fe_add_test(input_group_engine_test)
fe_add_test(input_group_stress_test)
fe_add_test(run_modes_test)
fe_add_test(control_packet_test)
fe_add_test(timeout_test)
fe_add_test(stream_stress_test)
fe_add_test(run_plan_test)
fe_add_test(run_lifecycle_test)
fe_add_test(run_isolation_test)
fe_add_test(config_test)
fe_add_test(config_stress_test)
fe_add_test(operation_test)
fe_add_test(state_test)

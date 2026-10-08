# Per-platform minimal example (PRD §21.1): needs only fe_core and fe_reference_nodes.
add_executable(fe_basic_graph basic_graph/main.cpp)
target_link_libraries(fe_basic_graph PRIVATE fe_reference_nodes)
fe_set_warnings(fe_basic_graph)

if(FE_BUILD_TESTS)
  add_test(NAME basic_graph_example COMMAND fe_basic_graph)
endif()

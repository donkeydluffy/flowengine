# Per-platform minimal example (PRD §21.1): needs only fe_core and fe_reference_nodes.
add_executable(fe_basic_graph basic_graph/main.cpp)
target_link_libraries(fe_basic_graph PRIVATE fe_reference_nodes)
fe_set_warnings(fe_basic_graph)

if(FE_BUILD_TESTS)
  add_test(NAME basic_graph_example COMMAND fe_basic_graph)
endif()

# Example dynamic plugin (FE_WITH_PLUGINS): a shared library built against the plugin C ABI
# header and the header-only C++ helper only; it links nothing from FlowEngine.
if(FE_WITH_PLUGINS)
  add_library(fe_example_plugin MODULE plugin/checksum_plugin.cpp)
  target_include_directories(fe_example_plugin PRIVATE ${PROJECT_SOURCE_DIR}/include)
  target_compile_features(fe_example_plugin PRIVATE cxx_std_17)
  set_target_properties(fe_example_plugin PROPERTIES
    PREFIX ""
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON)
  fe_set_warnings(fe_example_plugin)
endif()

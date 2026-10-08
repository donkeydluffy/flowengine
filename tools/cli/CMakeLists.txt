# flowengine CLI (FE_BUILD_CLI): validate / report / diff / run, with the reference nodes.
add_executable(fe_cli main.cpp)
set_target_properties(fe_cli PROPERTIES OUTPUT_NAME flowengine)
target_link_libraries(fe_cli PRIVATE fe_text fe_reference_nodes)
fe_set_warnings(fe_cli)

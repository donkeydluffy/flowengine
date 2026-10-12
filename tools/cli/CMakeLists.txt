# flowengine CLI (FE_BUILD_CLI): validate / report / diff, run and control through the
# Control API (fe_control), recording with fe_recording, with the reference nodes.
add_executable(fe_cli main.cpp)
set_target_properties(fe_cli PROPERTIES OUTPUT_NAME flowengine)
target_link_libraries(fe_cli PRIVATE fe_control fe_reference_nodes)
fe_set_warnings(fe_cli)
# fe_process_plugins links fe_plugins itself.
if(TARGET fe_process_plugins)
  target_link_libraries(fe_cli PRIVATE fe_process_plugins)
  target_compile_definitions(fe_cli PRIVATE FE_CLI_WITH_PLUGINS=1 FE_CLI_WITH_PROCESS_PLUGINS=1)
elseif(TARGET fe_plugins)
  target_link_libraries(fe_cli PRIVATE fe_plugins)
  target_compile_definitions(fe_cli PRIVATE FE_CLI_WITH_PLUGINS=1)
endif()
if(TARGET fe_recording)
  target_link_libraries(fe_cli PRIVATE fe_recording)
  target_compile_definitions(fe_cli PRIVATE FE_CLI_RECORDING=1)
endif()

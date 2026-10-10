# flowengine-plugin-host (FE_WITH_PROCESS_PLUGINS): the plugin host process an engine starts
# for each process plugin (include/flowengine/process_plugin.h). The loader looks for it next
# to the running executable by default, so it is placed next to the CLI when that is built.
add_executable(fe_plugin_host main.cpp)
set_target_properties(fe_plugin_host PROPERTIES OUTPUT_NAME flowengine-plugin-host)
target_link_libraries(fe_plugin_host PRIVATE fe_process_plugins)
target_include_directories(fe_plugin_host PRIVATE ${PROJECT_SOURCE_DIR}/src)
fe_set_warnings(fe_plugin_host)
if(TARGET fe_cli)
  set_target_properties(fe_plugin_host PROPERTIES RUNTIME_OUTPUT_DIRECTORY
                                                  $<TARGET_FILE_DIR:fe_cli>)
endif()

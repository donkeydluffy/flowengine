# flowengine-remote-host (FE_WITH_REMOTE with FE_WITH_PROCESS_PLUGINS, desktop): serves the node
# types of a plugin library to engines over TCP (include/flowengine/remote_node.h,
# docs/remote-nodes.md), with the plugin host's code. Placed next to the CLI when that is built.
add_executable(fe_remote_host main.cpp ${PROJECT_SOURCE_DIR}/src/remote/remote_host.cpp)
set_target_properties(fe_remote_host PROPERTIES OUTPUT_NAME flowengine-remote-host)
target_link_libraries(fe_remote_host PRIVATE fe_process_plugins fe_proxy_nodes fe_net)
target_include_directories(fe_remote_host PRIVATE ${PROJECT_SOURCE_DIR}/src)
fe_set_warnings(fe_remote_host)
if(TARGET fe_cli)
  set_target_properties(fe_remote_host PROPERTIES RUNTIME_OUTPUT_DIRECTORY
                                                  $<TARGET_FILE_DIR:fe_cli>)
endif()

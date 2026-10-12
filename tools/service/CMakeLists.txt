# flowengine-service (FE_WITH_SERVICE): the Control API over HTTP/1.1 + SSE with the
# reference nodes (and dynamic plugins with fe_plugins); docs/control-api.md.
add_executable(fe_service_bin main.cpp)
set_target_properties(fe_service_bin PROPERTIES OUTPUT_NAME flowengine-service)
target_link_libraries(fe_service_bin PRIVATE fe_service fe_reference_nodes)
fe_set_warnings(fe_service_bin)
if(TARGET fe_plugins)
  target_link_libraries(fe_service_bin PRIVATE fe_plugins)
  target_compile_definitions(fe_service_bin PRIVATE FE_SERVICE_WITH_PLUGINS=1)
endif()
if(TARGET fe_remote)
  target_link_libraries(fe_service_bin PRIVATE fe_remote)
  target_compile_definitions(fe_service_bin PRIVATE FE_SERVICE_WITH_REMOTE=1)
endif()

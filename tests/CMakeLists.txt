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

# fe_add_test(name [libraries...]): links fe_core unless other libraries are given.
function(fe_add_test name)
  set(libraries ${ARGN})
  if(NOT libraries)
    set(libraries fe_core)
  endif()
  add_executable(${name} ${name}.cpp $<TARGET_OBJECTS:fe_doctest_main>)
  target_include_directories(${name} SYSTEM PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/third_party)
  target_link_libraries(${name} PRIVATE ${libraries})
  target_compile_definitions(${name} PRIVATE DOCTEST_CONFIG_USE_STD_HEADERS)
  fe_set_warnings(${name})
  # GCC 15 reports -Wfree-nonheap-object when an inlined temporary std::vector<std::string>
  # built from a braced list is freed (a false positive); tests pass such lists everywhere.
  if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_compile_options(${name} PRIVATE -Wno-free-nonheap-object)
  endif()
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
fe_add_internal_test(custom_matcher_test)
fe_add_test(custom_matcher_engine_test)
fe_add_test(run_modes_test)
fe_add_test(control_packet_test)
fe_add_test(timeout_test)
fe_add_test(stream_stress_test)
fe_add_test(run_plan_test)
fe_add_test(artifact_catalog_test)
fe_add_test(run_lifecycle_test)
fe_add_test(run_isolation_test)
fe_add_test(config_test)
fe_add_test(config_stress_test)
fe_add_test(operation_test)
fe_add_internal_test(state_test)
# CRC32C of the process plugin protocol's chunks (E3).
fe_add_internal_test(crc32c_test)
# Payload codecs and the built-in fe.lz compression (E10).
fe_add_test(codec_test)
fe_add_test(cutover_test)
fe_add_test(membership_test)
fe_add_test(finalize_test)
fe_add_test(finalize_stress_test)
fe_add_test(rerun_test)
fe_add_internal_test(cpu_topology_test)
fe_add_internal_test(numa_metadata_test)
fe_add_internal_test(numa_allocation_test)
fe_add_internal_test(cpu_placement_test)
fe_add_test(cpu_placement_stress_test)
fe_add_test(thread_service_test)
fe_add_test(phase_activation_test)
fe_add_internal_test(domain_phases_test)
fe_add_test(async_finalize_test)
# Deadline Hint: ready queue order and miss policies (E13, FR-QOS-003).
fe_add_internal_test(ready_queue_test)
fe_add_test(deadline_test)
fe_add_test(warmup_test)
fe_add_test(log_context_test)
fe_add_test(event_stream_test)
fe_add_test(node_metrics_test)
fe_add_test(observability_overhead_test)
fe_add_test(packet_tap_test)
if(FE_WITH_DEBUG)
  fe_add_internal_test(debug_test)
  fe_add_test(debug_intervention_test)
else()
  # FE_WITH_DEBUG=OFF: the debug entry points report Unimplemented (NFR-LIGHT-002).
  fe_add_test(debug_disabled_test)
endif()
fe_add_test(node_test_harness_test)
fe_add_test(memory_transfer_test)
if(FE_WITH_SHM_IPC)
  target_compile_definitions(memory_transfer_test PRIVATE FE_WITH_SHM_IPC=1)
endif()
fe_add_test(device_backend_test)
# The Metal device backend (D15, FE_WITH_GPU_METAL); its cases return early, with a message,
# where the system has no Metal device.
if(FE_WITH_GPU_METAL)
  fe_add_test(metal_backend_test fe_gpu_metal)
endif()
# The CUDA device backend (D16, FE_WITH_GPU_CUDA); its device cases return early, with a
# message, where the CUDA driver or a device is missing. The loader cases run everywhere.
if(FE_WITH_GPU_CUDA)
  fe_add_test(cuda_backend_test fe_gpu_cuda)
  target_include_directories(cuda_backend_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
endif()

if(TARGET fe_reference_nodes)
  fe_add_test(reference_nodes_test fe_reference_nodes)
endif()

# Plugin tests (optional module fe_plugins): the test plugins are shared libraries whose
# paths are compiled into the tests as <TARGET>_PATH.
if(TARGET fe_plugins)
  add_subdirectory(plugins)
  function(fe_add_plugin_test name)
    fe_add_test(${name} fe_plugins)
    add_dependencies(${name} ${FE_TEST_PLUGINS})
    foreach(plugin ${FE_TEST_PLUGINS})
      string(TOUPPER ${plugin} upper)
      target_compile_definitions(${name} PRIVATE ${upper}_PATH="$<TARGET_FILE:${plugin}>")
    endforeach()
  endfunction()

  fe_add_plugin_test(plugin_loader_test)
  fe_add_plugin_test(plugin_node_test)
  fe_add_plugin_test(plugin_stress_test)
  # Code signatures (D14, FR-SEC-005): the ad-hoc and unsigned variants on macOS.
  fe_add_plugin_test(plugin_signature_test)
  target_include_directories(plugin_signature_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
endif()

# The wire format of payload chunks (E3): sequence numbers and checksums, on captured bytes.
if(TARGET fe_proxy_nodes)
  fe_add_test(chunk_checksum_test fe_proxy_nodes fe_net)
  target_include_directories(chunk_checksum_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
endif()

# Process plugin tests (optional module fe_process_plugins): the test plugins run in the
# plugin host (FE_PLUGIN_HOST_PATH) and in misbehaving fake hosts (tests/plugins/bad_host.cpp,
# FE_BAD_HOST_PATH). They spawn processes: a timeout keeps a hung child from wedging ctest.
if(TARGET fe_process_plugins)
  function(fe_add_process_plugin_test name)
    fe_add_test(${name} fe_process_plugins)
    add_dependencies(${name} ${FE_TEST_PLUGINS} fe_plugin_host fe_bad_host)
    foreach(plugin ${FE_TEST_PLUGINS})
      string(TOUPPER ${plugin} upper)
      target_compile_definitions(${name} PRIVATE ${upper}_PATH="$<TARGET_FILE:${plugin}>")
    endforeach()
    target_compile_definitions(${name} PRIVATE
      FE_PLUGIN_HOST_PATH="$<TARGET_FILE:fe_plugin_host>"
      FE_BAD_HOST_PATH="$<TARGET_FILE:fe_bad_host>")
    if(FE_WITH_SHM_IPC)
      target_compile_definitions(${name} PRIVATE FE_WITH_SHM_IPC=1)
    endif()
    if(FE_WITH_SANDBOX)
      target_compile_definitions(${name} PRIVATE FE_WITH_SANDBOX=1)
    endif()
    set_tests_properties(${name} PROPERTIES TIMEOUT 300)
  endfunction()

  fe_add_process_plugin_test(process_plugin_test)
  # Resource limits of plugin hosts (D12).
  fe_add_process_plugin_test(process_limits_test)
  # OS sandbox of plugin hosts (D13): enforced with FE_WITH_SANDBOX, reported unsupported
  # without it.
  fe_add_process_plugin_test(process_sandbox_test)
  # Artifact reads by handle across the process boundary (D8).
  fe_add_process_plugin_test(artifact_read_test)
  # The protocol over each transport and against version 1 peers (internal headers).
  fe_add_process_plugin_test(process_transport_test)
  target_include_directories(process_transport_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
  target_link_libraries(process_transport_test PRIVATE fe_proxy_nodes fe_net)
  # Transport metrics (E5, FR-OBS-006): round trips, bandwidth, serialization time.
  fe_add_process_plugin_test(transport_metrics_test)
  target_include_directories(transport_metrics_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
  target_link_libraries(transport_metrics_test PRIVATE fe_proxy_nodes fe_net)

  # Zero-copy shared memory transfer (C13, FE_WITH_SHM_IPC): pools, leases, crashes of either
  # side, version coexistence and cleanup. fe_shm_helper is the process the tests kill.
  if(FE_WITH_SHM_IPC)
    add_executable(fe_shm_helper shm_helper.cpp)
    target_link_libraries(fe_shm_helper PRIVATE fe_process_plugins fe_proxy_nodes)
    target_include_directories(fe_shm_helper PRIVATE ${PROJECT_SOURCE_DIR}/src)
    target_compile_definitions(fe_shm_helper PRIVATE FE_WITH_SHM_IPC=1)
    fe_set_warnings(fe_shm_helper)
    fe_add_process_plugin_test(shm_ipc_test)
    target_include_directories(shm_ipc_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
    target_link_libraries(shm_ipc_test PRIVATE fe_proxy_nodes fe_net)
    add_dependencies(shm_ipc_test fe_shm_helper)
    target_compile_definitions(shm_ipc_test PRIVATE
      FE_SHM_HELPER_PATH="$<TARGET_FILE:fe_shm_helper>")
  endif()
endif()

# Remote node tests (optional module fe_remote): the test plugin served by
# flowengine-remote-host on the loopback interface (FE_REMOTE_HOST_PATH, desktop builds).
if(TARGET fe_remote_host)
  fe_add_test(remote_node_test fe_remote fe_process_plugins)
  add_dependencies(remote_node_test fe_test_plugin fe_bad_gpu_port fe_remote_host)
  target_include_directories(remote_node_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
  target_compile_definitions(remote_node_test PRIVATE
    FE_TEST_PLUGIN_PATH="$<TARGET_FILE:fe_test_plugin>"
    FE_BAD_GPU_PORT_PATH="$<TARGET_FILE:fe_bad_gpu_port>"
    FE_REMOTE_HOST_PATH="$<TARGET_FILE:fe_remote_host>")
  set_tests_properties(remote_node_test PROPERTIES TIMEOUT 300)
  # Remote peers through the Control API (C3).
  if(TARGET fe_control)
    fe_add_test(remote_control_test fe_remote fe_control fe_process_plugins)
    add_dependencies(remote_control_test fe_test_plugin fe_remote_host)
    target_include_directories(remote_control_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
    target_compile_definitions(remote_control_test PRIVATE
      FE_TEST_PLUGIN_PATH="$<TARGET_FILE:fe_test_plugin>"
      FE_REMOTE_HOST_PATH="$<TARGET_FILE:fe_remote_host>")
    set_tests_properties(remote_control_test PROPERTIES TIMEOUT 300)
    # flowengine run with remote peers (tools/cli).
    if(TARGET fe_cli)
      add_dependencies(remote_control_test fe_cli)
      target_compile_definitions(remote_control_test PRIVATE FE_CLI_PATH="$<TARGET_FILE:fe_cli>")
    endif()
  endif()
endif()

# fe_recording tests (optional module).
if(TARGET fe_recording)
  fe_add_test(recording_test fe_recording)
  fe_add_test(recording_stress_test fe_recording)
  fe_add_test(recording_format_test fe_recording)
  fe_add_test(replay_test fe_recording)
  fe_add_test(replay_stress_test fe_recording)
  fe_add_test(compare_test fe_recording)
  fe_add_test(shadow_test fe_recording)
  target_include_directories(recording_format_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
  # Recordings written by earlier SDK versions (NFR-COMP-003).
  target_compile_definitions(recording_format_test
                             PRIVATE FE_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
  target_include_directories(compare_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
endif()

# fe_text tests (optional module).
if(TARGET fe_text)
  function(fe_add_text_test name)
    if(TARGET fe_reference_nodes)
      fe_add_test(${name} fe_text fe_reference_nodes)
      target_compile_definitions(${name} PRIVATE FE_TEST_REFERENCE_NODES=1)
    else()
      fe_add_test(${name} fe_text)
    endif()
    target_include_directories(${name} PRIVATE ${PROJECT_SOURCE_DIR}/src)
  endfunction()

  fe_add_text_test(text_json_test)
  fe_add_text_test(text_documents_test)
  fe_add_text_test(text_validation_test)
  fe_add_text_test(text_subgraph_test)
  fe_add_text_test(text_device_list_test)
  fe_add_text_test(text_transfer_test)
  fe_add_text_test(schema_registry_test)
endif()

# fe_control tests (Control API: permissions, audit, diagnostics, repository, run control).
if(TARGET fe_control)
  fe_add_test(control_test fe_control)
  fe_add_test(access_test fe_control)
  target_include_directories(access_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
  fe_add_test(rerun_control_test fe_control)
  fe_add_test(run_metrics_control_test fe_control)
  # Revision cutover and Domain updates through the Control API (shadow runs and recordings
  # need fe_recording).
  if(TARGET fe_recording)
    fe_add_test(cutover_control_test fe_control fe_recording)
    target_compile_definitions(cutover_control_test PRIVATE FE_TEST_RECORDING=1)
  else()
    fe_add_test(cutover_control_test fe_control)
  endif()
  set_tests_properties(cutover_control_test PROPERTIES TIMEOUT 300)
  # Membership changes through the Control API (recordings need fe_recording).
  if(TARGET fe_recording)
    fe_add_test(membership_control_test fe_control fe_recording)
    target_compile_definitions(membership_control_test PRIVATE FE_TEST_RECORDING=1)
  else()
    fe_add_test(membership_control_test fe_control)
  endif()
  set_tests_properties(membership_control_test PROPERTIES TIMEOUT 300)
  if(TARGET fe_recording)
    # Repro bundles (needs fe_recording besides the Control API).
    fe_add_test(repro_test fe_control fe_recording)
    target_include_directories(repro_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
    # flowengine recording info of a recording the control plane made (tools/cli; spawned
    # with fe_process_plugins' platform code).
    if(TARGET fe_cli AND TARGET fe_process_plugins)
      add_dependencies(repro_test fe_cli)
      target_link_libraries(repro_test PRIVATE fe_process_plugins)
      target_compile_definitions(repro_test PRIVATE FE_CLI_PATH="$<TARGET_FILE:fe_cli>")
    endif()
  endif()
  target_include_directories(control_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
  target_compile_definitions(control_test PRIVATE
    FE_TEST_CLI_SCRIPT="${CMAKE_CURRENT_SOURCE_DIR}/cli/control_script.json")
  set_tests_properties(control_test PROPERTIES TIMEOUT 300)
endif()

# fe_service tests (HTTP parser, loopback service: auth, commands, SSE, limits).
if(TARGET fe_service)
  fe_add_test(service_test fe_service)
  target_include_directories(service_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
  set_tests_properties(service_test PROPERTIES TIMEOUT 300)
  # flowengine-service arguments (tools/service): --allow-remote-peer is checked while parsing
  # (a value before --help passes parsing; a malformed one is a usage error, exit code 2).
  if(TARGET fe_service_bin)
    set(fe_service_run ${CMAKE_COMMAND} -DCLI=$<TARGET_FILE:fe_service_bin>
                       -DWORKDIR=${CMAKE_CURRENT_BINARY_DIR})
    add_test(NAME service_allow_remote_peer
             COMMAND ${fe_service_run} "-DARGS=--allow-remote-peer|10.0.0.7:7000|--help"
                     -DEXPECT_CODE=0 "-DEXPECT_OUTPUT=usage: flowengine-service"
                     -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/run_cli.cmake)
    add_test(NAME service_allow_remote_peer_malformed
             COMMAND ${fe_service_run}
                     "-DARGS=--data-dir|service_bad_peer_data|--port|0|--allow-remote-peer|[::1"
                     -DEXPECT_CODE=2
                     "-DEXPECT_OUTPUT=--allow-remote-peer '\\[::1'.*<host>\\[:<port>\\]"
                     -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/run_cli.cmake)
    set_tests_properties(service_allow_remote_peer_malformed PROPERTIES TIMEOUT 30)
    # --manage: plain-text tokens and unresolvable SecretRefs fail before anything starts.
    add_test(NAME service_manage_plaintext_token
             COMMAND ${fe_service_run}
                     "-DARGS=--data-dir|service_manage_data|--port|0|--manage|${CMAKE_CURRENT_SOURCE_DIR}/cli/engines_plaintext.json"
                     -DEXPECT_CODE=1 "-DEXPECT_OUTPUT=never written in plain text"
                     -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/run_cli.cmake)
    add_test(NAME service_manage_missing_secret
             COMMAND ${fe_service_run}
                     "-DARGS=--data-dir|service_manage_data|--port|0|--manage|${CMAKE_CURRENT_SOURCE_DIR}/cli/engines_manifest.json"
                     -DEXPECT_CODE=1 "-DEXPECT_OUTPUT=FLOWENGINE_SECRET_TEST_UNSET_PEER_TOKEN"
                     -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/run_cli.cmake)
    set_tests_properties(service_manage_plaintext_token service_manage_missing_secret
                         PROPERTIES TIMEOUT 30)
    # --safe-mode refuses a plugin without a valid code signature (D14, FR-SEC-010): the
    # test plugin is unsigned or ad-hoc signed (macOS) and Linux has no code signatures. A
    # --plugin-sha256 pin governs instead: the plugin loads and the start goes on to --manage.
    if(TARGET fe_test_plugin)
      add_test(NAME service_safe_mode_unsigned_plugin
               COMMAND ${fe_service_run}
                       "-DARGS=--port|0|--safe-mode|--plugin|$<TARGET_FILE:fe_test_plugin>"
                       -DEXPECT_CODE=2 "-DEXPECT_OUTPUT=the required code signature"
                       -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/run_cli.cmake)
      add_test(NAME service_safe_mode_pinned_plugin
               COMMAND ${fe_service_run}
                       "-DARGS=--data-dir|service_manage_data|--port|0|--safe-mode|--plugin-sha256|@SHA256@|--plugin|$<TARGET_FILE:fe_test_plugin>|--manage|${CMAKE_CURRENT_SOURCE_DIR}/cli/engines_plaintext.json"
                       -DSHA256_FILE=$<TARGET_FILE:fe_test_plugin>
                       -DEXPECT_CODE=1 "-DEXPECT_OUTPUT=never written in plain text"
                       "-DREJECT_OUTPUT=signature"
                       -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/run_cli.cmake)
      set_tests_properties(service_safe_mode_unsigned_plugin service_safe_mode_pinned_plugin
                           PROPERTIES TIMEOUT 30)
      # Hashing the plugin needs SHA-256, which Linux takes from the kernel crypto API: where
      # AF_ALG is refused (e.g. Docker) the start fails before --manage; skip there.
      set_tests_properties(service_safe_mode_pinned_plugin
                           PROPERTIES SKIP_REGULAR_EXPRESSION "SHA-256 is unavailable")
    endif()
  endif()
  # Web Studio (web/studio): the browser-free logic and the syntax of every script, when
  # Node.js is installed (no packages needed).
  find_program(FE_NODE node)
  if(FE_NODE)
    add_test(NAME studio_core_test
             COMMAND ${FE_NODE} ${CMAKE_CURRENT_SOURCE_DIR}/studio/core_test.js
                     ${PROJECT_SOURCE_DIR}/web/studio/core.js)
    file(GLOB fe_studio_scripts CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/web/studio/*.js)
    foreach(script IN LISTS fe_studio_scripts)
      get_filename_component(script_name ${script} NAME_WE)
      add_test(NAME studio_syntax_${script_name} COMMAND ${FE_NODE} --check ${script})
    endforeach()
  endif()
endif()

# CLI tests (tools/cli): run the binary on fixtures and check exit codes and output through
# cli/run_cli.cmake (portable; '|' separates arguments and expected regexes).
if(TARGET fe_cli)
  set(fe_examples ${PROJECT_SOURCE_DIR}/examples/basic_graph)
  set(fe_cli_dir ${CMAKE_CURRENT_SOURCE_DIR}/cli)

  # fe_add_cli_test(<name> <exit code> <args> [EXPECT <regexes>] [REJECT <regexes>]
  #                 [CLEAN <paths>]): CLEAN paths are removed before each run.
  function(fe_add_cli_test name code args)
    cmake_parse_arguments(CLI "" "EXPECT;REJECT;JSON;CLEAN" "" ${ARGN})
    set(command ${CMAKE_COMMAND} -DCLI=$<TARGET_FILE:fe_cli> "-DARGS=${args}"
                -DEXPECT_CODE=${code} -DWORKDIR=${fe_cli_dir})
    if(DEFINED CLI_CLEAN)
      list(APPEND command "-DCLEAN=${CLI_CLEAN}")
    endif()
    if(DEFINED CLI_EXPECT)
      list(APPEND command "-DEXPECT_OUTPUT=${CLI_EXPECT}")
    endif()
    if(DEFINED CLI_REJECT)
      list(APPEND command "-DREJECT_OUTPUT=${CLI_REJECT}")
    endif()
    if(DEFINED CLI_JSON)
      list(APPEND command "-DEXPECT_JSON=${CLI_JSON}")
    endif()
    list(APPEND command -P ${fe_cli_dir}/run_cli.cmake)
    add_test(NAME cli_${name} COMMAND ${command})
  endfunction()

  set(basic_inputs
      "--profile|${fe_examples}/basic_profile.json|--run-config|${fe_examples}/basic_run_config.json")

  fe_add_cli_test(validate_graph 0 "validate|${fe_examples}/basic_graph.json"
                  EXPECT "valid flowengine\\.graph" REJECT "error ")
  fe_add_cli_test(validate_plan 0 "validate|${fe_examples}/basic_plan.json|${basic_inputs}"
                  EXPECT "valid flowengine\\.runplan")
  fe_add_cli_test(validate_errors 1 "validate|bad_graph.json"
                  EXPECT "error graph\\.node-type \\$\\.nodes\\[1\\]\\.type|error graph\\.params \\$\\.nodes\\[0\\]\\.config|error graph\\.required-input \\$\\.nodes\\[3\\]|error params\\.missing-required|warning domain\\.unknown|4 errors, 1 warning")
  fe_add_cli_test(validate_json 1 "validate|bad_graph.json|--format|json"
                  EXPECT "\"code\": \"graph\\.node-type\"|\"path\": \"\\$\\.nodes\\[1\\]\\.type\"|\"errors\": 4")
  # Restrict binds on Linux and Windows; elsewhere it is refused (Fail) or degraded.
  if(CMAKE_SYSTEM_NAME MATCHES "^(Linux|Windows|Android)$")
    fe_add_cli_test(validate_restrict_placement 0
                    "validate|${fe_examples}/basic_graph.json|--profile|restrict_profile.json"
                    EXPECT "valid flowengine\\.graph" REJECT "placement-unsupported")
    fe_add_cli_test(capabilities 0 "capabilities"
                    EXPECT "automatic=supported|prefer=supported|restrict=supported|cpu topology")
  else()
    fe_add_cli_test(validate_restrict_placement 1
                    "validate|${fe_examples}/basic_graph.json|--profile|restrict_profile.json"
                    EXPECT "error platform\\.placement-unsupported restrict_profile\\.json:\\$\\.executionDomains\\[0\\]\\.placement")
    fe_add_cli_test(validate_degraded_placement 0
                    "validate|${fe_examples}/basic_graph.json|--profile|degrade_profile.json"
                    EXPECT "warning platform\\.placement-degraded degrade_profile\\.json:\\$\\.executionDomains\\[0\\]\\.placement")
    fe_add_cli_test(capabilities 0 "capabilities" EXPECT "automatic=supported|restrict=unsupported")
  endif()
  fe_add_cli_test(validate_bad_selector 1
                  "validate|${fe_examples}/basic_graph.json|--profile|bad_selector_profile.json"
                  EXPECT "error domain\\.invalid bad_selector_profile\\.json:\\$\\.executionDomains\\[0\\]: execution domain 'pinned': CPU 2 is both requested and excluded")
  fe_add_cli_test(usage_missing_document 2 "validate" EXPECT "takes 1 document")
  fe_add_cli_test(usage_unknown_command 2 "frobnicate" EXPECT "unknown command")
  fe_add_cli_test(usage_bad_format 2 "validate|bad_graph.json|--format|xml" EXPECT "--format")
  fe_add_cli_test(usage_unknown_option 2 "validate|bad_graph.json|--frob|1" EXPECT "unknown option")
  fe_add_cli_test(missing_file 2 "validate|no_such_file.json" EXPECT "cannot read")
  # Subgraphs and device templates (FR-GRAPH-007/008): --subgraph supplies a versioned
  # subgraph the graph does not define inline.
  set(fe_subgraph "--subgraph|counter_subgraph.json")
  fe_add_cli_test(expand_template 0 "expand|template_graph.json|${fe_subgraph}"
                  EXPECT "cams__dev0__source|cams__dev1__source\\.out"
                  REJECT "\"instances\"")
  fe_add_cli_test(expand_template_json 0
                  "expand|template_graph.json|${fe_subgraph}|--format|json"
                  JSON "instances.1.id=cams[dev1]|instances.1.nodes.0=cams__dev1__source|document.outputs.0.from=cams__dev0__pass.out")
  fe_add_cli_test(expand_unresolved 1 "expand|template_graph.json"
                  EXPECT "\\$\\.instances\\[0\\]\\.subgraph: .*counter_chain@1")
  fe_add_cli_test(validate_template 0 "validate|template_graph.json|${fe_subgraph}"
                  EXPECT "valid flowengine\\.graph")
  fe_add_cli_test(report_template 0 "report|template_graph.json|${fe_subgraph}"
                  EXPECT "subgraph instances:|cams\\[dev1\\]: counter_chain@1 from \\$\\.instances\\[0\\]\\.items\\[1\\]")
  fe_add_cli_test(diff_template 1
                  "diff|template_graph.json|template_graph_more.json|${fe_subgraph}"
                  EXPECT "\\+ instance +instances\\[cams\\[dev2\\]\\]|1 difference"
                  REJECT "\\+ node")
  # A Main deviceTemplate naming the graph's template validates, as the plan runs.
  fe_add_cli_test(validate_device_template 0 "validate|device_template_plan.json"
                  EXPECT "valid flowengine\\.runplan" REJECT "error ")
  # Inline subgraphs get the external port checks of a subgraph document.
  fe_add_cli_test(validate_inline_subgraph_ports 1 "validate|inline_subgraph_bad_ports.json"
                  EXPECT "error graph\\.port-ref \\$\\.subgraphs\\[0\\]\\.inputs\\[1\\]|error graph\\.duplicate \\$\\.subgraphs\\[0\\]\\.outputs\\[1\\]|2 errors")
  fe_add_cli_test(usage_subgraph_version 2 "validate|template_graph.json|--subgraph|template_graph.json"
                  EXPECT "needs \"name\" and \"version\"")
  fe_add_cli_test(diff_identical 0 "diff|${fe_examples}/basic_graph.json|${fe_examples}/basic_graph.json"
                  EXPECT "no differences")
  fe_add_cli_test(diff_changed 1 "diff|${fe_examples}/basic_graph.json|basic_graph_changed.json"
                  EXPECT "~ param +nodes\\[source\\]\\.config\\.count: 5 -> 7|~ domain +nodes\\[pass\\]\\.domain: \"\" -> \"io\"|\\+ node +nodes\\[extra\\]|\\+ edge +edges\\[add\\.out->extra\\.in\\]|\\+ edge +edges\\[fanout\\.b->add\\.b\\]\\.options|5 differences")
  fe_add_cli_test(diff_json 1 "diff|${fe_examples}/basic_graph.json|basic_graph_changed.json|--format|json"
                  EXPECT "\"differences\": 5|\"category\": \"domain\"|\"category\": \"param\"|\"category\": \"edge\"")
  fe_add_cli_test(run_plan 0 "run|${fe_examples}/basic_plan.json|${basic_inputs}"
                  EXPECT "RunStarted|PhaseSucceeded Main|RunFinished|outcome: Succeeded|output sum: 5 packets|\"value\":10")
  fe_add_cli_test(run_plan_json 0 "run|${fe_examples}/basic_plan.json|--format|json"
                  EXPECT "\"outcome\": \"Succeeded\"|\"kind\": \"RunFinished\"")
  fe_add_cli_test(run_rejects_graph 1 "run|${fe_examples}/basic_graph.json"
                  EXPECT "expected \"flowengine\\.runplan\"")
  fe_add_cli_test(report_graph 0 "report|${fe_examples}/basic_graph.json"
                  EXPECT "execution boundaries: none|potential copies:|queue budget: 96 packets|single-threaded bottlenecks:|non-hot-updatable parameters:|source\\.count \\(Cold, Run\\)")
  fe_add_cli_test(report_json 0 "report|${fe_examples}/basic_plan.json|--format|json"
                  EXPECT "\"nonHotParams\"|\"phases\": \\[\"Main\"\\]")
  fe_add_cli_test(report_errors 1 "report|bad_graph.json" EXPECT "4 errors")
  fe_add_cli_test(report_wrong_kind 2 "report|${fe_examples}/basic_profile.json"
                  EXPECT "takes a graph or run plan document")
  fe_add_cli_test(usage_queue_budget_overflow 2
                  "validate|bad_graph.json|--queue-budget|99999999999999999999999999"
                  EXPECT "--queue-budget must be a number")
  # Every Control API command through the CLI (docs/control-api.md), with expected outcomes.
  fe_add_cli_test(control_script 0 "control|--script|control_script.json"
                  EXPECT "\"command\": \"audit\.list\""
                  REJECT "\"outcome\": \"Internal\"")
  # "expect" may list codes: an outcome that is none of them fails the script.
  fe_add_cli_test(control_expect_mismatch 1 "control|--script|control_expect_mismatch.json"
                  EXPECT "\"command\": \"engine\\.info\"|\"outcome\": \"Ok\"")
  fe_add_cli_test(control_commands 0 "control|commands" EXPECT "deployments\.config")
  fe_add_cli_test(control_unknown 1 "control|no.such" EXPECT "unknown command")
  fe_add_cli_test(usage_control 2 "control" EXPECT "takes one command")
  fe_add_cli_test(types 0 "types" EXPECT "fe\\.ref\\.counter_source|fe\\.ref\\.file_sink")

  if(TARGET fe_plugins AND FE_BUILD_EXAMPLES)
    set(fe_plugin_args "--plugin|$<TARGET_FILE:fe_example_plugin>")
    set(fe_plugin_plan ${PROJECT_SOURCE_DIR}/examples/plugin/checksum_plan.json)
    fe_add_cli_test(plugin_types 0 "types|${fe_plugin_args}"
                    EXPECT "example\\.checksum 1\\.0\\.0  in: in  out: out|fe\\.ref\\.counter_source")
    fe_add_cli_test(plugin_validate 0 "validate|${fe_plugin_plan}|${fe_plugin_args}"
                    EXPECT "valid flowengine\\.runplan")
    fe_add_cli_test(plugin_run 0 "run|${fe_plugin_plan}|${fe_plugin_args}"
                    EXPECT "outcome: Succeeded|output checked: 5 packets|\"example\\.checksum\":|\"example\\.label\":\"demo\"")
    # Without the plugin the node type is unknown.
    fe_add_cli_test(plugin_missing 1 "validate|${fe_plugin_plan}" EXPECT "error graph\\.node-type")
    fe_add_cli_test(plugin_bad_library 2 "types|--plugin|no_such_plugin.so"
                    EXPECT "NotFound: plugin library 'no_such_plugin\\.so' does not exist")
    fe_add_cli_test(capabilities_plugins 0 "capabilities" EXPECT "dynamic plugins: supported")
  elseif(NOT TARGET fe_plugins)
    fe_add_cli_test(capabilities_plugins 0 "capabilities" EXPECT "dynamic plugins: unsupported")
  endif()

  # The same plugin run out of process, with the plugin host found next to the CLI.
  if(TARGET fe_process_plugins AND FE_BUILD_EXAMPLES)
    set(fe_process_args "--process-plugin|$<TARGET_FILE:fe_example_plugin>")
    fe_add_cli_test(process_plugin_types 0 "types|${fe_process_args}"
                    EXPECT "example\\.checksum 1\\.0\\.0  in: in  out: out")
    fe_add_cli_test(process_plugin_run 0 "run|${fe_plugin_plan}|${fe_process_args}"
                    EXPECT "outcome: Succeeded|output checked: 5 packets|\"example\\.checksum\":")
    fe_add_cli_test(process_plugin_bad_host 2
                    "types|${fe_process_args}|--plugin-host|no_such_plugin_host"
                    EXPECT "NotFound: plugin host executable 'no_such_plugin_host' does not exist")
    fe_add_cli_test(process_plugin_host_alone 2 "types|--plugin-host|flowengine-plugin-host"
                    EXPECT "--plugin-host needs --process-plugin")
    fe_add_cli_test(capabilities_process_plugins 0 "capabilities"
                    EXPECT "process plugins: supported")
    set_tests_properties(cli_process_plugin_types cli_process_plugin_run PROPERTIES TIMEOUT 120)
    # flowengine run creates the loader with its engine: the plugin's artifact read reaches
    # the engine, NotFound for a handle of another engine (Unimplemented without the engine).
    if(TARGET fe_test_plugin)
      fe_add_cli_test(process_plugin_artifact_read 0
                      "run|artifact_reader_plan.json|--process-plugin|$<TARGET_FILE:fe_test_plugin>|--plugin-host|$<TARGET_FILE:fe_plugin_host>|--format|json"
                      EXPECT "outcome\": \"Succeeded|not this engine")
      set_tests_properties(cli_process_plugin_artifact_read PROPERTIES TIMEOUT 120)
    endif()
  elseif(NOT TARGET fe_process_plugins)
    fe_add_cli_test(capabilities_process_plugins 0 "capabilities"
                    EXPECT "process plugins: unsupported")
  endif()

  # Remote peers of a profile are connected before anything else; one outside the loopback
  # interface needs trustedNetwork.
  if(TARGET fe_remote)
    fe_add_cli_test(capabilities_remote 0 "capabilities" EXPECT "remote nodes: supported")
    fe_add_cli_test(remote_untrusted 2
                    "validate|${fe_examples}/basic_graph.json|--profile|remote_untrusted_profile.json"
                    EXPECT "remote_untrusted_profile\\.json: PermissionDenied: remote endpoint '192\\.0\\.2\\.1:7000' is not a loopback address")
  else()
    fe_add_cli_test(capabilities_remote 0 "capabilities" EXPECT "remote nodes: unsupported")
    fe_add_cli_test(remote_unsupported 2
                    "validate|${fe_examples}/basic_graph.json|--profile|remote_untrusted_profile.json"
                    EXPECT "this build has no remote node support")
  endif()

  if(TARGET fe_recording)
    set(fe_cli_recording ${CMAKE_CURRENT_BINARY_DIR}/cli_recording)
    # A recorder never overwrites a recording (nor repro create a bundle): each run, repeats
    # included (ctest --repeat), starts from an empty directory.
    # Compressed (fe.lz, format 1.6): everything below reads it without being told the codec.
    fe_add_cli_test(run_record 0
                    "run|${fe_examples}/basic_plan.json|${basic_inputs}|--record|${fe_cli_recording}|--record-level|payload|--record-capacity|67108864|--record-compression|fe.lz"
                    EXPECT "outcome: Succeeded|recording: .*\\(30 packets, [0-9]+ timeline entries, 0 dropped"
                    CLEAN "${fe_cli_recording}")
    set_tests_properties(cli_run_record PROPERTIES FIXTURES_SETUP cli_recording)
    fe_add_cli_test(recording_info 0 "recording|info|${fe_cli_recording}"
                    EXPECT "format: 1\\.6|codec: compression fe\\.lz version 1 \\(id 1\\)|fe\\.policy\\.max_total_bytes = 67108864|membership: basic_graph@[0-9]+ Main epoch 1|segments: 1 \\(1 complete\\)|fe\\.engine\\.version = |basic_graph@[0-9]+: 5 nodes|fe\\.ref\\.counter_source 1\\.0\\.0|plan: basic_plan@|Run FullPayload basic_graph@[0-9]+ Main edge source\\.out->fanout\\.in|index: [0-9]+ chunks|packets_recorded = 30")
    fe_add_cli_test(recording_info_json 0 "recording|info|${fe_cli_recording}|--format|json"
                    EXPECT "\"truncated\": false|\"packets\": 30|\"kind\": \"Run\"|\"name\": \"fe\\.lz\"")
    set_tests_properties(cli_recording_info cli_recording_info_json
                         PROPERTIES FIXTURES_REQUIRED cli_recording)
    # Replay of the recorded run (FullPayload): from the recorded source, compared with the
    # same graph and with a changed one (add -> merge, a file sink that is stubbed).
    set(fe_replay "replay|${fe_cli_recording}")
    fe_add_cli_test(replay_plan 0 "${fe_replay}|${fe_examples}/basic_plan.json|--fast"
                    EXPECT "inject: channel [0-9]+ \\(source\\.out\\) -> fanout\\.in|removed nodes: source|stubbed nodes \\(side effects\\): none|outcome: Completed|replayed: 5 packets, 0 watermarks, 1 pass|output sum: 5 packets, digest [0-9a-f]+")
    fe_add_cli_test(replay_compare_equal 0
                    "${fe_replay}|${fe_examples}/basic_plan.json|--compare|${fe_examples}/basic_graph.json"
                    EXPECT "\\(DeterministicStep, pairing Order\\)|1 +sum +exact +5/5 +- +pass +digest [0-9a-f]+|base +[0-9]+ +[0-9]+ +0 +[0-9]+ +[0-9]+|candidate 1 +[0-9]+ \\([-+][0-9]+\\)|result: outputs equal")
    fe_add_cli_test(replay_compare_differs 1
                    "${fe_replay}|${fe_examples}/basic_plan.json|--compare|replay_changed_graph.json"
                    EXPECT "1 +sum +exact +5/10 +- +differs +digests differ|result: outputs differ")
    # Several candidates; JSON output; comparator selection and its errors.
    fe_add_cli_test(replay_compare_many_json 1
                    "${fe_replay}|${fe_examples}/basic_plan.json|--compare|${fe_examples}/basic_graph.json|--compare|replay_changed_graph.json|--comparator|sum=exact|--pairing|frame|--format|json"
                    JSON "pass=OFF|pairing=StreamFrame|candidates.0.pass=ON|candidates.1.pass=OFF|candidates.0.outputs.0.comparator=exact|candidates.0.outputs.0.comparatorSource=rule|candidates.1.outputs.0.candidate.packets=10|candidates.1.outputs.0.unpairedCandidate=5|base.cost.payloadCopies=0|candidates.1.delta.payloadCopies=0")
    fe_add_cli_test(replay_compare_unknown_layout 1
                    "${fe_replay}|${fe_examples}/basic_plan.json|--compare|${fe_examples}/basic_graph.json|--comparator|sum=float:abs=0.1"
                    EXPECT "InvalidArgument: candidate 1 .*float comparator: output 'sum' \\(data type 'fe\\.ref\\.counter'.*unknown payload layout")
    fe_add_cli_test(usage_replay_comparator 2
                    "${fe_replay}|${fe_examples}/basic_plan.json|--compare|${fe_examples}/basic_graph.json|--comparator|sum=float:abs=-1"
                    EXPECT "--comparator sum: abs must be a finite number >= 0")
    # A comparison never stops an endless loop: refused before anything replays.
    fe_add_cli_test(usage_replay_compare_loop 2
                    "${fe_replay}|${fe_examples}/basic_plan.json|--compare|${fe_examples}/basic_graph.json|--loop|0"
                    EXPECT "--loop 0 .* --compare")
    set_tests_properties(cli_usage_replay_compare_loop PROPERTIES TIMEOUT 30)
    fe_add_cli_test(usage_replay_comparator_alone 2
                    "${fe_replay}|${fe_examples}/basic_plan.json|--comparator|sum=exact"
                    EXPECT "need --compare")
    fe_add_cli_test(replay_inject_json 0
                    "${fe_replay}|replay_changed_graph.json|--speed|50|--inject|pass.out=add.a|--time-mode|virtual|--format|json"
                    EXPECT "\"removedNodes\": \\[\"pass\"\\]|\"stubbedNodes\": \\[\"sink\"\\]|\"targets\": \\[\"add\\.a\"\\]|\"timeMode\": \"VirtualClock\"|\"runState\": \"Completed\"")
    # A minimal repro bundle of the recorded run (FR-DEBUG-007): the join "add" and frame 2,
    # then the bundle in the Node Test Harness (no failure was recorded: success reproduces).
    fe_add_cli_test(repro_create 0
                    "repro|create|${fe_cli_recording}|${fe_examples}/basic_graph.json|--out|${fe_cli_recording}-repro|--frame|2|--node|add"
                    EXPECT "node: add \\(fe\\.ref\\.add\\)|problem packet: 0 \\(sequence 2\\) on port [ab]|inputs: a [0-9]+, b [0-9]+|expected: Ok"
                    CLEAN "${fe_cli_recording}-repro")
    set_tests_properties(cli_repro_create PROPERTIES FIXTURES_REQUIRED cli_recording
                                                     FIXTURES_SETUP cli_repro)
    fe_add_cli_test(repro_run 0 "repro|run|${fe_cli_recording}-repro"
                    EXPECT "node: add \\(fe\\.ref\\.add\\)|outputs: out [1-9]|status: Ok|reproduced: yes")
    fe_add_cli_test(repro_run_json 0 "repro|run|${fe_cli_recording}-repro|--format|json"
                    JSON "node=add|status.code=Ok|expected.code=Ok")
    set_tests_properties(cli_repro_run cli_repro_run_json PROPERTIES FIXTURES_REQUIRED cli_repro)
    fe_add_cli_test(usage_repro_create 2
                    "repro|create|${fe_cli_recording}|${fe_examples}/basic_graph.json|--frame|2"
                    EXPECT "--out <dir>")
    fe_add_cli_test(usage_repro 2 "repro|explain" EXPECT "repro create.run")
    fe_add_cli_test(repro_run_missing 2 "repro|run|no_such_bundle" EXPECT "NotFound: repro bundle")
    set_tests_properties(cli_replay_plan cli_replay_compare_equal cli_replay_compare_differs
                         cli_replay_compare_many_json cli_replay_compare_unknown_layout
                         cli_usage_replay_comparator cli_usage_replay_comparator_alone
                         cli_usage_replay_compare_loop
                         cli_replay_inject_json PROPERTIES FIXTURES_REQUIRED cli_recording)
    fe_add_cli_test(usage_replay_inject 2 "${fe_replay}|replay_changed_graph.json|--inject|99"
                    EXPECT "the recording has no channel 99")
    fe_add_cli_test(usage_replay_speed 2 "${fe_replay}|replay_changed_graph.json|--speed|0"
                    EXPECT "--speed must be a factor")
    fe_add_cli_test(usage_replay_fast_speed 2
                    "${fe_replay}|replay_changed_graph.json|--speed|2|--fast"
                    EXPECT "exclude each other")
    set_tests_properties(cli_usage_replay_inject cli_usage_replay_speed cli_usage_replay_fast_speed
                         PROPERTIES FIXTURES_REQUIRED cli_recording)
    fe_add_cli_test(replay_missing_recording 2 "replay|no_such_recording|replay_changed_graph.json"
                    EXPECT "does not exist")
    fe_add_cli_test(recording_info_missing 2 "recording|info|no_such_recording"
                    EXPECT "does not exist")
    fe_add_cli_test(usage_recording 2 "recording|list" EXPECT "recording info <path>")
    # FR-REC-005: no recording without an explicit capacity.
    fe_add_cli_test(usage_record_capacity 2
                    "run|${fe_examples}/basic_plan.json|--record|${fe_cli_recording}-x"
                    EXPECT "--record-capacity <bytes>")
    fe_add_cli_test(usage_record_compression 2
                    "run|${fe_examples}/basic_plan.json|--record|${fe_cli_recording}-x|--record-capacity|unbounded|--record-compression|zstd"
                    EXPECT "--record-compression must be none or fe\\.lz")
    # A recording of format 1.5 (before codecs and the mandatory capacity) reads unchanged.
    fe_add_cli_test(recording_info_1_5 0
                    "recording|info|${CMAKE_CURRENT_SOURCE_DIR}/fixtures/recording-1.5"
                    EXPECT "format: 1\\.5|fe\\.policy\\.max_total_bytes = 0|index: 2 chunks, 48 entries, 30 packets"
                    REJECT "codec:")
    fe_add_cli_test(usage_record_level 2
                    "run|${fe_examples}/basic_plan.json|--record|${fe_cli_recording}-x|--record-level|full"
                    EXPECT "--record-level must be")
  else()
    fe_add_cli_test(run_record_unavailable 2 "run|${fe_examples}/basic_plan.json|--record|x"
                    EXPECT "without recording")
    fe_add_cli_test(replay_unavailable 2 "replay|x|${fe_examples}/basic_plan.json"
                    EXPECT "without recording")
  endif()
endif()

# Soak and benchmark tools (tools/perf, FE_BUILD_TOOLS): growth detection, the process
# sampler and the report writer; then short end-to-end runs of both tools, labelled "perf"
# so they can be left out (ctest -LE perf). The smokes prove the pipeline end to end (graph,
# checkpoints, config, events, recording, sampling, report); a few seconds prove nothing
# about growth, so their RSS bounds are loose (docs/benchmarking.md).
if(TARGET fe_perf)
  fe_add_test(perf_growth_test fe_perf)
  target_include_directories(perf_growth_test PRIVATE ${PROJECT_SOURCE_DIR}/src)

  set(fe_perf_dir ${CMAKE_CURRENT_BINARY_DIR}/perf)
  file(MAKE_DIRECTORY ${fe_perf_dir})
  set(fe_soak_args
      "--duration|15|--interval|0.5|--warmup|4|--checkpoint-interval|2|--config-interval|1|--trigger-interval|4|--max-rss-growth-mib|512|--rss-floor-mib|256|--report|${fe_perf_dir}/soak_smoke_report|--samples|${fe_perf_dir}/soak_smoke_samples.csv|--label|ctest")
  if(TARGET fe_example_plugin)
    set(fe_soak_args "${fe_soak_args}|--plugin|$<TARGET_FILE:fe_example_plugin>")
  endif()
  add_test(NAME perf_soak_smoke
           COMMAND ${CMAKE_COMMAND} -DCLI=$<TARGET_FILE:fe_soak> "-DARGS=${fe_soak_args}"
                   -DEXPECT_CODE=0 -DWORKDIR=${fe_perf_dir}
                   "-DEXPECT_OUTPUT=checkpoints [1-9][0-9]* \\(0 failed\\)|config commits [1-9][0-9]* \\(0 failed\\)|violations 0|verdict: PASS"
                   -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/run_cli.cmake)
  # Scaled down: 2 sources x 512 KiB x 30 FPS; the gates are the run itself, zero payload
  # copies and the memory budget, never a rate.
  add_test(NAME perf_bench_smoke
           COMMAND ${CMAKE_COMMAND} -DCLI=$<TARGET_FILE:fe_bench>
                   "-DARGS=--channels|2|--payload-kib|512|--duration|2|--latency-duration|1|--overhead-frames|200|--overhead-rounds|1|--jitter-duration|1|--report|${fe_perf_dir}/bench_smoke_report|--label|ctest"
                   -DEXPECT_CODE=0 -DWORKDIR=${fe_perf_dir}
                   "-DEXPECT_OUTPUT=payload copies: 0 \\(0 bytes\\)|latency: single hop|jitter: |verdict: PASS"
                   -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/run_cli.cmake)
  add_test(NAME perf_soak_usage
           COMMAND ${CMAKE_COMMAND} -DCLI=$<TARGET_FILE:fe_soak> "-DARGS=--duration|0"
                   -DEXPECT_CODE=2 "-DEXPECT_OUTPUT=--duration must be a number"
                   -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/run_cli.cmake)
  set_tests_properties(perf_soak_smoke perf_bench_smoke PROPERTIES LABELS perf TIMEOUT 180
                       RUN_SERIAL TRUE)
endif()

# Release engineering scripts (tools/ci, E9): the plugin C ABI layout against its committed
# baseline (NFR-MAINT-003) and the supply-chain manifest generator (FR-DEP-003).
if(Python3_Interpreter_FOUND)
  add_test(NAME abi_layout_check
           COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/ci/check_abi_layout.py
                   --cxx ${CMAKE_CXX_COMPILER})
  add_test(NAME supply_chain_manifest
           COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/ci/supply_chain_manifest.py
                   --source-dir ${PROJECT_SOURCE_DIR} --build-dir ${PROJECT_BINARY_DIR}
                   --output ${CMAKE_CURRENT_BINARY_DIR}/flowengine-manifest.json)
endif()

# CI runs ctest in parallel (CTEST_PARALLEL_LEVEL). The stress tests load every core on
# purpose, so they run alone instead of competing with other tests for the CPU.
foreach(fe_stress_test refcount_stress_test async_stress_test input_group_stress_test
                       stream_stress_test config_stress_test finalize_stress_test
                       cpu_placement_stress_test plugin_stress_test recording_stress_test
                       replay_stress_test)
  if(TEST ${fe_stress_test})
    set_tests_properties(${fe_stress_test} PROPERTIES RUN_SERIAL TRUE)
  endif()
endforeach()

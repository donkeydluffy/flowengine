# Test plugins: shared libraries loaded by the plugin tests. They link nothing from
# FlowEngine (only the C ABI header and the header-only C++ helper), like third-party
# plugins built with another toolchain would.

# fe_add_test_plugin(<name> <source> [definitions...])
function(fe_add_test_plugin name source)
  add_library(${name} MODULE ${source})
  target_include_directories(${name} PRIVATE ${PROJECT_SOURCE_DIR}/include)
  target_compile_definitions(${name} PRIVATE ${ARGN})
  set_target_properties(${name} PROPERTIES
    PREFIX ""
    C_VISIBILITY_PRESET hidden
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON)
  if(source MATCHES "\\.c$")
    # The ABI header must compile as strict C99.
    set_target_properties(${name} PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED ON
                                             C_EXTENSIONS OFF)
    if(MSVC)
      target_compile_options(${name} PRIVATE /W4)
    else()
      target_compile_options(${name} PRIVATE -Wall -Wextra -Wpedantic)
    endif()
  else()
    target_compile_features(${name} PRIVATE cxx_std_17)
    fe_set_warnings(${name})
  endif()
endfunction()

fe_add_test_plugin(fe_test_plugin test_plugin.cpp)
fe_add_test_plugin(fe_test_c_plugin c_plugin.c)

# Code signature variants of the test plugin on macOS (tests/plugin_signature_test.cpp): one
# with its signature removed, one ad-hoc signed by codesign (the linker already signs every
# arm64 binary ad-hoc). A Developer ID signature needs a certificate the build does not have.
if(APPLE AND NOT IOS AND NOT CMAKE_SYSTEM_NAME MATCHES "^(iOS|tvOS|watchOS|visionOS)$")
  find_program(FE_CODESIGN codesign)
  if(FE_CODESIGN)
    set(fe_plugin_dir $<TARGET_FILE_DIR:fe_test_plugin>)
    add_custom_command(TARGET fe_test_plugin POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:fe_test_plugin>
              ${fe_plugin_dir}/fe_test_plugin_unsigned.so
      COMMAND ${FE_CODESIGN} --remove-signature ${fe_plugin_dir}/fe_test_plugin_unsigned.so
      COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:fe_test_plugin>
              ${fe_plugin_dir}/fe_test_plugin_adhoc.so
      COMMAND ${FE_CODESIGN} --force --sign - ${fe_plugin_dir}/fe_test_plugin_adhoc.so
      VERBATIM)
  endif()
endif()

# Incompatible or malformed variants (tests/plugins/bad_plugin.cpp).
fe_add_test_plugin(fe_bad_abi bad_plugin.cpp FE_BAD_VARIANT="abi" FE_BAD_ABI_VERSION=99)
fe_add_test_plugin(fe_bad_old_abi bad_plugin.cpp FE_BAD_VARIANT="old_abi" FE_BAD_ABI_VERSION=0)
fe_add_test_plugin(fe_bad_os bad_plugin.cpp FE_BAD_VARIANT="os" FE_BAD_OS=99)
fe_add_test_plugin(fe_bad_arch bad_plugin.cpp FE_BAD_VARIANT="arch" FE_BAD_ARCH=99)
fe_add_test_plugin(fe_bad_pointer bad_plugin.cpp FE_BAD_VARIANT="pointer" FE_BAD_POINTER_SIZE=2)
fe_add_test_plugin(fe_bad_build bad_plugin.cpp FE_BAD_VARIANT="build" FE_BAD_BUILD_MODE_FLIP)
fe_add_test_plugin(fe_bad_host_api bad_plugin.cpp FE_BAD_VARIANT="host_api" FE_BAD_HOST_API_GROWTH=64)
fe_add_test_plugin(fe_bad_extension bad_plugin.cpp FE_BAD_VARIANT="extension"
                   FE_BAD_REQUIRED_EXTENSION)
fe_add_test_plugin(fe_bad_init bad_plugin.cpp FE_BAD_VARIANT="init" FE_BAD_INIT)
fe_add_test_plugin(fe_bad_stateful bad_plugin.cpp FE_BAD_VARIANT="stateful" FE_BAD_STATEFUL)
fe_add_test_plugin(fe_bad_async bad_plugin.cpp FE_BAD_VARIANT="async" FE_BAD_ASYNC)
fe_add_test_plugin(fe_bad_no_entry bad_plugin.cpp FE_BAD_VARIANT="no_entry" FE_BAD_NO_ENTRY)
fe_add_test_plugin(fe_bad_null_validator bad_plugin.cpp FE_BAD_VARIANT="null_validator"
                   FE_BAD_NULL_VALIDATOR)
fe_add_test_plugin(fe_bad_gpu_port bad_plugin.cpp FE_BAD_VARIANT="gpu_port" FE_BAD_GPU_PORT)

set(FE_TEST_PLUGINS fe_test_plugin fe_test_c_plugin fe_bad_abi fe_bad_old_abi fe_bad_os
    fe_bad_arch fe_bad_pointer fe_bad_build fe_bad_host_api fe_bad_extension fe_bad_init
    fe_bad_stateful fe_bad_async fe_bad_no_entry fe_bad_null_validator fe_bad_gpu_port PARENT_SCOPE)

# A fake plugin host that breaks the protocol on purpose (process plugin tests). It links the
# protocol code of fe_process_plugins; FE_BAD_HOST mode is chosen by its first argument.
if(TARGET fe_process_plugins)
  add_executable(fe_bad_host bad_host.cpp)
  target_link_libraries(fe_bad_host PRIVATE fe_process_plugins)
  target_include_directories(fe_bad_host PRIVATE ${PROJECT_SOURCE_DIR}/src)
  fe_set_warnings(fe_bad_host)
endif()

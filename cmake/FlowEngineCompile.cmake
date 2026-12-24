# Shared compile settings for FlowEngine targets.

function(fe_set_warnings target)
  if(MSVC)
    # C4324 (structure padded due to alignment specifier): alignas(64) members that keep
    # counters on separate cache lines pad their class, and every class holding one, on
    # purpose.
    target_compile_options(${target} PRIVATE /W4 /permissive- /wd4324)
    # The portable C/C++ library calls (fopen, getenv, ...) are used on purpose; MSVC's
    # *_s replacements are not portable.
    target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS)
  else()
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
  endif()
endfunction()

function(fe_disable_exceptions target)
  if(MSVC)
    target_compile_options(${target} PRIVATE /EHs-c-)
    target_compile_definitions(${target} PRIVATE _HAS_EXCEPTIONS=0)
  else()
    target_compile_options(${target} PRIVATE -fno-exceptions)
  endif()
endfunction()

# Applies the sanitizer globally so the library and its tests are instrumented alike.
macro(fe_apply_sanitizer sanitizer)
  if(NOT "${sanitizer}" STREQUAL "")
    if(NOT "${sanitizer}" MATCHES "^(address|undefined|thread)$")
      message(FATAL_ERROR "FE_SANITIZE must be one of: address, undefined, thread")
    endif()
    if(MSVC)
      if(NOT "${sanitizer}" STREQUAL "address")
        message(FATAL_ERROR "MSVC supports only FE_SANITIZE=address")
      endif()
      add_compile_options(/fsanitize=address)
    else()
      add_compile_options(-fsanitize=${sanitizer} -fno-omit-frame-pointer -g)
      if("${sanitizer}" STREQUAL "undefined")
        add_compile_options(-fno-sanitize-recover=undefined)
      endif()
      add_link_options(-fsanitize=${sanitizer})
    endif()
    message(STATUS "FlowEngine: sanitizer '${sanitizer}' enabled")
  endif()
endmacro()

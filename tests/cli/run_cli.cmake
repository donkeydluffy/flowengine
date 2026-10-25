# Runs the flowengine CLI for a ctest case and checks its exit code and output.
#   -DCLI=<binary> -DARGS=<arg|arg|...> -DEXPECT_CODE=<n> [-DWORKDIR=<dir>]
#   [-DEXPECT_OUTPUT=<regex|regex|...>] [-DREJECT_OUTPUT=<regex|...>]
#   [-DEXPECT_JSON=<member.member.index=value|...>]: standard output parses as JSON and each
#   member (dot-separated object keys and array indices) has the value given.
#   [-DCLEAN=<path|path|...>]: removed before the run (outputs of a previous run).
#   [-DSHA256_FILE=<file>]: "@SHA256@" in ARGS becomes the file's SHA-256.
# Arguments and regexes are '|'-separated (CMake lists cannot cross the command line).
string(REPLACE "|" ";" args "${ARGS}")
if(DEFINED SHA256_FILE)
  file(SHA256 "${SHA256_FILE}" digest)
  string(REPLACE "@SHA256@" "${digest}" args "${args}")
endif()
if(DEFINED CLEAN)
  string(REPLACE "|" ";" clean "${CLEAN}")
  file(REMOVE_RECURSE ${clean})
endif()
if(NOT DEFINED WORKDIR)
  set(WORKDIR ".")
endif()
execute_process(
  COMMAND "${CLI}" ${args}
  WORKING_DIRECTORY "${WORKDIR}"
  RESULT_VARIABLE code
  OUTPUT_VARIABLE out
  ERROR_VARIABLE err)
message("${out}${err}")
if(NOT "${code}" STREQUAL "${EXPECT_CODE}")
  message(FATAL_ERROR "exit code ${code}, expected ${EXPECT_CODE}")
endif()
if(DEFINED EXPECT_OUTPUT)
  string(REPLACE "|" ";" expected "${EXPECT_OUTPUT}")
  foreach(regex IN LISTS expected)
    if(NOT "${out}${err}" MATCHES "${regex}")
      message(FATAL_ERROR "output does not match '${regex}'")
    endif()
  endforeach()
endif()
if(DEFINED REJECT_OUTPUT)
  string(REPLACE "|" ";" rejected "${REJECT_OUTPUT}")
  foreach(regex IN LISTS rejected)
    if("${out}${err}" MATCHES "${regex}")
      message(FATAL_ERROR "output unexpectedly matches '${regex}'")
    endif()
  endforeach()
endif()
if(DEFINED EXPECT_JSON)
  string(JSON type ERROR_VARIABLE json_error TYPE "${out}")
  if(json_error)
    message(FATAL_ERROR "standard output is not JSON: ${json_error}")
  endif()
  string(REPLACE "|" ";" checks "${EXPECT_JSON}")
  foreach(check IN LISTS checks)
    string(FIND "${check}" "=" at REVERSE)
    string(SUBSTRING "${check}" 0 ${at} path)
    math(EXPR value_at "${at} + 1")
    string(SUBSTRING "${check}" ${value_at} -1 expected)
    string(REPLACE "." ";" members "${path}")
    string(JSON actual ERROR_VARIABLE json_error GET "${out}" ${members})
    if(json_error OR NOT "${actual}" STREQUAL "${expected}")
      message(FATAL_ERROR "JSON ${path} is '${actual}' (${json_error}), expected '${expected}'")
    endif()
  endforeach()
endif()

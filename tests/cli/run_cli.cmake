# Runs the flowengine CLI for a ctest case and checks its exit code and output.
#   -DCLI=<binary> -DARGS=<arg|arg|...> -DEXPECT_CODE=<n> [-DWORKDIR=<dir>]
#   [-DEXPECT_OUTPUT=<regex|regex|...>] [-DREJECT_OUTPUT=<regex|...>]
# Arguments and regexes are '|'-separated (CMake lists cannot cross the command line).
string(REPLACE "|" ";" args "${ARGS}")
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

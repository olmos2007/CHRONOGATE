# End-to-end host case. A case passes only if ALL of these hold (never on output text alone):
#   - no sanitizer diagnostic on stderr;
#   - EXPECT=success: exit code 0, and cg_runcheck (if given) accepts the run directory;
#   - EXPECT=failure: exit code != 0, stderr matches EXPECT_STDERR (if given),
#                     and cg_runcheck (if given and the directory exists) rejects the run.
#
# Variables: SIM, ARGS (;-list), OUT, EXPECT, [CHECK], [CHECK_ARGS], [EXPECT_STDERR], [PREP]
#   PREP=devfull : pre-create OUT with events.csv -> /dev/full (real ENOSPC on write/flush)
cmake_minimum_required(VERSION 3.16)

foreach(v SIM OUT EXPECT)
  if(NOT DEFINED ${v})
    message(FATAL_ERROR "run_case.cmake: ${v} is not set")
  endif()
endforeach()

string(REPLACE "|" ";" ARGS "${ARGS}")
string(REPLACE "|" ";" CHECK_ARGS "${CHECK_ARGS}")
file(REMOVE_RECURSE "${OUT}")
if(PREP STREQUAL "devfull")
  file(MAKE_DIRECTORY "${OUT}")
  file(CREATE_LINK /dev/full "${OUT}/events.csv" SYMBOLIC)
endif()

execute_process(COMMAND ${SIM} ${ARGS}
                RESULT_VARIABLE rc
                OUTPUT_VARIABLE out
                ERROR_VARIABLE err)
message("---- stdout ----\n${out}---- stderr ----\n${err}---- exit: ${rc}")

if(err MATCHES "runtime error|AddressSanitizer|LeakSanitizer|UndefinedBehaviorSanitizer")
  message(FATAL_ERROR "sanitizer diagnostic present")
endif()

if(EXPECT STREQUAL "success")
  if(NOT "${rc}" STREQUAL "0")
    message(FATAL_ERROR "expected exit 0, got ${rc}")
  endif()
  if(DEFINED CHECK)
    execute_process(COMMAND ${CHECK} ${OUT} ${CHECK_ARGS} RESULT_VARIABLE crc OUTPUT_VARIABLE cout ERROR_VARIABLE cerr)
    message("---- runcheck ----\n${cout}${cerr}---- runcheck exit: ${crc}")
    if(NOT "${crc}" STREQUAL "0")
      message(FATAL_ERROR "cg_runcheck rejected the run")
    endif()
  endif()
elseif(EXPECT STREQUAL "failure")
  if("${rc}" STREQUAL "0")
    message(FATAL_ERROR "expected a non-zero exit code, got 0")
  endif()
  if(DEFINED EXPECT_STDERR AND NOT err MATCHES "${EXPECT_STDERR}")
    message(FATAL_ERROR "stderr does not match '${EXPECT_STDERR}'")
  endif()
  if(DEFINED CHECK AND EXISTS "${OUT}")
    execute_process(COMMAND ${CHECK} ${OUT} ${CHECK_ARGS} RESULT_VARIABLE crc OUTPUT_VARIABLE cout ERROR_VARIABLE cerr)
    message("---- runcheck ----\n${cout}${cerr}---- runcheck exit: ${crc}")
    if("${crc}" STREQUAL "0")
      message(FATAL_ERROR "cg_runcheck accepted a failed run")
    endif()
  endif()
else()
  message(FATAL_ERROR "EXPECT must be success or failure")
endif()

# ==============================================================
# Copyright (C) Intel Corporation
#
# SPDX-License-Identifier: MIT
# ==============================================================
#
# Runs a sample once and checks its exit code and output together:
#   cmake -DSAMPLE=<path> -DSAMPLE_ARGS=<list> -DEXPECT_RC=<code> [-DSAMPLE_ENV=<VAR=value list>]
#         [-DREQUIRE=<regex list>] [-DREJECT=<regex list>] [-DSKIP=<regex>]
#         -P run_sample_check.cmake
# A SKIP match prints "[run_sample_check] skip"; pair it with SKIP_REGULAR_EXPRESSION.

foreach(var SAMPLE EXPECT_RC)
  if(NOT DEFINED ${var})
    message(FATAL_ERROR "run_sample_check: ${var} is required")
  endif()
endforeach()

# SAMPLE_ENV reaches only the sample, so LD_PRELOAD does not apply to cmake itself.
execute_process(
  COMMAND ${CMAKE_COMMAND} -E env ${SAMPLE_ENV} "${SAMPLE}" ${SAMPLE_ARGS}
  RESULT_VARIABLE rc
  OUTPUT_VARIABLE out
  ERROR_VARIABLE err
  # Sanitizer builds run the samples slowly; stay under the 300 s ctest default to report here.
  TIMEOUT 270)
set(all "${out}\n${err}")

if(NOT "${SKIP}" STREQUAL "" AND all MATCHES "${SKIP}")
  message("[run_sample_check] skip: output matched '${SKIP}'")
  return()
endif()

set(problems "")
if(NOT rc STREQUAL EXPECT_RC)
  string(APPEND problems "\n  exit code ${rc}, expected ${EXPECT_RC}")
endif()
foreach(re IN LISTS REQUIRE)
  if(NOT all MATCHES "${re}")
    string(APPEND problems "\n  missing: ${re}")
  endif()
endforeach()
foreach(re IN LISTS REJECT)
  if(all MATCHES "${re}")
    string(APPEND problems "\n  unexpected: ${re}")
  endif()
endforeach()

if(problems)
  message("---- stdout ----\n${out}\n---- stderr ----\n${err}")
  message(FATAL_ERROR "run_sample_check: ${problems}")
endif()

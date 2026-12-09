# ==============================================================
# Copyright (C) Intel Corporation
#
# SPDX-License-Identifier: MIT
# ==============================================================
#
# Registers a test that runs a sample once through run_sample_check.cmake:
#   pti_add_sample_check(<name> SAMPLE <target> EXPECT_RC <code> [ARGS <arg>...]
#                        [ENV <VAR=value>...] [REQUIRE <regex>...] [REJECT <regex>...]
#                        [SKIP <regex>] [LABELS <label>...] [PROPERTIES <prop> <value>...])
# ENV reaches only the sample. A SKIP match reports the test as skipped.

set(PTI_RUN_SAMPLE_CHECK_SCRIPT "${CMAKE_CURRENT_LIST_DIR}/run_sample_check.cmake")

function(pti_add_sample_check name)
  cmake_parse_arguments(PARSE_ARGV 1 arg "" "SAMPLE;EXPECT_RC;SKIP"
                        "ARGS;ENV;REQUIRE;REJECT;LABELS;PROPERTIES")
  add_test(NAME ${name}
    COMMAND ${CMAKE_COMMAND}
      "-DSAMPLE=$<TARGET_FILE:${arg_SAMPLE}>"
      "-DSAMPLE_ARGS=${arg_ARGS}"
      "-DSAMPLE_ENV=${arg_ENV}"
      "-DEXPECT_RC=${arg_EXPECT_RC}"
      "-DREQUIRE=${arg_REQUIRE}"
      "-DREJECT=${arg_REJECT}"
      "-DSKIP=${arg_SKIP}"
      -P "${PTI_RUN_SAMPLE_CHECK_SCRIPT}")
  set_tests_properties(${name} PROPERTIES LABELS "${arg_LABELS}" ${arg_PROPERTIES})
  if(arg_SKIP)
    set_tests_properties(${name} PROPERTIES
      SKIP_REGULAR_EXPRESSION "\\[run_sample_check\\] skip")
  endif()
endfunction()

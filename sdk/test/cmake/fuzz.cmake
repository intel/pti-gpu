# ==============================================================
# Copyright (C) Intel Corporation
#
# SPDX-License-Identifier: MIT
# =============================================================
set(PTI_FUZZ_MAX_TOTAL_TIME 60
    CACHE STRING "Seconds each fuzz test runs libFuzzer for")

function(add_fuzz_test TEST_TARGET)
  if (TEST fuzz-${TEST_TARGET})
    return()
  endif()

  set(seed_corpus_dir "${CMAKE_CURRENT_SOURCE_DIR}/corpus/${TEST_TARGET}")
  set(corpus_dir "${CMAKE_CURRENT_BINARY_DIR}/corpus/${TEST_TARGET}")
  set(artifact_dir "${CMAKE_CURRENT_BINARY_DIR}/artifacts/${TEST_TARGET}")
  set(test_target "fuzz-${TEST_TARGET}")

  set(fuzz_env NEOReadDebugKeys=1 DisableDeepBind=1)

  file(MAKE_DIRECTORY "${corpus_dir}" "${artifact_dir}")

  if(PTI_SANITIZER)
    # Optional target to merge the corpus and minimize it.
    set(run_args -max_total_time=${PTI_FUZZ_MAX_TOTAL_TIME} "${corpus_dir}")
    set(merge_dir "${CMAKE_CURRENT_BINARY_DIR}/corpus/${TEST_TARGET}_merge")
    add_custom_target(${TEST_TARGET}_minimize_corpus
      COMMAND ${CMAKE_COMMAND} -E remove_directory "${merge_dir}"
      COMMAND ${CMAKE_COMMAND} -E make_directory "${merge_dir}"
      COMMAND ${CMAKE_COMMAND} -E env ${fuzz_env} ASAN_OPTIONS=detect_leaks=0
              $<TARGET_FILE:${TEST_TARGET}>
              -set_cover_merge=1
              -artifact_prefix=${artifact_dir}/
              "${merge_dir}" "${seed_corpus_dir}" "${corpus_dir}"
      COMMAND ${CMAKE_COMMAND} -E remove_directory "${seed_corpus_dir}"
      COMMAND ${CMAKE_COMMAND} -E copy_directory "${merge_dir}"
              "${seed_corpus_dir}"
      DEPENDS ${TEST_TARGET} pti
      USES_TERMINAL
      VERBATIM)
  else()
    set(run_args -runs=0)
  endif()

  add_test(NAME ${test_target}
    COMMAND ${TEST_TARGET}
            -timeout=25
            -print_final_stats=1
            -artifact_prefix=${artifact_dir}/
            ${run_args}
            "${seed_corpus_dir}")

  math(EXPR PTI_FUZZ_CTEST_TIMEOUT "${PTI_FUZZ_MAX_TOTAL_TIME} + 60")
  set_tests_properties(${test_target} PROPERTIES
    LABELS "fuzz"
    SKIP_RETURN_CODE 77
    TIMEOUT ${PTI_FUZZ_CTEST_TIMEOUT}
    ENVIRONMENT "${fuzz_env}")
endfunction()

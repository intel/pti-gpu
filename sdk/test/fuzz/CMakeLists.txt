#==============================================================
# Copyright (C) Intel Corporation
#
# SPDX-License-Identifier: MIT
# =============================================================
include(fuzz)

add_executable(pti_view_fuzzer test_pti_view.cc)
target_include_directories(pti_view_fuzzer PRIVATE "${PROJECT_SOURCE_DIR}/test")
target_link_libraries(pti_view_fuzzer PUBLIC Pti::pti_view
                                             LevelZero::level-zero)
target_link_options(pti_view_fuzzer PUBLIC -fsanitize=fuzzer)

add_fuzz_test(pti_view_fuzzer)

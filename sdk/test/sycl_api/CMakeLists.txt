# ==============================================================
# Copyright (C) Intel Corporation
#
# SPDX-License-Identifier: MIT
# =============================================================

# Tests for SYCL host operations (PTI_VIEW_SYCL_API work).

if(NOT TARGET LevelZero::level-zero)
  message(STATUS "Level Zero needed to build the sycl_api tests.")
  return()
endif()

# The records test needs a SYCL compiler; the public API test does not.
if(HAVE_SYCL)
  add_executable(sycl_api_records_test sycl_api_records_test.cc)

  target_compile_options(sycl_api_records_test PRIVATE -fsycl)
  target_link_options(sycl_api_records_test PRIVATE -fsycl)

  target_include_directories(
    sycl_api_records_test
    PRIVATE "${PROJECT_SOURCE_DIR}/include" "${PROJECT_BINARY_DIR}/include"
            "${PROJECT_SOURCE_DIR}/test")

  target_link_libraries(sycl_api_records_test PRIVATE Pti::pti_view GTest::gtest_main
                                                      LevelZero::level-zero)

  gtest_discover_tests(
    sycl_api_records_test
    DISCOVERY_TIMEOUT 60
    PROPERTIES LABELS "functional;sycl" TIMEOUT 120)
else()
  message(STATUS "Skipping sycl_api_records_test: SYCL not available")
endif()

add_executable(sycl_api_view_test sycl_api_view_test.cc)

target_include_directories(
  sycl_api_view_test
  PRIVATE "${PROJECT_SOURCE_DIR}/include" "${PROJECT_BINARY_DIR}/include"
          "${PROJECT_SOURCE_DIR}/test" "${PROJECT_SOURCE_DIR}/src")

target_link_libraries(sycl_api_view_test PRIVATE Pti::pti_view GTest::gtest_main)

gtest_discover_tests(
  sycl_api_view_test
  DISCOVERY_TIMEOUT 60
  PROPERTIES LABELS "functional;sycl")

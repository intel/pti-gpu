if(NOT TARGET LevelZero::level-zero)
  message(STATUS "Level Zero needed to build the api_report_depth tests.")
  return()
endif()

if(HAVE_SYCL)
  add_executable(api_report_depth_test api_report_depth_test.cc)
  target_compile_options(api_report_depth_test PRIVATE -fsycl)
  target_link_options(api_report_depth_test PRIVATE -fsycl)
  target_include_directories(
    api_report_depth_test
    PRIVATE "${PROJECT_SOURCE_DIR}/include" "${PROJECT_BINARY_DIR}/include"
            "${PROJECT_SOURCE_DIR}/test")
  target_link_libraries(api_report_depth_test PRIVATE Pti::pti_view GTest::gtest_main
                                                      LevelZero::level-zero)
  # NO_PRETTY_VALUES: the ctest names use the case names (for example NoRuntimeApi_Depth1)
  gtest_discover_tests(
    api_report_depth_test
    NO_PRETTY_VALUES
    DISCOVERY_TIMEOUT 60
    PROPERTIES LABELS "functional;sycl" TIMEOUT 120)
else()
  message(STATUS "Skipping api_report_depth_test: SYCL not available")
endif()

add_executable(api_frame_logic_test api_frame_logic_test.cc)
target_include_directories(
  api_frame_logic_test
  PRIVATE "${PROJECT_BINARY_DIR}" "${PROJECT_SOURCE_DIR}/include" "${PROJECT_BINARY_DIR}/include"
          "${PROJECT_SOURCE_DIR}/src" "${PROJECT_SOURCE_DIR}/src/utils")
target_link_libraries(api_frame_logic_test PRIVATE GTest::gtest_main LevelZero::level-zero
                                                   spdlog::spdlog)
gtest_discover_tests(
  api_frame_logic_test
  DISCOVERY_TIMEOUT 60
  PROPERTIES LABELS "functional")

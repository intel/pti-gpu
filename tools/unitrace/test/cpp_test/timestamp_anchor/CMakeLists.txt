project(timestamp_anchor_test CXX)

# Unit test of the device timestamp extrapolation in utils_ze_timestamp.h; needs no GPU.
set(UNITRACE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../..")
add_executable(timestamp_anchor_test timestamp_anchor_test.cpp)
target_compile_features(timestamp_anchor_test PRIVATE cxx_std_17)
target_include_directories(timestamp_anchor_test PRIVATE
  "${UNITRACE_ROOT}" "${UNITRACE_ROOT}/src" "${UNITRACE_ROOT}/src/utils")
if(WIN32)
  UnitraceGetLevelZeroHeaders(timestamp_anchor_test ${LEVEL_ZERO_COMMIT_ID})
  # windows.h defines min/max macros that break std::min; the root project does the same.
  target_compile_definitions(timestamp_anchor_test PRIVATE NOMINMAX)
else()
  target_link_libraries(timestamp_anchor_test PRIVATE ${CMAKE_DL_LIBS})
endif()

install(TARGETS timestamp_anchor_test RUNTIME DESTINATION bin/timestamp_anchor COMPONENT timestamp_anchor_test)

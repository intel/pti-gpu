project(source_capture_test CXX)

# Unit test of SourceCapture (--capture-source); needs no GPU.
set(UNITRACE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../..")
# logger_factory.cc is compiled through a one-line source in the build tree. The
# object file of a source outside this directory gets a longer path, which
# exceeds MAX_PATH (260) on Windows when the repository path is long.
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/logger_factory.cc"
     CONTENT "#include \"${UNITRACE_ROOT}/src/utils/logger_factory.cc\"\n" @ONLY)
add_executable(source_capture_test source_capture_test.cpp "${CMAKE_CURRENT_BINARY_DIR}/logger_factory.cc")
target_compile_features(source_capture_test PRIVATE cxx_std_17)
target_include_directories(source_capture_test PRIVATE
  "${UNITRACE_ROOT}" "${UNITRACE_ROOT}/src" "${UNITRACE_ROOT}/src/utils")
if(NOT WIN32)
  find_package(Threads REQUIRED)
  target_link_libraries(source_capture_test PRIVATE Threads::Threads)
endif()
if(WIN32)
  # windows.h defines min/max macros that break std::min; the root project does the same.
  target_compile_definitions(source_capture_test PRIVATE NOMINMAX)
endif()

install(TARGETS source_capture_test RUNTIME DESTINATION bin/source_capture COMPONENT source_capture_test)

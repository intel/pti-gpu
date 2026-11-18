project(sanitize_path_test CXX)

# Unit test of LoggerFactory::SanitizePathComponent; needs no GPU.
set(UNITRACE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../..")
# logger_factory.cc is compiled through a one-line source in the build tree. The
# object file of a source outside this directory gets a longer path, which
# exceeds MAX_PATH (260) on Windows when the repository path is long.
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/logger_factory.cc"
     CONTENT "#include \"${UNITRACE_ROOT}/src/utils/logger_factory.cc\"\n" @ONLY)
add_executable(sanitize_path_test sanitize_path_test.cpp "${CMAKE_CURRENT_BINARY_DIR}/logger_factory.cc")
target_compile_features(sanitize_path_test PRIVATE cxx_std_17)
target_include_directories(sanitize_path_test PRIVATE
  "${UNITRACE_ROOT}" "${UNITRACE_ROOT}/src" "${UNITRACE_ROOT}/src/utils")
if(NOT WIN32)
  find_package(Threads REQUIRED)
  target_link_libraries(sanitize_path_test PRIVATE Threads::Threads)
endif()

install(TARGETS sanitize_path_test RUNTIME DESTINATION bin/sanitize_path COMPONENT sanitize_path_test)

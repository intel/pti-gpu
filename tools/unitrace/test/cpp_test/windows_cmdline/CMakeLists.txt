project(windows_cmdline_test CXX)

# Unit test of the Windows command-line quoting in utils/utils.h (no GPU).
add_executable(windows_cmdline_test windows_cmdline_test.cc)
target_compile_features(windows_cmdline_test PRIVATE cxx_std_17)
# Repo root, for #include "utils/utils.h".
target_include_directories(windows_cmdline_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../..")

install(TARGETS windows_cmdline_test RUNTIME DESTINATION bin/windows_cmdline COMPONENT windows_cmdline_test)

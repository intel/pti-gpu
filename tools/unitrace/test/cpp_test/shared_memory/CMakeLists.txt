project(shared_memory_test CXX)

# Unit test of the session control shared memory; Linux only, needs no GPU.
add_executable(shared_memory_test shared_memory_test.cpp)
target_compile_features(shared_memory_test PRIVATE cxx_std_17)
target_include_directories(shared_memory_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../../src/utils")

install(TARGETS shared_memory_test RUNTIME DESTINATION bin/shared_memory COMPONENT shared_memory_test)

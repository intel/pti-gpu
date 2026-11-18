project(shared_memory_test CXX)

# Unit test of the session control shared memory; Linux only, needs no GPU.
add_executable(shared_memory_test shared_memory_test.cpp)
target_compile_features(shared_memory_test PRIVATE cxx_std_17)
target_include_directories(shared_memory_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../../src/utils")
# shm_open/shm_unlink are in librt before glibc 2.34 (e.g. manylinux 2.28).
target_link_libraries(shared_memory_test PRIVATE rt)

install(TARGETS shared_memory_test RUNTIME DESTINATION bin/shared_memory COMPONENT shared_memory_test)

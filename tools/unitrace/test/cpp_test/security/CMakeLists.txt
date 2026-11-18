cmake_minimum_required(VERSION 3.22)
project(security_probe LANGUAGES CXX)

add_executable(security_probe security_probe.cpp)
target_compile_features(security_probe PRIVATE cxx_std_17)
target_include_directories(security_probe PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../..")
install(TARGETS security_probe RUNTIME DESTINATION bin/security COMPONENT security_probe)

if(WIN32)
  target_link_libraries(security_probe PRIVATE advapi32)
  add_library(security_decoy SHARED security_decoy.cpp)
  install(TARGETS security_decoy RUNTIME DESTINATION bin/security COMPONENT security_probe)
endif()

project(event_thread CXX)

add_executable(event_thread event_thread.cpp)
target_compile_features(event_thread PRIVATE cxx_std_17)

if(WIN32)
  UnitraceFindL0Library(event_thread)
  UnitraceGetLevelZeroHeaders(event_thread ${LEVEL_ZERO_COMMIT_ID})
else()
  find_package(Threads REQUIRED)
  target_link_libraries(event_thread PRIVATE ze_loader Threads::Threads)
endif()

install(TARGETS event_thread RUNTIME DESTINATION bin/event_thread COMPONENT event_thread)

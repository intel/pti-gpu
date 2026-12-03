#==============================================================
# Copyright (C) Intel Corporation
#
# SPDX-License-Identifier: MIT
# =============================================================
cmake_minimum_required(VERSION 3.16)
project(PTI_Samples_ITT_CCL CXX)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE "Release")
endif()

if (NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  message(WARNING "${PROJECT_NAME} is only supported in Linux")
  return()
endif()

if(EXISTS "/etc/os-release")
  file(STRINGS "/etc/os-release" os_release)
  foreach(_line ${os_release})
    if(_line MATCHES "^ID=")
      string(REGEX REPLACE "^ID=\"?([^\"]*)\"?" "\\1" os_id "${_line}")
    endif()
  endforeach()
endif()

include(CheckCXXCompilerFlag)
check_cxx_compiler_flag("-fsycl" has_sycl)

if (NOT has_sycl)
  message(WARNING "${PROJECT_NAME} requires a sycl compatible compiler")
  return()
endif()

find_package(MPI)

# Keep this value in sync with the CTest default in test/itt/CMakeLists.txt.
if (NOT DEFINED PTI_CCL_TEST_SKIP_RETURN_CODE)
  set(PTI_CCL_TEST_SKIP_RETURN_CODE 77)
endif()

if (NOT MPI_FOUND)
  message(WARNING "${PROJECT_NAME} requires MPI to be installed.")
  return()
endif()

if (NOT TARGET Pti::pti_view)
  find_package(Pti)
endif()

option(PTI_BUILD_SYCL_ALLREDUCE_SPLIT_TEST "Build sycl_allreduce_split_test sample" ON)

if (PTI_BUILD_SYCL_ALLREDUCE_SPLIT_TEST)
  # Discover the C API first: older oneCCL2 configs check for the oneCCL target.
  find_package(oneCCL2 2022.3 QUIET HINTS "$ENV{CCL_ROOT}")
  if (oneCCL2_FOUND AND TARGET oneCCL2)
    find_package(Threads REQUIRED)
    include(CheckCXXSourceCompiles)
    include(CMakePushCheckState)
    cmake_push_check_state(RESET)
    set(CMAKE_REQUIRED_FLAGS "-fsycl")
    set(CMAKE_REQUIRED_LINK_OPTIONS "-fsycl")
    set(CMAKE_REQUIRED_LIBRARIES oneCCL2 MPI::MPI_CXX Threads::Threads)
    check_cxx_source_compiles([=[
      #include <sycl/sycl.hpp>
      #include <oneapi/ccl.h>

      int main() {
        sycl::queue queue;
        int version = 0;
        return onecclGetVersion(&version) != onecclSuccess;
      }
    ]=] PTI_ONECCL2_SYCL_COMPILES)
    cmake_pop_check_state()

    if (PTI_ONECCL2_SYCL_COMPILES)
      if (TARGET Pti::pti_view)
        get_target_property(pti_view_imported Pti::pti_view IMPORTED)
        if (pti_view_imported)
          cmake_push_check_state(RESET)
          get_target_property(CMAKE_REQUIRED_INCLUDES Pti::pti_view INTERFACE_INCLUDE_DIRECTORIES)
          # Recheck when an existing build switches PTI installations.
          unset(PTI_COMMS_V2_HEADERS_COMPILE CACHE)
          check_cxx_source_compiles([=[
            #include <pti/pti_version.h>
            #include <pti/pti_view.h>

            static_assert(PTI_VERSION_MAJOR > 1 ||
                          (PTI_VERSION_MAJOR == 1 && PTI_VERSION_MINOR >= 3),
                          "PTI 1.3 or later is required");

            int main() { return sizeof(pti_view_record_comms_v2); }
          ]=] PTI_COMMS_V2_HEADERS_COMPILE)
          cmake_pop_check_state()

          if (NOT PTI_COMMS_V2_HEADERS_COMPILE)
            message(FATAL_ERROR
                    "PTI tracing for the split samples requires PTI 1.3 or later "
                    "with v2 communication records.")
          endif()
        endif()
      endif()

      if (PTI_BUILD_SYCL_ALLREDUCE_SPLIT_TEST)
        add_executable(sycl_allreduce_split_test sycl_allreduce_split_test.cpp)
        target_compile_definitions(sycl_allreduce_split_test PRIVATE
          PTI_CCL_TEST_SKIP_RETURN_CODE=${PTI_CCL_TEST_SKIP_RETURN_CODE})
        target_compile_options(sycl_allreduce_split_test PRIVATE -fsycl)
        target_link_options(sycl_allreduce_split_test PRIVATE -fsycl)
        target_include_directories(sycl_allreduce_split_test PRIVATE
                                   "${PROJECT_SOURCE_DIR}/../samples_utilities")
        target_compile_definitions(sycl_allreduce_split_test PRIVATE
                                   $<$<TARGET_EXISTS:Pti::pti_view>:USE_PTI_VIEW>)
        target_link_libraries(sycl_allreduce_split_test PRIVATE oneCCL2 MPI::MPI_CXX Threads::Threads
                              $<TARGET_NAME_IF_EXISTS:Pti::pti_view>)
      endif()

    else()
      message(WARNING
              "Skipping oneCCL2 split samples: SYCL/oneCCL2 compile and link check failed.")
    endif()
  else()
    message(WARNING "oneCCL2 split samples require oneCCL2 2022.3 or later.")
  endif()
endif()

find_package(oneCCL 2021.17)

if (NOT TARGET oneCCL)
  message(WARNING "${PROJECT_NAME} requires a oneCCL installed.")
  return()
endif()

# In oneCCL installs that ship the oneCCL2 C API, libccl.so may point to
# libccl.so.2 (the C API). The legacy C++ API used by these samples is in
# libccl.so.1, which itself depends on libccl.so.2. Link libccl.so.1 directly
# when present. The resulting ld "libccl.so.2 ... may conflict with
# libccl.so.1" warning is expected.
get_target_property(oneCCL_LIBRARY oneCCL IMPORTED_LOCATION)
get_filename_component(oneCCL_LIBRARY_DIR "${oneCCL_LIBRARY}" DIRECTORY)
if (EXISTS "${oneCCL_LIBRARY_DIR}/libccl.so.1")
  set_target_properties(oneCCL PROPERTIES
                       IMPORTED_LOCATION "${oneCCL_LIBRARY_DIR}/libccl.so.1")
endif()

option(PTI_BUILD_SYCL_ALLREDUCE_USM_TEST "Build sycl_allreduce_usm_test sample" ON)

if (PTI_BUILD_SYCL_ALLREDUCE_USM_TEST AND NOT os_id STREQUAL "rocky")
  add_executable(sycl_allreduce_usm_test sycl_allreduce_usm_test.cpp)
  target_compile_definitions(sycl_allreduce_usm_test PRIVATE
    PTI_CCL_TEST_SKIP_RETURN_CODE=${PTI_CCL_TEST_SKIP_RETURN_CODE})

  target_link_options(sycl_allreduce_usm_test PUBLIC -fsycl)
  target_compile_options(sycl_allreduce_usm_test PUBLIC -fsycl -Wno-unused-parameter)

  target_include_directories(sycl_allreduce_usm_test PRIVATE "${PROJECT_SOURCE_DIR}/../samples_utilities"
                                                             "${PROJECT_SOURCE_DIR}/../../src/utils"
                                                             "${PROJECT_SOURCE_DIR}/ccl_helpers")

  target_compile_definitions(
    sycl_allreduce_usm_test
    PRIVATE $<$<TARGET_EXISTS:Pti::pti_view>:USE_PTI_VIEW>
  )

  get_target_property(oneCCL_PATH oneCCL INTERFACE_INCLUDE_DIRECTORIES)
  get_filename_component(oneCCL_ROOT ${oneCCL_PATH} DIRECTORY)

  target_link_libraries(sycl_allreduce_usm_test PUBLIC oneCCL MPI::MPI_CXX $<TARGET_NAME_IF_EXISTS:Pti::pti_view> ${FS_LIB})
  target_include_directories(sycl_allreduce_usm_test SYSTEM PRIVATE ${oneCCL_ROOT}/share/doc/ccl/examples/include)
endif()

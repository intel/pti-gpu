# ==============================================================
# Copyright (C) Intel Corporation
#
# SPDX-License-Identifier: MIT
# =============================================================
#
# Unitrace-owned OpenCL build support, used only when BUILD_WITH_OPENCL is on.
#
#   UnitraceFindOpenCLLibrary(<target>)  - locate the OpenCL ICD loader and
#                                          link TARGET against it (fatal if absent)
#   UnitraceFindOpenCLHeaders(<target>)  - use the installed Khronos headers if
#                                          they are recent enough, otherwise
#                                          fetch the pinned ones into the build
#                                          tree; sets CL_TARGET_OPENCL_VERSION

macro(UnitraceFindOpenCLLibrary TARGET)
  if(WIN32)
    if(NOT OpenCL_FOUND)
      find_package(OpenCL 2.1)
    endif()
  else()
    set(SEARCH_LIB_PATH "")
    if(DEFINED ENV{LD_LIBRARY_PATH} AND NOT "$ENV{LD_LIBRARY_PATH}" STREQUAL "")
      string(REPLACE ":" ";" SEARCH_LIB_PATH "$ENV{LD_LIBRARY_PATH}")
    endif()
    list(APPEND CMAKE_FIND_LIBRARY_SUFFIXES .so.1)
    find_library(OpenCL_LIBRARY NAMES OpenCL PATHS ${SEARCH_LIB_PATH})
  endif()
  if(EXISTS "${OpenCL_LIBRARY}")
    message(STATUS "OpenCL library is found at ${OpenCL_LIBRARY}")
    target_link_libraries(${TARGET} ${OpenCL_LIBRARY})
  else()
    message(FATAL_ERROR
      "OpenCL library is not found. You may need to install OpenCL ICD Loader or specify "
      "the path to the library as -DCMAKE_LIBRARY_PATH=<OpenCL_Library_Path>")
  endif()
endmacro()

# UNITRACE_MIN_OPENCL_VERSION and OPENCL_HEADERS_COMMIT: cmake/ThirdPartyVersions.cmake
include("${CMAKE_CURRENT_LIST_DIR}/ThirdPartyVersions.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/FetchGit.cmake")

macro(UnitraceFindOpenCLHeaders TARGET)
  set(UNITRACE_SYSTEM_OPENCL_INC "")
  find_package(OpenCL ${UNITRACE_MIN_OPENCL_VERSION} QUIET)
  if(OpenCL_FOUND)
    set(UNITRACE_SYSTEM_OPENCL_INC "${OpenCL_INCLUDE_DIRS}")
  endif()
  set(OpenCL_INCLUDE_DIRS "${UNITRACE_SYSTEM_OPENCL_INC}")

  if(NOT OpenCL_INCLUDE_DIRS)
    if(NOT UNITRACE_FETCH_THIRD_PARTY AND NOT EXISTS "${CMAKE_BINARY_DIR}/OpenCL-Headers/.git")
      UnitraceFetchDisabled("OpenCL headers"
        "Install the OpenCL development headers, or use -DUNITRACE_FETCH_THIRD_PARTY=ON or -DBUILD_WITH_OPENCL=0.")
    endif()
    set(OPENCL_INC_PATH "${CMAKE_BINARY_DIR}")
    if(NOT TARGET unitrace_cl_headers)
      message(STATUS "OpenCL headers are not found, will be downloaded automatically")
      UnitraceFetchGit(_cl_src OpenCL-Headers https://github.com/KhronosGroup/OpenCL-Headers.git
        ${OPENCL_HEADERS_COMMIT} ${OPENCL_HEADERS_COMMIT})
      UnitraceCopyFiles("${_cl_src}/CL" "${OPENCL_INC_PATH}/CL"
        cl.h cl_gl.h cl_version.h cl_platform.h cl_ext.h)
      add_custom_target(unitrace_cl_headers ALL)
    endif()
    target_include_directories(${TARGET} PUBLIC "${OPENCL_INC_PATH}")
    add_dependencies(${TARGET} unitrace_cl_headers)
  else()
    # Staged copies from an earlier fetched-header build would shadow them.
    foreach(_stale cl.h cl_gl.h cl_version.h cl_platform.h cl_ext.h)
      file(REMOVE "${CMAKE_BINARY_DIR}/CL/${_stale}")
    endforeach()
    target_include_directories(${TARGET} PUBLIC ${OpenCL_INCLUDE_DIRS})
  endif()
  target_compile_options(${TARGET} PRIVATE -DCL_TARGET_OPENCL_VERSION=300)
endmacro()

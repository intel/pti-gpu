# ==============================================================
# Copyright (C) Intel Corporation
#
# SPDX-License-Identifier: MIT
# =============================================================
#
# Unitrace-owned header fetching.
#
# Unitrace builds against pinned upstream headers (Level Zero, compute-runtime,
# IGA). Headers installed on the host are used when they are new enough;
# otherwise the pinned ones are fetched into the build tree. Each macro below
# creates its target once and makes the given target compile against the
# selected headers.
#
#   -DUNITRACE_FETCH_THIRD_PARTY=OFF   never fetch (offline and distro builds);
#                                      configuration fails with a clear message
#                                      if a dependency is missing.
#   -DUNITRACE_COMPUTE_RUNTIME_SRC_DIR=<path>
#                                      compute-runtime source tree to take its
#                                      headers from instead of cloning it
#                                      (they are not part of any public package).

# Pinned and minimum versions of every third-party dependency.
include("${CMAKE_CURRENT_LIST_DIR}/ThirdPartyVersions.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/FetchGit.cmake")

set(UNITRACE_COMPUTE_RUNTIME_SRC_DIR "" CACHE PATH
  "compute-runtime source tree to take headers from instead of cloning it")

# Set <out_var> to the include directory that provides <header> and declares
# <symbol>, or to "" if there is none. The symbol tells a new enough header from
# an older installed one.
function(UnitraceFindSystemHeader out_var header symbol)
  set(${out_var} "" PARENT_SCOPE)
  find_path(_inc_dir NAMES ${header} PATHS ENV CPATH NO_CACHE)
  if (_inc_dir)
    file(STRINGS "${_inc_dir}/${header}" _found REGEX "${symbol}" LIMIT_COUNT 1)
    if (_found)
      set(${out_var} "${_inc_dir}" PARENT_SCOPE)
    endif()
  endif()
endfunction()

# Installed Level Zero headers, if the installed loader is v1.32.0 or newer (the
# first release with the stable graph API, and the pin used for fetching).
# The version comes from pkg-config; the headers must also be complete.
# Evaluated once.
function(UnitraceFindSystemLevelZero out_var)
  get_property(_done GLOBAL PROPERTY UNITRACE_SYSTEM_L0_DONE)
  if (NOT _done)
    set(_inc "")
    find_package(PkgConfig QUIET)
    if (PkgConfig_FOUND)
      pkg_check_modules(_UT_ZE QUIET IMPORTED_TARGET libze_loader)
      if (_UT_ZE_FOUND AND _UT_ZE_VERSION VERSION_GREATER_EQUAL UNITRACE_MIN_LEVEL_ZERO_VERSION)
        pkg_get_variable(_inc libze_loader includedir)
        foreach(_header level_zero/ze_api.h level_zero/zes_api.h level_zero/zet_api.h
                        level_zero/zer_api.h level_zero/layers/zel_tracing_api.h
                        level_zero/layers/zel_tracing_register_cb.h)
          if (_inc AND NOT EXISTS "${_inc}/${_header}")
            set(_inc "")
          endif()
        endforeach()
      endif()
    endif()
    set_property(GLOBAL PROPERTY UNITRACE_SYSTEM_L0_DONE TRUE)
    set_property(GLOBAL PROPERTY UNITRACE_SYSTEM_L0_INC "${_inc}")
  endif()
  get_property(_inc GLOBAL PROPERTY UNITRACE_SYSTEM_L0_INC)
  set(${out_var} "${_inc}" PARENT_SCOPE)
endfunction()

# Resolved at include time (CMAKE_CURRENT_LIST_DIR inside a macro would expand
# relative to the caller), so the macros work from any CMakeLists.txt.
if (NOT UNITRACE_COMPUTE_RUNTIME_SRC_DIR AND DEFINED ENV{UNITRACE_COMPUTE_RUNTIME_SRC_DIR})
  set(UNITRACE_COMPUTE_RUNTIME_SRC_DIR "$ENV{UNITRACE_COMPUTE_RUNTIME_SRC_DIR}")
endif()

# Make TARGET compile against IGA API headers: installed ones if new enough,
# otherwise the pinned ones fetched into the build tree.
#
#   UnitraceGetIGAHeaders(<target> <iga_commit>)
#
# <iga_commit> is the intel-graphics-compiler revision to fetch.
#
# Notes:
#   - Installed IGA headers are used only if they define IGA_XE3P_XPC, the newest
#     platform unitrace uses (first in intel-graphics-compiler v2.26.0), and
#     igc/igfxfmid.h defines IGFX_XE3P_CORE; if
#     pkg-config reports an igc-opencl version it must be at least that too.
#     Otherwise the pinned ones are fetched.
#   - Fetched headers are added with BEFORE so they win over any stale system
#     copy on the include search order.
#   - igc/igfxfmid.h (GFXCORE_FAMILY) comes from the same intel-graphics-compiler
#     revision, so the core families match the IGA architectures.
#   - Only the C API headers are needed at build time; the iga64 shared library
#     is loaded at runtime via LibraryLoader (dlopen/LoadLibrary).
macro(UnitraceGetIGAHeaders TARGET IGA_COMMIT)
  set(IGA_INC_PATH "${CMAKE_BINARY_DIR}")

  # Decide and create the target once; the macro may be called for several targets.
  if (NOT TARGET unitrace_iga_headers)
    UnitraceFindSystemHeader(UNITRACE_SYSTEM_IGA_INC iga/iga.h "IGA_XE3P_XPC")
    find_package(PkgConfig QUIET)
    # kernel_disassembler.h also needs igc/igfxfmid.h with the newest core family.
    if (UNITRACE_SYSTEM_IGA_INC)
      UnitraceFindSystemHeader(UNITRACE_SYSTEM_IGFX_INC igc/igfxfmid.h "IGFX_XE3P_CORE")
      if (NOT UNITRACE_SYSTEM_IGFX_INC)
        set(UNITRACE_SYSTEM_IGA_INC "")
      endif()
    endif()
    if (UNITRACE_SYSTEM_IGA_INC AND PkgConfig_FOUND)
      pkg_check_modules(_UT_IGC QUIET igc-opencl)
      if (_UT_IGC_FOUND AND _UT_IGC_VERSION VERSION_LESS UNITRACE_MIN_IGC_VERSION)
        set(UNITRACE_SYSTEM_IGA_INC "")
      endif()
    endif()
    if (UNITRACE_SYSTEM_IGA_INC)
      message(STATUS "Using installed IGA headers from ${UNITRACE_SYSTEM_IGA_INC}")
      # Staged copies from an earlier fetched-header build would shadow them.
      foreach(_stale iga/iga.h iga/iga_types_ext.hpp iga/iga_types_swsb.hpp
                     iga/iga_bxml_ops.hpp iga/iga_bxml_enums.hpp igc/igfxfmid.h)
        file(REMOVE "${CMAKE_BINARY_DIR}/${_stale}")
      endforeach()
      add_custom_target(unitrace_iga_headers ALL)
    elseif (NOT UNITRACE_FETCH_THIRD_PARTY AND NOT EXISTS "${CMAKE_BINARY_DIR}/intel-graphics-compiler/.git")
      UnitraceFetchDisabled("IGA headers (intel-graphics-compiler v2.26.0 or newer)"
        "Install a recent intel-graphics-compiler development package, or use -DUNITRACE_FETCH_THIRD_PARTY=ON.")
    else()
      UnitraceFetchGit(_iga_src intel-graphics-compiler
        https://github.com/intel/intel-graphics-compiler.git ${IGA_COMMIT} ${IGA_COMMIT})
      UnitraceCopyFiles("${_iga_src}/visa/iga/IGALibrary/api" "${IGA_INC_PATH}/iga"
        iga.h iga_types_ext.hpp iga_types_swsb.hpp iga_bxml_ops.hpp iga_bxml_enums.hpp)
      UnitraceCopyFiles("${_iga_src}/inc/common" "${IGA_INC_PATH}/igc" igfxfmid.h)
      add_custom_target(unitrace_iga_headers ALL)
    endif()
  endif()

  if (NOT UNITRACE_SYSTEM_IGA_INC)
    target_include_directories(${TARGET}
      BEFORE PUBLIC "${IGA_INC_PATH}")
  else()
    target_include_directories(${TARGET} PUBLIC "${UNITRACE_SYSTEM_IGA_INC}" "${UNITRACE_SYSTEM_IGFX_INC}")
  endif()
  add_dependencies(${TARGET}
    unitrace_iga_headers)
endmacro()

# Fetch the pinned Level Zero API headers into the build tree and make TARGET
# compile against them.
#
#   UnitraceGetLevelZeroHeaders(<target> <level_zero_commit>)
#
# <level_zero_commit> is the oneapi-src/level-zero revision to fetch. The headers
# are the input of the tracing-callback generator, so the pin is deliberately
# explicit.
macro(UnitraceGetLevelZeroHeaders TARGET LEVEL_ZERO_COMMIT)
  UnitraceFindSystemLevelZero(UNITRACE_SYSTEM_L0_INC_PATH)

  if (UNITRACE_SYSTEM_L0_INC_PATH)
    set(L0_INC_PATH "${UNITRACE_SYSTEM_L0_INC_PATH}")
    if (NOT TARGET unitrace_level_zero_headers)
      message(STATUS "Using installed Level Zero headers from ${L0_INC_PATH}")
      # Staged copies from an earlier fetched-header build would shadow them.
      foreach(_stale ze_api.h zes_api.h zet_api.h zer_api.h
                     layers/zel_tracing_api.h layers/zel_tracing_register_cb.h)
        file(REMOVE "${CMAKE_BINARY_DIR}/level_zero/${_stale}")
      endforeach()
      add_custom_target(unitrace_level_zero_headers ALL)
    endif()
  else()
    if (NOT UNITRACE_FETCH_THIRD_PARTY AND NOT EXISTS "${CMAKE_BINARY_DIR}/level-zero/.git")
      UnitraceFetchDisabled("Level Zero headers (v1.32.0 or newer)"
        "Install a recent level-zero development package, or use -DUNITRACE_FETCH_THIRD_PARTY=ON.")
    endif()
    set(L0_INC_PATH "${CMAKE_BINARY_DIR}")

    # Create the fetch target once; the macro may be called for several targets.
    if (NOT TARGET unitrace_level_zero_headers)
      UnitraceFetchGit(_l0_src level-zero https://github.com/oneapi-src/level-zero.git
        ${LEVEL_ZERO_COMMIT} ${LEVEL_ZERO_COMMIT})
      UnitraceCopyFiles("${_l0_src}/include" "${L0_INC_PATH}/level_zero"
        ze_api.h zes_api.h zet_api.h zer_api.h)
      UnitraceCopyFiles("${_l0_src}/include/layers" "${L0_INC_PATH}/level_zero/layers"
        zel_tracing_api.h zel_tracing_register_cb.h)
      add_custom_target(unitrace_level_zero_headers ALL)
    endif()

    # BEFORE ensures the fetched headers win over any older /usr/include/level_zero.
    target_include_directories(${TARGET}
      BEFORE PUBLIC "${L0_INC_PATH}")
  endif()
  if (UNITRACE_SYSTEM_L0_INC_PATH)
    # Needed for installs outside the compiler's default paths; CMake drops
    # implicit dirs such as /usr/include itself.
    target_include_directories(${TARGET} PUBLIC "${L0_INC_PATH}")
  endif()
  add_dependencies(${TARGET}
    unitrace_level_zero_headers)
endmacro()

# Fetch the compute-runtime (NEO) headers that are not part of any public
# package into the build tree and make TARGET compile against them: the
# Level Zero driver extensions (driver_experimental/zex_*.h, ze_intel_gpu.h,
# ze_stypes.h) and the OpenCL tracing headers. They are not part of any public
# package, so they come from the source tree given by
# UNITRACE_COMPUTE_RUNTIME_SRC_DIR if set, otherwise from a clone of the
# revision COMPUTE_RUNTIME_COMMIT (cmake/ThirdPartyVersions.cmake).
#
#   UnitraceGetComputeRuntimeHeaders(<target>)
macro(UnitraceGetComputeRuntimeHeaders TARGET)
  set(COMPUTE_RUNTIME_INC_PATH "${CMAKE_BINARY_DIR}")

  # Create the fetch target once; the macro may be called for several targets.
  if (NOT TARGET unitrace_compute_runtime_headers)
    if (NOT UNITRACE_COMPUTE_RUNTIME_SRC_DIR AND NOT UNITRACE_FETCH_THIRD_PARTY
        AND NOT EXISTS "${CMAKE_BINARY_DIR}/compute-runtime/.git")
      UnitraceFetchDisabled("compute-runtime headers"
        "Set -DUNITRACE_COMPUTE_RUNTIME_SRC_DIR=<compute-runtime source tree>, or use -DUNITRACE_FETCH_THIRD_PARTY=ON.")
    endif()
    if (UNITRACE_COMPUTE_RUNTIME_SRC_DIR)
      foreach(_header opencl/source/tracing/tracing_api.h
                      opencl/source/tracing/tracing_types.h
                      opencl/extensions/public/cl_ext_private.h
                      level_zero/include/level_zero/ze_stypes.h
                      level_zero/include/level_zero/ze_intel_gpu.h
                      level_zero/include/level_zero/ze_intel_results.h
                      level_zero/include/level_zero/zet_intel_gpu_metric.h
                      level_zero/include/level_zero/driver_experimental/zex_graph.h)
        if (NOT EXISTS "${UNITRACE_COMPUTE_RUNTIME_SRC_DIR}/${_header}")
          message(FATAL_ERROR
            "UNITRACE_COMPUTE_RUNTIME_SRC_DIR=${UNITRACE_COMPUTE_RUNTIME_SRC_DIR} is not a "
            "compute-runtime source tree: ${_header} is missing.")
        endif()
      endforeach()
    endif()
    if (UNITRACE_COMPUTE_RUNTIME_SRC_DIR)
      set(_cr_src "${UNITRACE_COMPUTE_RUNTIME_SRC_DIR}")
      message(STATUS "Using compute-runtime sources from ${_cr_src} (pinned revision is ${COMPUTE_RUNTIME_COMMIT})")
    else()
      UnitraceFetchGit(_cr_src compute-runtime https://github.com/intel/compute-runtime.git
        ${COMPUTE_RUNTIME_COMMIT} ${COMPUTE_RUNTIME_COMMIT})
    endif()
    UnitraceCopyFiles("${_cr_src}/opencl/source/tracing" "${COMPUTE_RUNTIME_INC_PATH}/CL"
      tracing_types.h)
    # tracing_api.h includes tracing_types.h by its in-repository path.
    file(READ "${_cr_src}/opencl/source/tracing/tracing_api.h" _tracing_api)
    string(REPLACE "opencl/source/tracing/tracing_types.h" "tracing_types.h" _tracing_api "${_tracing_api}")
    set(_tracing_api_dst "${COMPUTE_RUNTIME_INC_PATH}/CL/tracing_api.h")
    set(_tracing_api_old "")
    if (EXISTS "${_tracing_api_dst}")
      file(READ "${_tracing_api_dst}" _tracing_api_old)
    endif()
    if (NOT _tracing_api STREQUAL _tracing_api_old)
      file(WRITE "${_tracing_api_dst}" "${_tracing_api}")
    endif()
    UnitraceCopyFiles("${_cr_src}/opencl/extensions/public" "${COMPUTE_RUNTIME_INC_PATH}/CL"
      cl_ext_private.h)
    set(_l0_include "${_cr_src}/level_zero/include/level_zero")
    UnitraceCopyFiles("${_l0_include}" "${COMPUTE_RUNTIME_INC_PATH}/level_zero"
      ze_stypes.h ze_intel_gpu.h ze_intel_results.h zet_intel_gpu_metric.h)
    file(GLOB _zex_headers RELATIVE "${_l0_include}/driver_experimental"
      "${_l0_include}/driver_experimental/zex_*.h")
    UnitraceCopyFiles("${_l0_include}/driver_experimental"
      "${COMPUTE_RUNTIME_INC_PATH}/level_zero/driver_experimental" zex_graph.h ${_zex_headers})
    add_custom_target(unitrace_compute_runtime_headers ALL)
  endif()

  target_include_directories(${TARGET}
    PUBLIC "${COMPUTE_RUNTIME_INC_PATH}")
  add_dependencies(${TARGET}
    unitrace_compute_runtime_headers)
endmacro()

# Fetch ittapi at <commit>, copy the ITT headers into <build dir>/ittheaders and
# build libittnotify into <build dir>. With <install_path>, also install it there.
#
#   UnitraceBuildITT(<commit> [<install_path>])
function(UnitraceBuildITT commit)
  UnitraceFetchGit(_itt_src ittapi https://github.com/intel/ittapi.git ${commit} ${commit})
  set(_headers "${CMAKE_BINARY_DIR}/ittheaders")
  UnitraceCopyFiles("${_itt_src}/src/ittnotify" "${_headers}"
    disable_warnings.h ittnotify_config.h ittnotify_static.c ittnotify_static.h ittnotify_types.h)
  UnitraceCopyFiles("${_itt_src}/include" "${_headers}" ittnotify.h)
  UnitraceCopyFiles("${_itt_src}/include/legacy" "${_headers}/legacy" ittnotify.h)

  set(_build "${CMAKE_BINARY_DIR}/ittapi-build")
  execute_process(COMMAND "${CMAKE_COMMAND}" -S "${_itt_src}" -B "${_build}"
                          -G "${CMAKE_GENERATOR}" "-DCMAKE_MAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}"
                          -DCMAKE_BUILD_TYPE=Release -Wno-dev
                          "-DCMAKE_ARCHIVE_OUTPUT_DIRECTORY_RELEASE=${_build}/bin"
                          "-DCMAKE_C_FLAGS=${UNITRACE_HARDENING_C_FLAGS}"
                  RESULT_VARIABLE _rc)
  # --config selects Release for multi-config generators too.
  if (_rc EQUAL 0)
    execute_process(COMMAND "${CMAKE_COMMAND}" --build "${_build}" --config Release
                    RESULT_VARIABLE _rc)
  endif()
  if (_rc EQUAL 0 AND ARGV1)
    execute_process(COMMAND "${CMAKE_COMMAND}" --install "${_build}" --config Release
                            --prefix "${ARGV1}"
                    RESULT_VARIABLE _rc)
  endif()
  if (NOT _rc EQUAL 0)
    message(FATAL_ERROR "Error occurred while building ITT component")
  endif()
  if (WIN32)
    set(_lib libittnotify.lib)
  else()
    set(_lib libittnotify.a)
  endif()
  file(COPY_FILE "${_build}/bin/${_lib}" "${CMAKE_BINARY_DIR}/${_lib}" ONLY_IF_DIFFERENT)
endfunction()

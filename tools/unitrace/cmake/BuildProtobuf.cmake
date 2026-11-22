# ==============================================================
# Copyright (C) Intel Corporation
#
# SPDX-License-Identifier: MIT
# =============================================================
#
# Build static -fPIC protobuf and Abseil from source into <build dir>/protobuf-install.
# Skipped when that install was built from the same pins.

include_guard(GLOBAL)
include("${CMAKE_CURRENT_LIST_DIR}/FetchGit.cmake")

# TRUE if <install> has a complete protobuf + Abseil install.
function(_unitrace_protobuf_installed install out)
  set(${out} FALSE PARENT_SCOPE)
  file(GLOB _lib "${install}/lib*/libprotobuf.*" "${install}/lib*/*protobuf*.lib")
  file(GLOB _pb_cfg "${install}/lib*/cmake/protobuf/protobuf-config.cmake")
  file(GLOB _absl_cfg "${install}/lib*/cmake/absl/abslConfig.cmake")
  if (EXISTS "${install}/bin/protoc${CMAKE_EXECUTABLE_SUFFIX}" AND _lib AND _pb_cfg AND _absl_cfg)
    set(${out} TRUE PARENT_SCOPE)
  endif()
endfunction()

# Configure, build and install <src> from a clean build tree, in <config>.
function(_unitrace_cmake_install src bld config result)
  file(REMOVE_RECURSE "${bld}")
  execute_process(COMMAND "${CMAKE_COMMAND}" -S "${src}" -B "${bld}" ${ARGN} RESULT_VARIABLE rc)
  if (rc EQUAL 0)
    cmake_host_system_information(RESULT jobs QUERY NUMBER_OF_LOGICAL_CORES)
    execute_process(COMMAND "${CMAKE_COMMAND}" --build "${bld}" --config "${config}" --target install --parallel ${jobs}
                    RESULT_VARIABLE rc)
  endif()
  set(${result} ${rc} PARENT_SCOPE)
endfunction()

# Build and install protobuf and Abseil at the given pins. A non-empty
# <protobuf_src_dir> is used instead of a clone (never written to).
# Sets <out_ok> to TRUE on success.
#
#   UnitraceBuildProtobuf(<out_ok> <tag> <commit> <abseil_tag> <abseil_commit> <protobuf_src_dir>)
function(UnitraceBuildProtobuf out_ok tag commit abseil_tag abseil_commit protobuf_src_dir)
  set(${out_ok} FALSE PARENT_SCOPE)
  set(install "${PROJECT_BINARY_DIR}/protobuf-install")
  set(stamp "${install}/.unitrace-pins")
  set(pins "protobuf ${tag} ${commit}\nabseil ${abseil_tag} ${abseil_commit}\nflags ${UNITRACE_HARDENING_C_FLAGS}\n")

  # Reuse only a complete install built from the same pins.
  _unitrace_protobuf_installed("${install}" complete)
  if (complete AND EXISTS "${stamp}")
    file(READ "${stamp}" built_pins)
    if (built_pins STREQUAL pins)
      set(${out_ok} TRUE PARENT_SCOPE)
      return()
    endif()
  endif()

  # Abseil from the supplied protobuf tree if it has one, else a clone. Built
  # outside the source tree.
  set(abseil_bld "${PROJECT_BINARY_DIR}/abseil-build")
  if (protobuf_src_dir AND EXISTS "${protobuf_src_dir}/third_party/abseil-cpp/CMakeLists.txt")
    set(abseil_src "${protobuf_src_dir}/third_party/abseil-cpp")
  else()
    UnitraceFetchGit(abseil_src abseil-cpp https://github.com/abseil/abseil-cpp.git
      ${abseil_tag} ${abseil_commit} SHALLOW RECLONE OPTIONAL)
    set(abseil_bld "${abseil_src}/build")
  endif()
  if (NOT abseil_src)
    return()
  endif()
  if (protobuf_src_dir)
    set(protobuf_src "${protobuf_src_dir}")
    set(protobuf_bld "${PROJECT_BINARY_DIR}/protobuf-build")
  else()
    UnitraceFetchGit(protobuf_src protobuf https://github.com/protocolbuffers/protobuf.git
      ${tag} ${commit} SHALLOW RECLONE OPTIONAL)
    if (NOT protobuf_src)
      return()
    endif()
    set(protobuf_bld "${protobuf_src}/build")
  endif()
  # Sources are in hand: drop a partial or stale install.
  file(REMOVE_RECURSE "${install}")

  # Match the parent's build type (MSVC runtime); default Debug on Windows.
  if (CMAKE_BUILD_TYPE)
    set(build_type "${CMAKE_BUILD_TYPE}")
  elseif (WIN32)
    set(build_type Debug)
  else()
    set(build_type Release)
  endif()
  # Silence warnings in third-party code.
  if (WIN32)
    set(nowarn /w)
  else()
    set(nowarn -w)
  endif()
  set(common
    -G "${CMAKE_GENERATOR}" "-DCMAKE_MAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}"
    -Wno-dev
    "-DCMAKE_BUILD_TYPE=${build_type}"
    -DCMAKE_CXX_STANDARD=17
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON
    -DBUILD_SHARED_LIBS=OFF
    "-DCMAKE_INSTALL_PREFIX=${install}"
    "-DCMAKE_PREFIX_PATH=${install}"
    "-DCMAKE_C_FLAGS=${nowarn} ${UNITRACE_HARDENING_C_FLAGS}"
    "-DCMAKE_CXX_FLAGS=${nowarn} ${UNITRACE_HARDENING_C_FLAGS}")

  # 1. Abseil first, so protobuf finds it as a package
  set(absl_args -DABSL_PROPAGATE_CXX_STD=ON -DABSL_BUILD_TESTING=OFF -DABSL_ENABLE_INSTALL=ON)
  if (WIN32)
    # Dynamic CRT, like unitrace.
    list(APPEND absl_args -DABSL_MSVC_STATIC_RUNTIME=OFF)
  endif()
  _unitrace_cmake_install("${abseil_src}" "${abseil_bld}" "${build_type}" rc ${common} ${absl_args})
  if (NOT rc EQUAL 0)
    return()
  endif()

  # 2. protobuf against that Abseil
  set(pb_args
    -Dprotobuf_ABSL_PROVIDER=package
    -Dprotobuf_BUILD_TESTS=OFF
    -Dprotobuf_BUILD_SHARED_LIBS=OFF
    -Dprotobuf_WITH_ZLIB=OFF
    -Dprotobuf_INSTALL=ON
    -Dprotobuf_DEBUG_POSTFIX=)
  if (WIN32)
    # Dynamic CRT (not /MT) so it links into unitrace.
    list(APPEND pb_args -Dprotobuf_MSVC_STATIC_RUNTIME=OFF)
    # Keep compiler flags (/bigobj) away from rc.exe (RC1106); protobuf does this only for cl.exe, not icx.
    list(APPEND pb_args
      "-DCMAKE_RC_COMPILE_OBJECT=<CMAKE_RC_COMPILER> /l0x409 <DEFINES> /fo<OBJECT> <SOURCE>")
  endif()
  _unitrace_cmake_install("${protobuf_src}" "${protobuf_bld}" "${build_type}" rc ${common} ${pb_args})
  if (NOT rc EQUAL 0)
    return()
  endif()

  # Stamp only a complete install.
  _unitrace_protobuf_installed("${install}" complete)
  if (NOT complete)
    return()
  endif()
  file(WRITE "${stamp}" "${pins}")
  set(${out_ok} TRUE PARENT_SCOPE)
endfunction()

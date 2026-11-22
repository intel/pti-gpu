#==============================================================
# Copyright (C) Intel Corporation
#
# SPDX-License-Identifier: MIT
# =============================================================

# Perfetto protobuf trace output support for unitrace.
#
# Call SetupPerfetto() only when BUILD_WITH_PERFETTO is ON. It fetches the
# Perfetto trace proto (pinned by sha256), uses an installed protoc + static libprotobuf (3.21.12 or newer, with static
# Abseil from v22) or else builds them from source into the build tree, and
# generates the C++ bindings. On any failure it degrades to JSON-only by setting
# BUILD_WITH_PERFETTO OFF.
#
# On success it sets the following, which the caller wires
# into its target:
#   PERFETTO_PROTO_SRCS   - generated .pb.cc to add to the target's sources
#   PERFETTO_GEN_DIR      - dir of the generated .pb.{h,cc}
#   PROTOBUF_INCLUDE      - libprotobuf (and Abseil) headers
#   PROTOBUF_TARGET       - imported target to link (protobuf::libprotobuf; brings
#                           Abseil and utf8_range along)
#   PROTOBUF_ARCHIVES     - basenames of all static archives in the protobuf
#                           install, for --exclude-libs

# Pins (Perfetto, protobuf, Abseil): cmake/ThirdPartyVersions.cmake
include("${CMAKE_CURRENT_LIST_DIR}/ThirdPartyVersions.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/BuildProtobuf.cmake")

# Existing checkouts to build from instead of fetching (-D or environment variable;
# -D wins): a google/perfetto checkout at PERFETTO_TAG and a protobuf checkout at
# PROTOBUF_TAG.
set(UNITRACE_PERFETTO_SRC_DIR "" CACHE PATH "google/perfetto source tree (no download)")
set(UNITRACE_PROTOBUF_SRC_DIR "" CACHE PATH "protobuf source tree (no clone)")
foreach(_var UNITRACE_PERFETTO_SRC_DIR UNITRACE_PROTOBUF_SRC_DIR)
  if (NOT ${_var} AND DEFINED ENV{${_var}})
    set(${_var} "$ENV{${_var}}")
  endif()
endforeach()

# An installed protoc + static libprotobuf (and, from v22, static Abseil) is used if
# it is at least UNITRACE_MIN_PROTOBUF_VERSION; otherwise they are built from source.

# Find an installed protoc plus a static, position-independent libprotobuf of the
# same release, through protobuf's CMake package (which also provides Abseil and
# utf8_range from v22). Static only: the link step hides protobuf's symbols with
# --exclude-libs, which works on archives, so that LD_PRELOADed unitrace cannot
# interpose on a target's own protobuf. The package is first tried in a scratch
# project, so a rejected install leaves no imported targets behind. Outputs are
# empty if nothing suitable is installed.
function(UnitraceFindSystemProtobuf out_protoc out_pb_dir out_absl_dir)
  set(${out_protoc} "" PARENT_SCOPE)
  find_program(_ut_protoc protoc NO_CACHE)
  if (NOT _ut_protoc)
    return()
  endif()
  execute_process(COMMAND "${_ut_protoc}" --version
                  OUTPUT_VARIABLE _protoc_ver OUTPUT_STRIP_TRAILING_WHITESPACE)
  string(REGEX REPLACE "^libprotoc " "" _protoc_ver "${_protoc_ver}")

  set(_dir "${CMAKE_BINARY_DIR}/CMakeFiles/unitrace_protobuf_probe")
  file(REMOVE_RECURSE "${_dir}")
  file(MAKE_DIRECTORY "${_dir}")
  file(WRITE "${_dir}/probe.cc"
    "#include <google/protobuf/arena.h>\n"
    "int unitrace_pb_probe() { google::protobuf::Arena a; return a.SpaceUsed() > 0; }\n")
  file(WRITE "${_dir}/CMakeLists.txt" [=[
cmake_minimum_required(VERSION 3.20)
project(probe CXX)
find_package(protobuf CONFIG REQUIRED)
get_target_property(_t protobuf::libprotobuf TYPE)
if (NOT _t STREQUAL "STATIC_LIBRARY")
  message(FATAL_ERROR "libprotobuf is not static")
endif()
if (TARGET absl::base)
  get_target_property(_t absl::base TYPE)
  if (NOT _t STREQUAL "STATIC_LIBRARY" AND NOT _t STREQUAL "INTERFACE_LIBRARY")
    message(FATAL_ERROR "Abseil is not static")
  endif()
endif()
file(WRITE "${CMAKE_BINARY_DIR}/version" "${protobuf_VERSION}")
file(WRITE "${CMAKE_BINARY_DIR}/protobuf_dir" "${protobuf_DIR}")
file(WRITE "${CMAKE_BINARY_DIR}/absl_dir" "${absl_DIR}")
# The archives go into a shared library, so they must be position independent;
# some distros ship a non-PIC libprotobuf.a that fails to link.
add_library(probe SHARED probe.cc)
target_link_libraries(probe PRIVATE protobuf::libprotobuf)
]=])
  # Same generator, build type and runtime as the parent.
  if (CMAKE_BUILD_TYPE)
    set(_build_type "${CMAKE_BUILD_TYPE}")
  elseif (WIN32)
    set(_build_type Debug)
  else()
    set(_build_type Release)
  endif()
  set(_gen_args -G "${CMAKE_GENERATOR}" "-DCMAKE_MAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}"
      -DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER} -DCMAKE_CXX_STANDARD=17
      -DCMAKE_BUILD_TYPE=${_build_type} -DCMAKE_POSITION_INDEPENDENT_CODE=ON)
  if (CMAKE_PREFIX_PATH)
    list(APPEND _gen_args "-DCMAKE_PREFIX_PATH=${CMAKE_PREFIX_PATH}")
  endif()
  execute_process(COMMAND "${CMAKE_COMMAND}" -S "${_dir}" -B "${_dir}/b" ${_gen_args}
                  RESULT_VARIABLE _rc OUTPUT_QUIET ERROR_QUIET)
  if (NOT _rc EQUAL 0)
    return()
  endif()
  execute_process(COMMAND "${CMAKE_COMMAND}" --build "${_dir}/b" --config ${_build_type}
                  RESULT_VARIABLE _rc OUTPUT_QUIET ERROR_QUIET)
  if (NOT _rc EQUAL 0 OR NOT EXISTS "${_dir}/b/version")
    message(STATUS "Installed protobuf is not a static, position independent build; not using it")
    return()
  endif()
  file(READ "${_dir}/b/version" _lib_ver)
  string(STRIP "${_lib_ver}" _lib_ver)
  # protoc and the library report the same release differently since protobuf
  # v22 (protoc "22.0", library "4.22.0" or "22.0.0"): the protoc version must
  # appear as whole components in the library version. Generated code must match
  # the runtime.
  string(REPLACE "." "\\." _protoc_re "${_protoc_ver}")
  if (NOT ".${_lib_ver}." MATCHES "\\.${_protoc_re}\\.")
    return()
  endif()
  if (_lib_ver VERSION_LESS 4 AND _lib_ver VERSION_LESS UNITRACE_MIN_PROTOBUF_VERSION)
    return()
  endif()
  file(READ "${_dir}/b/protobuf_dir" _pb_dir)
  file(READ "${_dir}/b/absl_dir" _absl_dir)
  set(${out_protoc} "${_ut_protoc}" PARENT_SCOPE)
  set(${out_pb_dir} "${_pb_dir}" PARENT_SCOPE)
  set(${out_absl_dir} "${_absl_dir}" PARENT_SCOPE)
endfunction()

# Static archives in the link closure of a target, for --exclude-libs.
function(UnitraceCollectArchives target out)
  set(todo "${target}")
  set(seen "")
  set(names "")
  while (todo)
    list(POP_FRONT todo t)
    if (t IN_LIST seen)
      continue()
    endif()
    list(APPEND seen "${t}")
    if (NOT TARGET ${t})
      continue()
    endif()
    get_target_property(type ${t} TYPE)
    if (type STREQUAL "STATIC_LIBRARY")
      # The archive of every imported configuration, whatever its name.
      set(locs "")
      get_target_property(loc ${t} IMPORTED_LOCATION)
      list(APPEND locs ${loc})
      get_target_property(configs ${t} IMPORTED_CONFIGURATIONS)
      foreach(c IN LISTS configs)
        get_target_property(loc ${t} IMPORTED_LOCATION_${c})
        list(APPEND locs ${loc})
      endforeach()
      foreach(loc IN LISTS locs)
        if (loc)
          get_filename_component(n "${loc}" NAME)
          list(APPEND names "${n}")
        endif()
      endforeach()
    endif()
    get_target_property(deps ${t} INTERFACE_LINK_LIBRARIES)
    if (deps)
      foreach(d IN LISTS deps)
        if (d MATCHES "^\\$<LINK_ONLY:(.+)>$")
          list(APPEND todo "${CMAKE_MATCH_1}")
        elseif (NOT d MATCHES "^\\$<")
          list(APPEND todo "${d}")
        endif()
      endforeach()
    endif()
  endwhile()
  list(REMOVE_DUPLICATES names)
  set(${out} "${names}" PARENT_SCOPE)
endfunction()

function(SetupPerfetto)
  if (NOT UNITRACE_PROTOBUF_SRC_DIR)
    UnitraceFindSystemProtobuf(sys_protoc sys_pb_dir sys_absl_dir)
  endif()

  # With UNITRACE_FETCH_THIRD_PARTY=OFF nothing is downloaded or cloned: the
  # given source trees, or a proto and protobuf install already in the build
  # tree, are used.
  if (NOT UNITRACE_FETCH_THIRD_PARTY)
    set(_pf_install "${PROJECT_BINARY_DIR}/protobuf-install")
    if ((NOT UNITRACE_PERFETTO_SRC_DIR
         AND NOT EXISTS "${PROJECT_BINARY_DIR}/perfetto/perfetto_trace.proto")
        OR (NOT UNITRACE_PROTOBUF_SRC_DIR AND NOT sys_protoc
            AND NOT EXISTS "${_pf_install}/bin/protoc${CMAKE_EXECUTABLE_SUFFIX}"))
      message(WARNING "UNITRACE_FETCH_THIRD_PARTY=OFF and the Perfetto proto/protobuf are "
                      "not available; building JSON-only. Set UNITRACE_PERFETTO_SRC_DIR and "
                      "UNITRACE_PROTOBUF_SRC_DIR to source trees, or -DBUILD_WITH_PERFETTO=OFF "
                      "to silence this.")
      set(BUILD_WITH_PERFETTO OFF PARENT_SCOPE)
      return()
    endif()
  endif()

  # 1. Fetch the trace proto, pinned by sha256 (cached; re-download skipped on match).
  if (UNITRACE_PERFETTO_SRC_DIR)
    set(proto "${UNITRACE_PERFETTO_SRC_DIR}/protos/perfetto/trace/perfetto_trace.proto")
    set(dl_code 0)
    if (EXISTS "${proto}")
      file(SHA256 "${proto}" _proto_hash)
    endif()
    if (NOT EXISTS "${proto}" OR NOT _proto_hash STREQUAL "${PERFETTO_PROTO_SHA256}")
      message(WARNING "UNITRACE_PERFETTO_SRC_DIR=${UNITRACE_PERFETTO_SRC_DIR} has no "
                      "perfetto_trace.proto matching ${PERFETTO_TAG}; building JSON-only.")
      set(BUILD_WITH_PERFETTO OFF PARENT_SCOPE)
      return()
    endif()
  else()
    set(proto "${PROJECT_BINARY_DIR}/perfetto/perfetto_trace.proto")
    if (UNITRACE_FETCH_THIRD_PARTY)
      file(DOWNLOAD
        "https://raw.githubusercontent.com/google/perfetto/${PERFETTO_TAG}/protos/perfetto/trace/perfetto_trace.proto"
        "${proto}"
        EXPECTED_HASH SHA256=${PERFETTO_PROTO_SHA256}
        STATUS dl_status TLS_VERIFY ON)
    else()
      # Offline: accept only a proto left in the build tree that matches the pin.
      file(SHA256 "${proto}" _cached_hash)
      if (_cached_hash STREQUAL "${PERFETTO_PROTO_SHA256}")
        set(dl_status "0;")
      else()
        set(dl_status "1;${proto} does not match sha256 ${PERFETTO_PROTO_SHA256}")
      endif()
    endif()
    list(GET dl_status 0 dl_code)
    if (NOT dl_code EQUAL 0)
      list(GET dl_status 1 dl_msg)
      message(WARNING "Perfetto proto fetch failed (${dl_msg}); building JSON-only.")
      set(BUILD_WITH_PERFETTO OFF PARENT_SCOPE)
      return()
    endif()
  endif()

  # 2./3. Use the installed protobuf if suitable, else build Abseil and protobuf
  #    from source (skips if already built from the same pins). Forward our
  #    generator and build type so the sub-builds match the parent (keeps Ninja
  #    and the same MSVC runtime on Windows). The CMake package finds the
  #    Abseil package in the same prefix and provides protobuf::libprotobuf with
  #    its Abseil and utf8_range dependencies.
  if (sys_protoc)
    set(protoc "${sys_protoc}")
    # Import the package the probe validated, not a stale cached selection.
    set(protobuf_DIR "${sys_pb_dir}" CACHE PATH "protobuf package" FORCE)
    if (sys_absl_dir)
      set(absl_DIR "${sys_absl_dir}" CACHE PATH "Abseil package" FORCE)
    endif()
    find_package(protobuf CONFIG REQUIRED)
    message(STATUS "Using installed protobuf ${protobuf_VERSION}: ${protoc}")
    UnitraceCollectArchives(protobuf::libprotobuf archive_names)
    get_target_property(pb_include protobuf::libprotobuf INTERFACE_INCLUDE_DIRECTORIES)
    if (NOT pb_include)
      set(pb_include "")
    endif()
  else()
    UnitraceBuildProtobuf(built "${PROTOBUF_TAG}" "${PROTOBUF_COMMIT}"
      "${ABSEIL_TAG}" "${ABSEIL_COMMIT}" "${UNITRACE_PROTOBUF_SRC_DIR}")
    if (NOT built)
      message(WARNING "Failed to build protobuf from source; building JSON-only.")
      set(BUILD_WITH_PERFETTO OFF PARENT_SCOPE)
      return()
    endif()

    set(install "${PROJECT_BINARY_DIR}/protobuf-install")
    set(protoc "${install}/bin/protoc${CMAKE_EXECUTABLE_SUFFIX}")
    set(CMAKE_PREFIX_PATH "${install}")
    unset(protobuf_DIR CACHE)
    unset(absl_DIR CACHE)
    find_package(protobuf CONFIG QUIET NO_DEFAULT_PATH PATHS "${install}")
    if (NOT EXISTS "${protoc}" OR NOT TARGET protobuf::libprotobuf)
      message(WARNING "protobuf install incomplete (protoc or the protobuf CMake package missing); building JSON-only.")
      set(BUILD_WITH_PERFETTO OFF PARENT_SCOPE)
      return()
    endif()
    set(pb_include "${install}/include")
    file(GLOB archives "${install}/lib*/*${CMAKE_STATIC_LIBRARY_SUFFIX}")
    set(archive_names "")
    foreach(a IN LISTS archives)
      get_filename_component(n "${a}" NAME)
      list(APPEND archive_names "${n}")
    endforeach()
  endif()

  # 4. Generate C++ from the trace schema, into its own dir so it can be a
  #    SYSTEM include (silences protobuf's generated-code warnings) without
  #    affecting unitrace's other generated headers in the binary dir.
  #    Per source proto when the pinned source tarball is available, else from
  #    the single amalgamated file (why: third_party/perfetto/VERSION).
  set(gen_dir "${PROJECT_BINARY_DIR}/perfetto_gen")
  file(MAKE_DIRECTORY "${gen_dir}")

  set(srcs "")
  set(tarball "${PROJECT_BINARY_DIR}/perfetto/perfetto-${PERFETTO_TAG}.tar.gz")
  if (NOT EXISTS "${tarball}" AND UNITRACE_FETCH_THIRD_PARTY AND NOT UNITRACE_PERFETTO_SRC_DIR)
    # No EXPECTED_HASH: a mismatch there is a fatal error, and an unavailable
    # or changed tarball must fall back to the single-file flow instead.
    file(DOWNLOAD
      "https://github.com/google/perfetto/archive/refs/tags/${PERFETTO_TAG}.tar.gz"
      "${tarball}"
      STATUS src_dl_status TLS_VERIFY ON)
    list(GET src_dl_status 0 src_dl_code)
    if (NOT src_dl_code EQUAL 0)
      file(REMOVE "${tarball}")
    endif()
  endif()
  if (EXISTS "${tarball}")
    file(SHA256 "${tarball}" _tarball_hash)
    if (NOT _tarball_hash STREQUAL "${PERFETTO_SRC_SHA256}")
      message(WARNING "perfetto source tarball hash mismatch "
                      "(${_tarball_hash}); ignoring it.")
      file(REMOVE "${tarball}")
    endif()
  endif()

  if (UNITRACE_PERFETTO_SRC_DIR OR EXISTS "${tarball}")
    # Keyed by the source hash, so a changed pin is extracted afresh rather
    # than reusing a previous release's protos.
    if (UNITRACE_PERFETTO_SRC_DIR)
      set(src_root "${UNITRACE_PERFETTO_SRC_DIR}")
    else()
      string(SUBSTRING "${PERFETTO_SRC_SHA256}" 0 16 _src_key)
      set(src_root "${PROJECT_BINARY_DIR}/perfetto/src-${_src_key}")
      if (NOT EXISTS "${src_root}/protos")
        set(_extract_dir "${PROJECT_BINARY_DIR}/perfetto/extract")
        file(REMOVE_RECURSE "${_extract_dir}" "${src_root}")
        file(ARCHIVE_EXTRACT INPUT "${tarball}"
             DESTINATION "${_extract_dir}"
             PATTERNS "*/protos/*")
        file(GLOB _extracted "${_extract_dir}/perfetto-*")
        list(GET _extracted 0 _extracted_root)
        file(RENAME "${_extracted_root}" "${src_root}")
      endif()
    endif()

    # The amalgamated proto's source list, in its original order.
    file(STRINGS "${proto}" _markers REGEX "Begin of protos/")
    set(proto_rel "")
    set(gen_cc "")
    foreach(_line IN LISTS _markers)
      string(REGEX MATCH "protos/[^ ]+\.proto" _rel "${_line}")
      if (_rel AND EXISTS "${src_root}/${_rel}")
        list(APPEND proto_rel "${_rel}")
        string(REGEX REPLACE "\.proto$" ".pb.cc" _cc "${_rel}")
        list(APPEND gen_cc "${gen_dir}/${_cc}")
      else()
        set(proto_rel "")  # any miss: use the single-file fallback
        break()
      endif()
    endforeach()

    if (proto_rel)
      # Chunked invocations with paths relative to the source root: a single
      # command listing all 253 files exceeds the Windows command-line limit
      # (ninja then falls back to a batch file, which cmd.exe cannot run).
      list(LENGTH proto_rel _n)
      set(_chunk_size 40)
      set(_i 0)
      while(_i LESS _n)
        math(EXPR _rem "${_n} - ${_i}")
        if (_rem LESS _chunk_size)
          set(_len ${_rem})
        else()
          set(_len ${_chunk_size})
        endif()
        list(SUBLIST proto_rel ${_i} ${_len} _chunk_rel)
        set(_chunk_out "")
        set(_chunk_dep "")
        foreach(_rel IN LISTS _chunk_rel)
          string(REGEX REPLACE "\.proto$" ".pb.cc" _cc "${_rel}")
          string(REGEX REPLACE "\.proto$" ".pb.h" _h "${_rel}")
          list(APPEND _chunk_out "${gen_dir}/${_cc}" "${gen_dir}/${_h}")
          list(APPEND _chunk_dep "${src_root}/${_rel}")
        endforeach()
        add_custom_command(
          OUTPUT ${_chunk_out}
          COMMAND "${protoc}" --proto_path=. --cpp_out=${gen_dir} ${_chunk_rel}
          WORKING_DIRECTORY "${src_root}"
          DEPENDS ${_chunk_dep} "${proto}" "${protoc}"
          COMMENT "Generating perfetto trace protobuf sources (${_i}/${_n})")
        math(EXPR _i "${_i} + ${_len}")
      endwhile()
      # Sources keep including "perfetto_trace.pb.h"; in the split layout the
      # messages they use live in these generated headers. Drop a monolithic
      # .pb.cc left by an earlier single-file configure: beside the shim it
      # would make a later fallback look up to date and skip regeneration.
      file(REMOVE "${gen_dir}/perfetto_trace.pb.cc")
      file(WRITE "${gen_dir}/perfetto_trace.pb.h"
        "#pragma once\n"
        "#include \"protos/perfetto/trace/trace.pb.h\"\n"
        "#include \"protos/perfetto/trace/trace_packet.pb.h\"\n"
        "#include \"protos/perfetto/trace/track_event/track_event.pb.h\"\n")
      set(srcs ${gen_cc})
    endif()
  endif()

  if (NOT srcs)
    message(WARNING "perfetto source tarball unavailable; generating the "
                    "single amalgamated .pb.cc (slower to compile).")
    get_filename_component(_proto_dir "${proto}" DIRECTORY)
    set(srcs "${gen_dir}/perfetto_trace.pb.cc")
    add_custom_command(
      OUTPUT "${srcs}" "${gen_dir}/perfetto_trace.pb.h"
      COMMAND "${protoc}" --proto_path=${_proto_dir}
              --cpp_out=${gen_dir} ${proto}
      DEPENDS "${proto}" "${protoc}")
  endif()

  # Silence warnings, and hide visibility: the .pb.cc's protobuf template symbols
  # must not be exported from the LD_PRELOADed unitrace_tool.so (they'd interpose
  # on a target's own protobuf). --exclude-libs covers the archive, not these TUs.
  if (MSVC)
    set_source_files_properties(${srcs} PROPERTIES COMPILE_OPTIONS "/w")
  else()
    set_source_files_properties(${srcs} PROPERTIES COMPILE_OPTIONS
      "-w;-fvisibility=hidden;-fvisibility-inlines-hidden")
  endif()

  set(PERFETTO_PROTO_SRCS ${srcs} PARENT_SCOPE)
  set(PERFETTO_GEN_DIR "${gen_dir}" PARENT_SCOPE)
  set(PROTOBUF_INCLUDE "${pb_include}" PARENT_SCOPE)
  set(PROTOBUF_TARGET protobuf::libprotobuf PARENT_SCOPE)
  set(PROTOBUF_ARCHIVES "${archive_names}" PARENT_SCOPE)
endfunction()

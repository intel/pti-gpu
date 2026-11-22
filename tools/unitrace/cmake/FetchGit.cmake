# ==============================================================
# Copyright (C) Intel Corporation
#
# SPDX-License-Identifier: MIT
# =============================================================
#
# Fetch pinned third-party sources at configure time, using CMake and git.

include_guard(GLOBAL)

option(UNITRACE_FETCH_THIRD_PARTY
  "Fetch pinned third-party sources and headers that are not found on the system" ON)

# Fail: a dependency is missing and fetching is off.
function(UnitraceFetchDisabled what hint)
  message(FATAL_ERROR
    "${what} not found and UNITRACE_FETCH_THIRD_PARTY=OFF.\n${hint}")
endfunction()

# Clone <url> at <ref> into <build dir>/<dir> and verify it is at <commit>.
# A checkout already at <commit> is reused (no network).
#
#   UnitraceFetchGit(<out_src> <dir> <url> <ref> <commit> [SHALLOW] [RECLONE] [OPTIONAL])
#
#   SHALLOW   --depth 1 (<ref> must be a tag or branch)
#   RECLONE   replace a checkout at another commit (default: fail)
#   OPTIONAL  warn and return "" instead of failing
function(UnitraceFetchGit out_src dir url ref commit)
  cmake_parse_arguments(ARG "SHALLOW;RECLONE;OPTIONAL" "" "" ${ARGN})
  set(${out_src} "" PARENT_SCOPE)
  set(dest "${CMAKE_BINARY_DIR}/${dir}")

  find_package(Git QUIET)
  if (NOT GIT_FOUND)
    set(error "git is required to fetch ${url}")
  endif()

  if (NOT error AND EXISTS "${dest}/.git")
    _unitrace_git_head("${dest}" "${commit}" at_commit)
    if (at_commit)
      set(${out_src} "${dest}" PARENT_SCOPE)
      return()
    endif()
    if (ARG_RECLONE)
      file(REMOVE_RECURSE "${dest}")
    else()
      set(error "${dest} is not at ${commit}; remove it and retry")
    endif()
  endif()

  if (NOT error AND NOT UNITRACE_FETCH_THIRD_PARTY)
    set(error "${url} is needed but UNITRACE_FETCH_THIRD_PARTY=OFF")
  endif()

  if (NOT error)
    message(STATUS "Fetching ${url} at ${ref}")
    if (ARG_SHALLOW)
      execute_process(COMMAND "${GIT_EXECUTABLE}" -c advice.detachedHead=false clone --depth 1 --branch "${ref}" "${url}" "${dest}"
                      RESULT_VARIABLE rc)
    else()
      execute_process(COMMAND "${GIT_EXECUTABLE}" clone "${url}" "${dest}" RESULT_VARIABLE rc)
      if (rc EQUAL 0)
        execute_process(COMMAND "${GIT_EXECUTABLE}" -c advice.detachedHead=false checkout "${ref}"
                        WORKING_DIRECTORY "${dest}" RESULT_VARIABLE rc)
      endif()
    endif()
    if (NOT rc EQUAL 0)
      set(error "could not clone ${url} at ${ref}")
    else()
      _unitrace_git_head("${dest}" "${commit}" at_commit)
      if (NOT at_commit)
        set(error "${url} at ${ref} is not ${commit}")
      endif()
    endif()
    if (error)
      file(REMOVE_RECURSE "${dest}")
    endif()
  endif()

  if (error)
    if (ARG_OPTIONAL)
      message(WARNING "${error}")
      return()
    endif()
    message(FATAL_ERROR "${error}")
  endif()
  set(${out_src} "${dest}" PARENT_SCOPE)
endfunction()

# Set <out> to TRUE if <dir> is checked out at <commit>.
function(_unitrace_git_head dir commit out)
  set(${out} FALSE PARENT_SCOPE)
  execute_process(COMMAND "${GIT_EXECUTABLE}" rev-parse --verify "${commit}^{commit}"
                  WORKING_DIRECTORY "${dir}" OUTPUT_VARIABLE expected
                  OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET RESULT_VARIABLE rc1)
  execute_process(COMMAND "${GIT_EXECUTABLE}" rev-parse --verify HEAD
                  WORKING_DIRECTORY "${dir}" OUTPUT_VARIABLE actual
                  OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET RESULT_VARIABLE rc2)
  if (rc1 EQUAL 0 AND rc2 EQUAL 0 AND expected STREQUAL actual)
    set(${out} TRUE PARENT_SCOPE)
  endif()
endfunction()

# Copy <files> from <src_dir> to <dst_dir>, skipping unchanged ones (no needless rebuilds).
#
#   UnitraceCopyFiles(<src_dir> <dst_dir> <file>...)
function(UnitraceCopyFiles src_dir dst_dir)
  file(MAKE_DIRECTORY "${dst_dir}")
  foreach(file IN LISTS ARGN)
    if (NOT EXISTS "${src_dir}/${file}")
      message(FATAL_ERROR "${src_dir}/${file} is missing")
    endif()
    file(COPY_FILE "${src_dir}/${file}" "${dst_dir}/${file}" ONLY_IF_DIFFERENT)
  endforeach()
endfunction()

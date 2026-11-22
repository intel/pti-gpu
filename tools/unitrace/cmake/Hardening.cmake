#==============================================================
# Copyright (C) Intel Corporation
#
# SPDX-License-Identifier: MIT
# =============================================================

# Standard compiler and linker hardening for released binaries.
#
# UnitraceHardening(<target>) applies the flags to one target. Only the flags
# that are required for externally released software are applied; optional
# ones that change runtime behaviour of the collector (which is loaded into
# the profiled process) are deliberately left out. UNITRACE_HARDENING=OFF
# builds without any of them, for debugging the tool itself.
#
# What each toolchain gains from this module:
#   GCC on Ubuntu      nothing at runtime -- every flag below is already a
#                      distribution default; the module makes them explicit
#                      and lets scripts/check_hardening.sh enforce them.
#   icpx / clang       stack protector, stack-clash protection, CET
#                      (-fcf-protection), FORTIFY, format checks, PIC/PIE,
#                      RELRO and a non-executable stack.
#   MSVC / icx (cl-compatible)
#                      /GS and /guard:cf; DEP, ASLR, high-entropy ASLR and
#                      CFG at link time.
#
# Measured on the collector's hot path (BMG, ze_gemm 1024x200 under -h -d -c,
# 15 interleaved runs): the flags below, CET included, add +0.19% to the
# intercepted host-API time -- within run-to-run noise.

option(UNITRACE_HARDENING "Build with standard compiler hardening flags" ON)

# Compile flags that must also reach the statically linked third-party code
# (protobuf, Abseil, ittapi). The linker drops the CET property from an output
# if any input object lacks it, so a dependency built without -fcf-protection
# would silently strip IBT/SHSTK from the collector. Hardening.cmake is
# included before the sub-builds are configured so they can pick this up.
if(UNITRACE_HARDENING AND NOT MSVC)
  set(UNITRACE_HARDENING_C_FLAGS
    "-fstack-protector-strong -fstack-clash-protection -fcf-protection=full"
    CACHE INTERNAL "hardening compile flags for bundled dependency builds")
elseif(UNITRACE_HARDENING AND MSVC)
  set(UNITRACE_HARDENING_C_FLAGS "/GS /guard:cf"
    CACHE INTERNAL "hardening compile flags for bundled dependency builds")
else()
  set(UNITRACE_HARDENING_C_FLAGS "" CACHE INTERNAL "")
endif()

function(UnitraceHardening target)
  if(NOT UNITRACE_HARDENING OR NOT TARGET ${target})
    return()
  endif()
  get_target_property(_type ${target} TYPE)

  if(MSVC)
    # Both cl and icx (clang-cl driver, linking with lld-link) accept these.
    target_compile_options(${target} PRIVATE /GS /guard:cf)
    target_link_options(${target} PRIVATE
      /DYNAMICBASE /NXCOMPAT /HIGHENTROPYVA /guard:cf)
  else()
    target_compile_options(${target} PRIVATE
      -fstack-protector-strong
      -fstack-clash-protection
      -fcf-protection=full
      -Wformat -Wformat-security -Werror=format-security)
    # _FORTIFY_SOURCE needs optimisation (GCC warns otherwise) and some
    # toolchains predefine a higher level than 2 at -O1 and above -- probe
    # with -O2 and only set it when the compiler does not already define it.
    if(NOT DEFINED UNITRACE_FORTIFY_PREDEFINED)
      include(CheckCXXSourceCompiles)
      set(CMAKE_REQUIRED_FLAGS "-O2")
      check_cxx_source_compiles("
        #ifndef _FORTIFY_SOURCE
        #error not predefined
        #endif
        int main() { return 0; }" UNITRACE_FORTIFY_PREDEFINED)
      unset(CMAKE_REQUIRED_FLAGS)
    endif()
    if(NOT UNITRACE_FORTIFY_PREDEFINED)
      target_compile_definitions(${target} PRIVATE
        $<$<NOT:$<CONFIG:Debug>>:_FORTIFY_SOURCE=2>)
    endif()
    set_target_properties(${target} PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_link_options(${target} PRIVATE LINKER:-z,relro LINKER:-z,noexecstack)
    if(_type STREQUAL "EXECUTABLE")
      target_link_options(${target} PRIVATE -pie)
    endif()
  endif()
endfunction()

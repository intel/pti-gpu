cmake_minimum_required(VERSION 3.22)

# Need to check the build type first as project() can have default build type set,
# which can be different for different platforms.
if(NOT DEFINED CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE "Release")
endif()

project(PTI_Tools_UniTrace C CXX)
find_package(Python 3.9 COMPONENTS Interpreter REQUIRED)

list(APPEND CMAKE_MODULE_PATH ${PROJECT_SOURCE_DIR}/cmake)
include(HeaderFetch)   # also loads cmake/ThirdPartyVersions.cmake
include(Hardening)

# Print the configured build type and target bitness. unitrace only supports
# 64-bit builds, so a 32-bit toolchain fails the configure step.
message(STATUS "Build Type: ${CMAKE_BUILD_TYPE}")
if(CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(STATUS "Bitness: 64 bits")
else()
  message(FATAL_ERROR "32-bit mode is not supported")
endif()

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(WIN32)
  #Win_Todo :  Default MPI is disabled on windows.It will be enabled once verified.
  option(BUILD_WITH_MPI
  "Build with support for MPI tracing"
  OFF
  )
else()
  option(BUILD_WITH_MPI
    "Build with support for MPI tracing"
    ON
  )
endif()

# These flags are forwarded to the compiler as macros, so they must be 0 or 1.
# 1/ON/TRUE/YES and 0/OFF/FALSE/NO are accepted (case-insensitive).
macro(normalize_build_flag flag default_value)
  if (NOT DEFINED ${flag})
    set(${flag} ${default_value})
  else()
    string(TOUPPER "${${flag}}" _flag_value)
    if (_flag_value MATCHES "^(1|ON|TRUE|YES)$")
      set(${flag} 1)
    elseif (_flag_value MATCHES "^(0|OFF|FALSE|NO)$")
      set(${flag} 0)
    else()
      message(FATAL_ERROR "${flag}=${${flag}} is invalid. Use 1/ON or 0/OFF.")
    endif()
  endif()
endmacro()

normalize_build_flag(BUILD_WITH_L0 1)
normalize_build_flag(BUILD_WITH_ITT 1)
normalize_build_flag(BUILD_WITH_XPTI 1)
normalize_build_flag(BUILD_WITH_OPENCL 1)
normalize_build_flag(BUILD_WITH_OMP 1) # OpenMP tracing

if (BUILD_WITH_MPI AND BUILD_WITH_ITT STREQUAL "0")
  message(FATAL_ERROR "BUILD_WITH_ITT=0 and BUILD_WITH_MPI=1 is not a valid configuration for unitrace tool.")
endif()

include(GNUInstallDirs)

add_compile_definitions(BUILD_WITH_ITT=${BUILD_WITH_ITT})
add_compile_definitions(BUILD_WITH_XPTI=${BUILD_WITH_XPTI})
add_compile_definitions(BUILD_WITH_OPENCL=${BUILD_WITH_OPENCL})
add_compile_definitions(BUILD_WITH_L0=${BUILD_WITH_L0})
add_compile_definitions(BUILD_WITH_OMP=${BUILD_WITH_OMP})

if(WIN32)
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} /std:c++17 /bigobj ")
  # Keep <windows.h> from defining min/max macros that break std::min/max.
  add_compile_definitions(NOMINMAX)
else()
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -std=c++17 -fvisibility=default")
endif()

# Tool Library
macro(FindHeadersPath TARGET L0_GEN_SCRIPT GEN_FILE_NAME custom_target)
  find_path(L0_INC_PATH
    NAMES level_zero
    PATHS ENV CPATH)
  if (NOT L0_INC_PATH)
    message(FATAL_ERROR
      "Level Zero headers path is not found.\n"
      "You may need to install oneAPI Level Zero Driver to fix this issue.")
  else()
    message(STATUS "Level Zero headers are found at ${L0_INC_PATH}")
  endif()

  set(L0_GEN_INC_PATH "${CMAKE_BINARY_DIR}")
  set(OCL_DIR_PATH "${CMAKE_BINARY_DIR}/CL")
  add_custom_target(${custom_target} ALL
                    DEPENDS ${L0_GEN_INC_PATH}/${GEN_FILE_NAME})
  add_custom_command(OUTPUT ${L0_GEN_INC_PATH}/${GEN_FILE_NAME}
                     COMMAND "${Python_EXECUTABLE}" ${L0_GEN_SCRIPT} ${L0_GEN_INC_PATH} "${L0_INC_PATH}/level_zero" "${OCL_DIR_PATH}")
  target_include_directories(${TARGET}
    PUBLIC "${L0_GEN_INC_PATH}")
  add_dependencies(${TARGET}
    ${custom_target})
  # created by UnitraceGetLevelZeroHeaders and UnitraceGetComputeRuntimeHeaders;
  # the generators read the extension headers the latter stages
  add_dependencies(${custom_target} unitrace_level_zero_headers unitrace_compute_runtime_headers)
endmacro()

# Get Git Commit Hash
set(UNITRACE_COMMIT_HASH "" CACHE STRING "Commit hash to embed instead of querying git (e.g. for source-archive builds)")
if(NOT "${UNITRACE_COMMIT_HASH}" STREQUAL "" AND
   NOT "${UNITRACE_COMMIT_HASH}" MATCHES "^[0-9A-Za-z._+-]+$")
  message(FATAL_ERROR "Invalid UNITRACE_COMMIT_HASH: ${UNITRACE_COMMIT_HASH}")
endif()
if(NOT UNITRACE_COMMIT_HASH)
  find_package(Git QUIET)
  set(_unitrace_git_rc 1)
  if(GIT_FOUND)
    execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${PROJECT_SOURCE_DIR}" rev-parse HEAD
                    RESULT_VARIABLE _unitrace_git_rc OUTPUT_QUIET ERROR_QUIET)
  endif()
  if(NOT _unitrace_git_rc EQUAL 0)
    message(WARNING "Cannot determine git commit hash of ${PROJECT_SOURCE_DIR}; "
                    "the version string will report \"unknown\". Set -DUNITRACE_COMMIT_HASH=<hash> to override.")
  endif()
endif()

macro(GetGitCommitHash TARGET GET_COMMIT_HASH_SCRIPT COMMIT_HASH_FILE_NAME target)

  add_custom_target(${target} ALL DEPENDS ${CMAKE_BINARY_DIR}/${COMMIT_HASH_FILE_NAME})
  add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/${COMMIT_HASH_FILE_NAME}
                     COMMAND "${Python_EXECUTABLE}" ${GET_COMMIT_HASH_SCRIPT} ${CMAKE_BINARY_DIR} ${COMMIT_HASH_FILE_NAME}
                             "${PROJECT_SOURCE_DIR}" ${UNITRACE_COMMIT_HASH}
                     WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
                     VERBATIM)
  add_dependencies(${TARGET} ${target})
endmacro()

if (${BUILD_WITH_ITT})
  if (NOT UNITRACE_FETCH_THIRD_PARTY AND NOT EXISTS "${CMAKE_BINARY_DIR}/ittapi")
    UnitraceFetchDisabled("ITT sources (ittapi)"
      "ITT is built from a fetched source tree. Use -DBUILD_WITH_ITT=0 or -DUNITRACE_FETCH_THIRD_PARTY=ON.")
  endif()
  # Download itt source from github repo (ITT_HASH: cmake/ThirdPartyVersions.cmake)
  if (CMAKE_INSTALL_PREFIX AND INSTALL_ITT)
    set (ITT_INSTALL_PATH ${CMAKE_INSTALL_PREFIX})
  endif()
  UnitraceBuildITT(${ITT_HASH} "${ITT_INSTALL_PATH}")
endif()

# Perfetto protobuf trace output (built from source into the build tree.
# All of the fetch/build/generate logic lives in
# cmake/Perfetto.cmake; SetupPerfetto() degrades to JSON-only on any failure.
option(BUILD_WITH_PERFETTO "Build with support for Perfetto protobuf trace output" ON)
# The fuzz targets (test/fuzz/cpp, clang only) include the unitrace sources, so they build
# here, against the same include paths and generated headers as unitrace.
option(UNITRACE_BUILD_FUZZ "Build the libFuzzer targets in test/fuzz/cpp" OFF)
# README.md is installed with the product. For the open-source release the text it
# marks with OSS-STRIP-BEGIN / OSS-STRIP-END is left out (cmake/OssStrip.cmake).
option(UNITRACE_OSS_STRIP_DOCS "Install README.md without its OSS-STRIP-BEGIN/END blocks" OFF)
# The unitrace(1) manual page (doc/unitrace.1.in) is generated and installed
# with the product by the packaging builds; a plain build leaves it out.
option(UNITRACE_INSTALL_MAN_PAGE "Generate and install the unitrace(1) manual page" OFF)
if (BUILD_WITH_PERFETTO)
  include(${PROJECT_SOURCE_DIR}/cmake/Perfetto.cmake)
  SetupPerfetto()  # clears BUILD_WITH_PERFETTO (degrade to JSON-only) on any failure
endif()

add_compile_definitions(BUILD_WITH_PERFETTO=$<BOOL:${BUILD_WITH_PERFETTO}>)

if (BUILD_WITH_MPI)
  find_package(MPI REQUIRED)
  add_library(unitrace_mpi SHARED
    "${PROJECT_SOURCE_DIR}/src/mpi/mpi.c")
  UnitraceHardening(unitrace_mpi)

  target_link_libraries(unitrace_mpi
    PUBLIC MPI::MPI_C
    PRIVATE ${CMAKE_BINARY_DIR}/libittnotify.a)
  target_include_directories(unitrace_mpi
    PRIVATE "${PROJECT_SOURCE_DIR}"
    PRIVATE "${I_MPI_ROOT}/include"
    PRIVATE "${PROJECT_SOURCE_DIR}/src"
    PRIVATE "${PROJECT_SOURCE_DIR}/src/utils"
    PRIVATE "${PROJECT_SOURCE_DIR}/src/itt"
    PRIVATE "${CMAKE_BINARY_DIR}/ittheaders"
    PRIVATE "${PROJECT_SOURCE_DIR}/src/mpi"
    PRIVATE "${PROJECT_SOURCE_DIR}/src/opencl"
    PRIVATE "${PROJECT_SOURCE_DIR}/src/levelzero")
  if(CMAKE_INCLUDE_PATH)
    target_include_directories(unitrace_mpi
      PUBLIC "${CMAKE_INCLUDE_PATH}")
  endif()
endif()


add_library(unitrace_tool SHARED
  "${PROJECT_SOURCE_DIR}/src/tracer.cc"
  "${PROJECT_SOURCE_DIR}/src/utils/logger_factory.cc"
)
UnitraceHardening(unitrace_tool)
link_directories(${ONEAPI_COMPILER_HOME}/lib)

# On Windows the static ittnotify in the profiled application resolves this
# collector's __itt_* overrides by name via GetProcAddress (ittnotify_static.c:
# __itt_api_init -> fill_func_ptr_per_lib). DLL symbols are not exported by
# default on Windows, so without this the lookups return NULL and in-application
# ITT control (__itt_pause/__itt_resume/__itt_detach) silently no-ops. Export
# all symbols so the collector entry points are visible. Linux/ELF exports
# extern symbols by default and is unaffected.
if (WIN32)
  set_target_properties(unitrace_tool PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS ON)
endif()

if (BUILD_WITH_XPTI)
  # Headers only. The collector resolves the dispatcher's entry points at run
  # time (see src/xpti/xpti_collector.h), so it carries no link-time dependency
  # on libxptifw and its SONAME, which differs between oneAPI releases.
  find_package(Xptifw REQUIRED)
  if (Xptifw_FOUND)
    message(STATUS "XPTI found")
    target_include_directories(unitrace_tool PRIVATE "${Xptifw_INCLUDE_DIR}")
  endif()
endif()

target_include_directories(unitrace_tool
  PRIVATE "${PROJECT_SOURCE_DIR}"
  PRIVATE "${ONEAPI_COMPILER_HOME}/include"
  PRIVATE "${PROJECT_SOURCE_DIR}/src"
  PRIVATE "${PROJECT_SOURCE_DIR}/src/utils"
  PRIVATE "${PROJECT_SOURCE_DIR}/src/opencl"
  PRIVATE "${PROJECT_SOURCE_DIR}/src/levelzero")

if (BUILD_WITH_XPTI)
  target_include_directories(unitrace_tool
    PRIVATE "${PROJECT_SOURCE_DIR}/src/xpti")
endif()

if (BUILD_WITH_ITT)
  target_include_directories(unitrace_tool
    PRIVATE "${PROJECT_SOURCE_DIR}/src/itt"
    PRIVATE "${CMAKE_BINARY_DIR}/ittheaders")
endif()

if(BUILD_WITH_OMP)
  find_package(OpenMP REQUIRED)
  target_include_directories(unitrace_tool
    PRIVATE "$ENV{CMPLR_ROOT}/opt/compiler/include"
    PRIVATE "${PROJECT_SOURCE_DIR}/src/omp")
endif()

target_compile_definitions(unitrace_tool PUBLIC PTI_LEVEL_ZERO=1)
if(CMAKE_INCLUDE_PATH)
  target_include_directories(unitrace_tool
    PUBLIC "${CMAKE_INCLUDE_PATH}")
endif()

# Link libprotobuf + its headers (vars from SetupPerfetto()); SYSTEM mutes
# protobuf's own warnings.
if (BUILD_WITH_PERFETTO)
  # Generated protobuf TU goes in its own STATIC lib, not unitrace_tool directly:
  # WINDOWS_EXPORT_ALL_SYMBOLS auto-exports the target's own objects, and the huge
  # perfetto_trace.pb.cc would blow the MSVC 65535-export cap (LNK1189). Symbols
  # from a linked static lib are not auto-exported, so this keeps exports.def small.
  add_library(unitrace_perfetto_proto STATIC ${PERFETTO_PROTO_SRCS})
  UnitraceHardening(unitrace_perfetto_proto)
  target_include_directories(unitrace_perfetto_proto SYSTEM PRIVATE
    "${PROTOBUF_INCLUDE}" "${PERFETTO_GEN_DIR}")
  set_target_properties(unitrace_perfetto_proto PROPERTIES POSITION_INDEPENDENT_CODE ON)
  # protobuf::libprotobuf carries the Abseil and utf8_range libraries (and their
  # include directories / definitions) the generated code needs.
  target_link_libraries(unitrace_perfetto_proto PUBLIC ${PROTOBUF_TARGET})

  # unitrace_tool sources include perfetto_trace.pb.h (via perfettologger.h).
  target_include_directories(unitrace_tool SYSTEM PRIVATE
    "${PROTOBUF_INCLUDE}" "${PERFETTO_GEN_DIR}")
  target_link_libraries(unitrace_tool unitrace_perfetto_proto)
  # Keep the static protobuf/Abseil symbols internal: LD_PRELOADed
  # unitrace_tool.so would otherwise interpose on a target's own protobuf or
  # Abseil (e.g. PyTorch) and crash it. --exclude-libs takes archive basenames;
  # ':' separates them (',' would be split into separate linker args by LINKER:).
  if (UNIX AND NOT APPLE AND PROTOBUF_ARCHIVES)
    string(REPLACE ";" ":" _protobuf_archives "${PROTOBUF_ARCHIVES}")
    target_link_options(unitrace_tool PRIVATE
      "LINKER:--exclude-libs=${_protobuf_archives}")
  endif()
endif()

if (BUILD_WITH_OPENCL)
  include(OpenCL)
  UnitraceFindOpenCLLibrary(unitrace_tool)
  UnitraceFindOpenCLHeaders(unitrace_tool)
endif()

# Needed for both OpenCL tracing and the Level Zero driver extension APIs.
UnitraceGetComputeRuntimeHeaders(unitrace_tool)

# LEVEL_ZERO_COMMIT_ID: cmake/ThirdPartyVersions.cmake
UnitraceGetLevelZeroHeaders(unitrace_tool ${LEVEL_ZERO_COMMIT_ID})

# Add IGA support for kernel disassembly.
# Only the IGA C API headers are needed at build time, and only by the unitrace
# executable: unitrace_tool - the library injected into the traced application -
# collects the kernel records and module binaries but decodes nothing, so it needs
# no IGA header, calls no IGA function and loads no iga64. The disassembly runs in
# unitrace, which resolves iga64 dynamically via LibraryLoader on both Windows and
# Linux.
# Unitrace owns its IGA header fetch (see cmake/HeaderFetch.cmake) so it can pin a
# revision that defines IGA_XE3P_XPC and shield itself from a stale /usr/include/iga.
# The pinned intel-graphics-compiler revision, IGA_COMMIT_ID, is in
# cmake/ThirdPartyVersions.cmake; it is consumed by the
# UnitraceGetIGAHeaders(unitrace ...) call further down.

FindHeadersPath(unitrace_tool "${PROJECT_SOURCE_DIR}/scripts/gen_tracing_common_header.py" "common_header.gen" gen_common_header)
FindHeadersPath(unitrace_tool "${PROJECT_SOURCE_DIR}/scripts/gen_tracing_callbacks.py" "tracing.gen" gen_tracing_header)
add_custom_command(OUTPUT "${CMAKE_BINARY_DIR}/tracing.gen" APPEND
  DEPENDS "${PROJECT_SOURCE_DIR}/src/levelzero/ze_collector.h"
          "${PROJECT_SOURCE_DIR}/scripts/gen_tracing_callbacks.py")
FindHeadersPath(unitrace_tool "${PROJECT_SOURCE_DIR}/scripts/gen_l0_loader.py" "l0_loader.gen" gen_l0_loader_header)

# gen_l0_loader_header needs extensions from unitrace_compute_runtime_headers
add_dependencies(gen_l0_loader_header unitrace_compute_runtime_headers)
# gen_tracing_header needs extensions from unitrace_compute_runtime_headers for extension API tracing
add_dependencies(gen_tracing_header unitrace_compute_runtime_headers)
# gen_common_header needs CL tracing headers from unitrace_compute_runtime_headers
add_dependencies(gen_common_header unitrace_compute_runtime_headers)

target_include_directories(unitrace_tool PRIVATE "${L0_INC_PATH}")

# Loader

add_executable(unitrace
  "${PROJECT_SOURCE_DIR}/src/unitrace.cc"
  "${PROJECT_SOURCE_DIR}/src/utils/logger_factory.cc"
)
UnitraceHardening(unitrace)
# unitrace to depend on gen_l0_loader_header to ensure that it exists
add_dependencies(unitrace gen_l0_loader_header)

# unitrace is where the disassembler actually runs, so it needs the full IGA API - and
# it is the only target that needs it at all. UnitraceGetIGAHeaders adds the fetched
# build-dir path with BEFORE so it wins over any stale /usr/include/iga (which may
# predate IGA_XE2), and adds the fetch dependency.
UnitraceGetIGAHeaders(unitrace ${IGA_COMMIT_ID})

# unitrace_tool to depend on unitrace to build unitrace first and then we can
# remove l0_loader.gen when unitrace_tool is built
add_dependencies(unitrace_tool unitrace)

if(UNIX)
    include(CMakePushCheckState)
    cmake_push_check_state()
    cmake_reset_check_state()
    include(CheckCXXSourceCompiles)
    set(code
        "#include <filesystem>
        int main()
        {
            return std::filesystem::exists(std::filesystem::path(\"/tmp\"));
        }")
    check_cxx_source_compiles("${code}" FILESYSTEM_JUST_WORKS)
    if(FILESYSTEM_JUST_WORKS)
        set(CXX_STD_FILESYSTEM_EXPERIMENTAL 0)
    else()
    set(code
        "#include <experimental/filesystem>
        int main()
        {
            return std::experimental::filesystem::exists(std::experimental::filesystem::path(\"/tmp\"));
        }")
        set(saved_libs ${CMAKE_REQUIRED_LIBRARIES})
        set(CMAKE_REQUIRED_LIBRARIES ${saved_libs} "-lstdc++fs")
        check_cxx_source_compiles("${code}" FILESYSTEM_NEEDS_LIBSTDCXXFS)
        if (FILESYSTEM_NEEDS_LIBSTDCXXFS)
            set(CXX_STD_FILESYSTEM_EXPERIMENTAL 1)
            target_link_libraries(unitrace stdc++fs)
        else()
            set(CMAKE_REQUIRED_LIBRARIES ${saved_libs} "-lc++fs")
            check_cxx_source_compiles("${code}" FILESYSTEM_NEEDS_LIBCXXFS)
            if (FILESYSTEM_NEEDS_LIBCXXFS)
                set(CXX_STD_FILESYSTEM_EXPERIMENTAL 1)
                target_link_libraries(unitrace c++fs)
            else()
                message(FATAL_ERROR "C++17 filesystem support is required")
            endif()
        endif()
    endif()
    cmake_pop_check_state()
    target_compile_definitions(unitrace PRIVATE CXX_STD_FILESYSTEM_EXPERIMENTAL=${CXX_STD_FILESYSTEM_EXPERIMENTAL})
endif()

set(_use_mpi 1)

if (BUILD_WITH_MPI)
  set(_use_mpi 1)
else()
  set(_use_mpi 0)
endif()
target_compile_definitions(unitrace PRIVATE BUILD_WITH_MPI=${_use_mpi})

if(CMAKE_INSTALL_LIBDIR)
  target_compile_definitions(unitrace PRIVATE UNITRACE_INSTALL_LIBDIR="${CMAKE_INSTALL_LIBDIR}")
endif()

target_include_directories(unitrace
  PRIVATE "${CMAKE_BINARY_DIR}"
  PRIVATE "${PROJECT_SOURCE_DIR}/src"
  PRIVATE "${PROJECT_SOURCE_DIR}/src/levelzero"
  PRIVATE "${PROJECT_SOURCE_DIR}/src/utils"
  PRIVATE "${PROJECT_SOURCE_DIR}")

# IGA headers only (needed by kernel_disassembler.h, which unitrace reaches through
# ze_metrics.h). The iga64 shared library is loaded at runtime, so there is nothing to
# link: unitrace gets the fetched IGA include path via UnitraceGetIGAHeaders() above,
# and only the dlopen/pthread/rt libs remain.
if(UNIX)
  # ${CMAKE_DL_LIBS} provides dlopen()/dlsym(). unitrace uses it to load iga64;
  # unitrace_tool needs it for the Level Zero loader regardless (ze_loader.h).
  target_link_libraries(unitrace pthread ${CMAKE_DL_LIBS} rt)
  target_link_libraries(unitrace_tool ${CMAKE_DL_LIBS} rt)
else()
  # BCryptGenRandom() for the random private temporary data folder name.
  # The token/SDDL helpers used for its owner-only DACL live in advapi32,
  # which MSVC links by default.
  target_link_libraries(unitrace bcrypt)
endif()

UnitraceGetLevelZeroHeaders(unitrace ${LEVEL_ZERO_COMMIT_ID})
GetGitCommitHash(unitrace "${PROJECT_SOURCE_DIR}/scripts/get_commit_hash.py" "unitrace_commit_hash.h" get_git_commit_hash_unitrace)
GetGitCommitHash(unitrace_tool "${PROJECT_SOURCE_DIR}/scripts/get_commit_hash.py" "unitrace_tool_commit_hash.h" get_git_commit_hash_unitrace_tool)

# The fuzz targets include unitrace.cc and the collectors, so they need the generated
# headers kept.
if(UNIX AND NOT UNITRACE_BUILD_FUZZ)
  add_custom_command(TARGET unitrace POST_BUILD COMMAND "rm" "-rf" "unitrace_commit_hash.h")
  add_custom_command(TARGET unitrace_tool POST_BUILD COMMAND "rm" "-rf" "unitrace_tool_commit_hash.h")
elseif(NOT UNITRACE_BUILD_FUZZ)
  add_custom_command(TARGET unitrace POST_BUILD COMMAND "del" "unitrace_commit_hash.h")
  add_custom_command(TARGET unitrace_tool POST_BUILD COMMAND "del" "unitrace_tool_commit_hash.h")
endif()

# Clearning files only for release build, for any other build types lets skip deletion for better debuggability
string(TOLOWER "${CMAKE_BUILD_TYPE}" LOWER_CMAKE_BUILD_TYPE)
if(NOT LOWER_CMAKE_BUILD_TYPE STREQUAL "debug" AND NOT UNITRACE_BUILD_FUZZ)
  if(UNIX)
    add_custom_command(TARGET unitrace_tool POST_BUILD COMMAND "rm" "-rf" "common_header.gen")
    add_custom_command(TARGET unitrace_tool POST_BUILD COMMAND "rm" "-rf" "tracing.gen")
    add_custom_command(TARGET unitrace_tool POST_BUILD COMMAND "rm" "-rf" "tracing.gen.types")
    add_custom_command(TARGET unitrace_tool POST_BUILD COMMAND "rm" "-rf" "l0_loader.gen")
  else()
    add_custom_command(TARGET unitrace_tool POST_BUILD COMMAND "del" "common_header.gen")
    add_custom_command(TARGET unitrace_tool POST_BUILD COMMAND "del" "tracing.gen")
    add_custom_command(TARGET unitrace_tool POST_BUILD COMMAND "del" "tracing.gen.types")
    add_custom_command(TARGET unitrace_tool POST_BUILD COMMAND "del" "l0_loader.gen")
  endif()
endif()

if(UNITRACE_BUILD_FUZZ)
  add_subdirectory(test/fuzz/cpp)
endif()

configure_file(${PROJECT_SOURCE_DIR}/scripts/uniview.py ${CMAKE_BINARY_DIR}/scripts/uniview.py COPYONLY)
configure_file(${PROJECT_SOURCE_DIR}/scripts/tracemerge/mergetrace.py ${CMAKE_BINARY_DIR}/scripts/tracemerge/mergetrace.py COPYONLY)
configure_file(${PROJECT_SOURCE_DIR}/scripts/metrics/analyzeperfmetrics.py ${CMAKE_BINARY_DIR}/scripts/metrics/analyzeperfmetrics.py COPYONLY)
configure_file(${PROJECT_SOURCE_DIR}/scripts/metrics/addrasm.py ${CMAKE_BINARY_DIR}/scripts/metrics/addrasm.py COPYONLY)
configure_file(${PROJECT_SOURCE_DIR}/scripts/metrics/config/pvc/ComputeBasic.txt ${CMAKE_BINARY_DIR}/scripts/metrics/config/pvc/ComputeBasic.txt COPYONLY)
configure_file(${PROJECT_SOURCE_DIR}/scripts/metrics/config/pvc/GpuOffload.txt ${CMAKE_BINARY_DIR}/scripts/metrics/config/pvc/GpuOffload.txt COPYONLY)
configure_file(${PROJECT_SOURCE_DIR}/scripts/metrics/config/pvc/MemProfile.txt ${CMAKE_BINARY_DIR}/scripts/metrics/config/pvc/MemProfile.txt COPYONLY)
configure_file(${PROJECT_SOURCE_DIR}/scripts/metrics/config/pvc/L1ProfileReads.txt ${CMAKE_BINARY_DIR}/scripts/metrics/config/pvc/L1ProfileReads.txt COPYONLY)
configure_file(${PROJECT_SOURCE_DIR}/scripts/metrics/config/pvc/L1ProfileWrites.txt ${CMAKE_BINARY_DIR}/scripts/metrics/config/pvc/L1ProfileWrites.txt COPYONLY)
configure_file(${PROJECT_SOURCE_DIR}/scripts/metrics/config/pvc/L1ProfileSlmBankConflicts.txt ${CMAKE_BINARY_DIR}/scripts/metrics/config/pvc/L1ProfileSlmBankConflicts.txt COPYONLY)
configure_file(${PROJECT_SOURCE_DIR}/scripts/metrics/config/bmg/ComputeBasic.txt ${CMAKE_BINARY_DIR}/scripts/metrics/config/bmg/ComputeBasic.txt COPYONLY)
configure_file(${PROJECT_SOURCE_DIR}/scripts/metrics/config/bmg/MemoryProfile.txt ${CMAKE_BINARY_DIR}/scripts/metrics/config/bmg/MemoryProfile.txt COPYONLY)
configure_file(${PROJECT_SOURCE_DIR}/scripts/metrics/config/cri/ComputeBasic.txt ${CMAKE_BINARY_DIR}/scripts/metrics/config/cri/ComputeBasic.txt COPYONLY)

# Installation
# Note: CMake will ignore not relevant DESTINATION (e.g., LIBRARY DESTINATION
# for unitrace)
install(TARGETS unitrace unitrace_tool
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
                COMPONENT Unitrace_Runtime
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
                COMPONENT Unitrace_Runtime
)

install(PROGRAMS
        ${PROJECT_SOURCE_DIR}/scripts/uniview.py
        ${PROJECT_SOURCE_DIR}/scripts/tracemerge/mergetrace.py
        ${PROJECT_SOURCE_DIR}/scripts/metrics/analyzeperfmetrics.py
        ${PROJECT_SOURCE_DIR}/scripts/metrics/addrasm.py
        DESTINATION ${CMAKE_INSTALL_BINDIR}
        COMPONENT Unitrace_Scripts)

install(DIRECTORY ${PROJECT_SOURCE_DIR}/scripts/metrics/config
        DESTINATION ${CMAKE_INSTALL_SYSCONFDIR}/unitrace/metrics
        COMPONENT Unitrace_Config)

# TODO: Properly handle the directory inside bin (a little expected on Linux).
install(DIRECTORY
        ${PROJECT_SOURCE_DIR}/scripts/summary
        DESTINATION ${CMAKE_INSTALL_BINDIR}
        COMPONENT Unitrace_Scripts)

if (BUILD_WITH_MPI)
  install(TARGETS unitrace_mpi
          LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
                  COMPONENT Unitrace_Runtime
          RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
                  COMPONENT Unitrace_Runtime
  )
endif()

# License notices for the third-party code built into unitrace_tool (Perfetto
# trace protos, protobuf, Abseil, ITT API, and the Level Zero, compute-runtime, IGA and
# OpenCL API headers it compiles against): unitrace's own third-party-programs.txt (the
# PTI SDK ships the repository-root one) and the full license texts with their
# version records.
set(UNITRACE_INSTALL_DOCDIR "${CMAKE_INSTALL_DATAROOTDIR}/doc/unitrace")
# unitrace's own third-party notices, the repository's (outbound) MIT license
# (next to the notices as the SWLC notice guidelines require) and security
# policy, both from the repository root, and the secure deployment guide.
install(FILES ${PROJECT_SOURCE_DIR}/third-party-programs.txt
              ${PROJECT_SOURCE_DIR}/../../LICENSE
              ${PROJECT_SOURCE_DIR}/../../SECURITY.md
              ${PROJECT_SOURCE_DIR}/doc/secure_deployment.md
        DESTINATION ${UNITRACE_INSTALL_DOCDIR}
        COMPONENT Unitrace_Runtime)
install(DIRECTORY ${PROJECT_SOURCE_DIR}/third_party/
        DESTINATION ${UNITRACE_INSTALL_DOCDIR}/third_party
        COMPONENT Unitrace_Runtime)
# README.md, generated into the build tree so that the open-source release can
# install it without the text marked for removal, and the images and example
# files it refers to, under the same paths as in the repository. The links to
# them are made relative to the installed README.md.
include(${PROJECT_SOURCE_DIR}/cmake/OssStrip.cmake)
unitrace_oss_strip("${PROJECT_SOURCE_DIR}/README.md"
                     "${PROJECT_BINARY_DIR}/install_docs/README.md"
                     "${UNITRACE_OSS_STRIP_DOCS}"
                     /tools/unitrace/doc/images/ /tools/unitrace/examples/kmdprobes/
                     /tools/unitrace/examples/metricconfig/)
install(FILES ${PROJECT_BINARY_DIR}/install_docs/README.md
        DESTINATION ${UNITRACE_INSTALL_DOCDIR}
        COMPONENT Unitrace_Runtime)
install(DIRECTORY ${PROJECT_SOURCE_DIR}/doc/images
        DESTINATION ${UNITRACE_INSTALL_DOCDIR}/doc
        COMPONENT Unitrace_Runtime)
install(DIRECTORY ${PROJECT_SOURCE_DIR}/examples/kmdprobes
                  ${PROJECT_SOURCE_DIR}/examples/metricconfig
        DESTINATION ${UNITRACE_INSTALL_DOCDIR}/examples
        COMPONENT Unitrace_Runtime)

# The manual page: doc/unitrace.1.in with the version of src/version.h and the
# date filled in. The date follows SOURCE_DATE_EPOCH when set (reproducible builds).
if (UNITRACE_INSTALL_MAN_PAGE)
  file(STRINGS ${PROJECT_SOURCE_DIR}/src/version.h _unitrace_version_line
       REGEX "^#define UNITRACE_VERSION ")
  # file(STRINGS) does not make its input a configure dependency: without this,
  # a new version in the header would leave the page at the old one.
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
               ${PROJECT_SOURCE_DIR}/src/version.h)
  string(REGEX REPLACE ".*\"([^\"]+)\".*" "\\1" UNITRACE_VERSION "${_unitrace_version_line}")
  if (NOT UNITRACE_VERSION MATCHES "^[0-9]+\\.[0-9]+")
    message(FATAL_ERROR "UNITRACE_VERSION not found in src/version.h: '${_unitrace_version_line}'")
  endif()
  string(TIMESTAMP UNITRACE_MAN_DATE "%Y-%m-%d" UTC)
  configure_file(${PROJECT_SOURCE_DIR}/doc/unitrace.1.in
                 ${PROJECT_BINARY_DIR}/man/man1/unitrace.1 @ONLY)
  install(FILES ${PROJECT_BINARY_DIR}/man/man1/unitrace.1
          DESTINATION ${CMAKE_INSTALL_MANDIR}/man1
          COMPONENT Unitrace_Runtime)
endif()

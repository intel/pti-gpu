#==============================================================
# Copyright (C) Intel Corporation
#
# SPDX-License-Identifier: MIT
# =============================================================

# Third-party dependency versions for unitrace: the single place to read or
# change them.
#
# For each dependency:
#   - the pinned revision that is fetched when the dependency is not installed
#     (or when UNITRACE_FETCH_THIRD_PARTY is ON and nothing suitable is found);
#   - the minimum version accepted from an installed copy, where unitrace can
#     use one.
#
# Everything else (cmake/*.cmake, scripts/get_*.py, test/cpp_test) reads these
# variables; the scripts receive the revision as an argument. The license/SBOM
# records in third_party/<name>/VERSION point here instead of repeating them.
#
# To bump a dependency: change it here, rebuild from a clean build directory,
# and follow the extra steps in third_party/<name>/VERSION where there is one
# (refresh LICENSE, update third-party-programs.txt if the license changed).

include_guard(GLOBAL)

# --- Level Zero headers -- https://github.com/oneapi-src/level-zero ----------
# v1.32.0 is the first release with the stable graph API (zeGraphCreateExt and
# friends), which SYCL uses instead of the Exp one.
# Pinned by commit (immutable), not by the mutable tag: v1.32.0.
set(LEVEL_ZERO_COMMIT_ID "d3b3efbdaa27a0aef9a9812cc8fa4260557c1e7c")
set(UNITRACE_MIN_LEVEL_ZERO_VERSION 1.32.0)   # installed loader (pkg-config)

# --- IGA API headers -- https://github.com/intel/intel-graphics-compiler -----
# A revision that defines IGA_XE2 (XE_VER(2,0)), so BMG/Xe2 kernels disassemble.
set(IGA_COMMIT_ID "4ba3c2aaab4f189b143ef288bc3e75eb02ad6f82")
set(UNITRACE_MIN_IGC_VERSION 2.26.0)          # installed IGC/IGA headers

# --- compute-runtime (NEO) headers -- https://github.com/intel/compute-runtime
# Level Zero driver extensions and OpenCL tracing headers (no installed package
# provides them; UNITRACE_COMPUTE_RUNTIME_SRC_DIR can point to a source tree).
set(COMPUTE_RUNTIME_COMMIT "050536ff3b6f830199ec99cff8ffcac3d804c40a")  # release 26.31.39395.14

# --- OpenCL headers -- https://github.com/KhronosGroup/OpenCL-Headers --------
set(OPENCL_HEADERS_COMMIT "dcd5bede6859d26833cd85f0d6bbcee7382dc9b3")
set(UNITRACE_MIN_OPENCL_VERSION 3.0)          # installed OpenCL; tracing uses CL_TARGET_OPENCL_VERSION=300

# --- ITT API -- https://github.com/intel/ittapi ------------------------------
set(ITT_HASH "6ddf03848b46f78a8d2cbe596cbe1b5e2602005c")  # v3.25.1

# --- Perfetto trace protos -- https://github.com/google/perfetto -------------
# Both hashes must match PERFETTO_TAG; see third_party/perfetto/VERSION for how
# to compute them. The trace tests also pin a traceconv binary per Perfetto tag
# (test/trace_utils/perfetto_vs_json_e2e.py): add the new tag there as well.
set(PERFETTO_TAG "v56.1" CACHE STRING "google/perfetto tag for perfetto_trace.proto")
set(PERFETTO_SRC_SHA256 "e7b94164193323695a81013ee82e1678bf434fc9fbb79f03b50fe1027bc93b5b"
    CACHE STRING "sha256 of the google/perfetto source tarball at PERFETTO_TAG")
set(PERFETTO_PROTO_SHA256 "69515f6fa6c0073de20f08c7ddee1b54befa788847af956ad5f74d113340f4c3"
    CACHE STRING "Expected sha256 of perfetto_trace.proto")

# --- protobuf and Abseil -- https://github.com/protocolbuffers/protobuf -----
# protobuf and the Abseil it requires (v22+): the pair Perfetto itself builds with
# at PERFETTO_TAG (tools/install-build-deps).
set(PROTOBUF_TAG "v31.1" CACHE STRING "protobuf tag to build from source")
set(PROTOBUF_COMMIT "74211c0dfc2777318ab53c2cd2c317a2ef9012de"
    CACHE STRING "Commit PROTOBUF_TAG must resolve to")
set(ABSEIL_TAG "20250512.1" CACHE STRING "Abseil tag protobuf is built against")
set(ABSEIL_COMMIT "76bb24329e8bf5f39704eb10d21b9a80befa7c81"
    CACHE STRING "Commit ABSEIL_TAG must resolve to")
# A build directory configured before the upgrade keeps the old cached default
# tag, which would not match PROTOBUF_COMMIT (and degrade to JSON-only). Move it
# to the current pin; any other explicit tag is left as given.
if (PROTOBUF_TAG STREQUAL "v3.21.12")
  set(PROTOBUF_TAG "v31.1" CACHE STRING "protobuf tag to build from source" FORCE)
endif()
# Installed protobuf (protoc + static, position-independent libprotobuf of the same
# version; v22+ also needs its static Abseil). The generated trace code and the
# runtime always come from that one installed version, so older ones work too.
set(UNITRACE_MIN_PROTOBUF_VERSION 3.21.12)

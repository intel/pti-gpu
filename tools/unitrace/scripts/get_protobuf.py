#==============================================================
# Copyright (C) Intel Corporation
#
# SPDX-License-Identifier: MIT
# =============================================================

# Clone and build protobuf (libprotobuf + protoc) and the Abseil it depends on
# (protobuf v22+) from source into the build tree, so unitrace never depends on a
# system protobuf/Abseil install. Both install as static, -fPIC builds (no zlib)
# into <build_dir>/protobuf-install, where protobuf's CMake package finds the
# Abseil package. Skips the work when that install was built from the same pins.

import argparse
import glob
import os
import shutil
import stat
import subprocess
import sys

PROTOBUF_URL = "https://github.com/protocolbuffers/protobuf.git"
ABSEIL_URL = "https://github.com/abseil/abseil-cpp.git"
STAMP = ".unitrace-pins"


def _rmtree(path):
    """Remove a tree, including Git's read-only pack files (Windows refuses to
    delete read-only files). Raises if anything is left, so a stale checkout is
    never mistaken for a fresh one."""
    def on_error(func, failed, *_):
        os.chmod(failed, stat.S_IWRITE)
        func(failed)
    if os.path.lexists(path):
        if sys.version_info >= (3, 12):
            shutil.rmtree(path, onexc=on_error)
        else:
            shutil.rmtree(path, onerror=on_error)
    if os.path.lexists(path):
        raise OSError(f"could not remove {path}")


def _installed(install):
    protoc = os.path.join(install, "bin", "protoc.exe" if os.name == "nt" else "protoc")
    have_lib = bool(glob.glob(os.path.join(install, "lib*", "libprotobuf.*")) or
                    glob.glob(os.path.join(install, "lib*", "*protobuf*.lib")))
    have_cfg = bool(glob.glob(os.path.join(install, "lib*", "cmake", "protobuf", "protobuf-config.cmake")) and
                    glob.glob(os.path.join(install, "lib*", "cmake", "absl", "abslConfig.cmake")))
    return os.path.exists(protoc) and have_lib and have_cfg


def _read(path):
    try:
        with open(path) as f:
            return f.read()
    except OSError:
        return None


def _clone(url, tag, commit, dest):
    """Shallow clone of a tag, verified against the pinned commit."""
    if not os.path.exists(dest):
        if subprocess.call(["git", "clone", "--depth", "1", "--branch", tag, url, dest]) != 0:
            _rmtree(dest)
            return False
    if commit:
        head = subprocess.run(["git", "rev-parse", "HEAD"], cwd=dest,
                              capture_output=True, text=True).stdout.strip()
        if head != commit:
            print(f"ERROR: {url} tag {tag} is {head}, expected {commit}")
            _rmtree(dest)
            return False
    return True


def _common_cfg(args, build_type, install):
    cfg = []
    if args.generator:
        cfg += ["-G", args.generator]
        if args.make_program:
            cfg += ["-DCMAKE_MAKE_PROGRAM=" + args.make_program]
    # Third-party code: we don't fix its compiler warnings (-w / /w).
    nowarn = "/w" if os.name == "nt" else "-w"
    cfg += [
        "-Wno-dev",
        "-DCMAKE_BUILD_TYPE=" + build_type,
        "-DCMAKE_CXX_STANDARD=17",
        "-DCMAKE_POSITION_INDEPENDENT_CODE=ON",
        "-DBUILD_SHARED_LIBS=OFF",
        "-DCMAKE_INSTALL_PREFIX=" + install,
        "-DCMAKE_PREFIX_PATH=" + install,
        "-DCMAKE_C_FLAGS=" + nowarn,
        "-DCMAKE_CXX_FLAGS=" + nowarn,
    ]
    return cfg


def _build_install(src, bld, cfg):
    # Only reached when the install is missing or from other pins: configure
    # from scratch, so a cache from an earlier attempt cannot carry over.
    _rmtree(bld)
    if subprocess.call(["cmake", "-S", src, "-B", bld] + cfg) != 0:
        return False
    jobs = str(os.cpu_count() or 1)
    return subprocess.call(["cmake", "--build", bld, "--target", "install", "-j", jobs]) == 0


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("build_dir")
    p.add_argument("tag", help="protobuf tag, e.g. v31.1")
    # Match the parent's generator; on Windows this keeps Ninja
    p.add_argument("generator", nargs="?", default="")
    p.add_argument("make_program", nargs="?", default="")
    p.add_argument("build_type", nargs="?", default="")
    p.add_argument("--protobuf-commit", default="")
    p.add_argument("--abseil-tag", required=True, help="Abseil tag, e.g. 20250512.1")
    p.add_argument("--abseil-commit", default="")
    args = p.parse_args()

    protobuf_src = os.path.join(args.build_dir, "protobuf")
    abseil_src = os.path.join(args.build_dir, "abseil-cpp")
    install = os.path.join(args.build_dir, "protobuf-install")
    pins = (f"protobuf {args.tag} {args.protobuf_commit}\n"
            f"abseil {args.abseil_tag} {args.abseil_commit}\n")

    # Skip only if a COMPLETE install built from the same pins is present.
    if _installed(install) and _read(os.path.join(install, STAMP)) == pins:
        return 0
    # Otherwise start clean: a partial install, or one (and its sources) from
    # other pins, must not be reused.
    _rmtree(install)
    for src in (protobuf_src, abseil_src):
        if _read(os.path.join(src, STAMP)) != pins:
            _rmtree(src)

    if not _clone(ABSEIL_URL, args.abseil_tag, args.abseil_commit, abseil_src):
        return 1
    if not _clone(PROTOBUF_URL, args.tag, args.protobuf_commit, protobuf_src):
        return 1
    for src in (protobuf_src, abseil_src):
        with open(os.path.join(src, STAMP), "w") as f:
            f.write(pins)

    # Follow the parent's build type so the MSVC runtime matches; default Debug on
    # Windows (unitrace's no-build-type default is /MDd), Release elsewhere.
    build_type = args.build_type or ("Debug" if os.name == "nt" else "Release")

    # 1. Abseil (installed first, so protobuf finds it as a package)
    cfg = _common_cfg(args, build_type, install) + [
        "-DABSL_PROPAGATE_CXX_STD=ON",
        "-DABSL_BUILD_TESTING=OFF",
        "-DABSL_ENABLE_INSTALL=ON",
    ]
    if os.name == "nt":
        # Dynamic CRT, matching unitrace and protobuf below.
        cfg += ["-DABSL_MSVC_STATIC_RUNTIME=OFF"]
    if not _build_install(abseil_src, os.path.join(abseil_src, "build"), cfg):
        return 1

    # 2. protobuf against that Abseil
    cfg = _common_cfg(args, build_type, install) + [
        "-Dprotobuf_ABSL_PROVIDER=package",
        "-Dprotobuf_BUILD_TESTS=OFF",
        "-Dprotobuf_BUILD_SHARED_LIBS=OFF",
        "-Dprotobuf_WITH_ZLIB=OFF",
        "-Dprotobuf_INSTALL=ON",
        "-Dprotobuf_DEBUG_POSTFIX=",
    ]
    if os.name == "nt":
        # Dynamic CRT (not protobuf's default /MT) so the lib links into unitrace.
        cfg += ["-Dprotobuf_MSVC_STATIC_RUNTIME=OFF"]
        # Build version.rc without passing compiler flags (/bigobj etc.) to
        # rc.exe, which rejects them (RC1106). Redefine the RC command to drop
        # <FLAGS>, keeping only <DEFINES>. protobuf does this itself but only for
        # cl.exe, not icx.
        cfg += ["-DCMAKE_RC_COMPILE_OBJECT="
                "<CMAKE_RC_COMPILER> /l0x409 <DEFINES> /fo<OBJECT> <SOURCE>"]
    if not _build_install(protobuf_src, os.path.join(protobuf_src, "build"), cfg):
        return 1

    # Confirm the install is actually complete before stamping it.
    if not _installed(install):
        return 1
    with open(os.path.join(install, STAMP), "w") as f:
        f.write(pins)
    return 0


if __name__ == "__main__":
    sys.exit(main())

# ==============================================================
# Copyright (C) Intel Corporation
#
# SPDX-License-Identifier: MIT
# =============================================================

"""Security behavior checks; run after building/installing the cpp_test workloads."""

import argparse
import ctypes
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import time
import uuid


WINDOWS = sys.platform == "win32"
EXE = ".exe" if WINDOWS else ""
ROOT = Path(__file__).resolve().parents[1]


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def run(command, **kwargs):
    return subprocess.run([str(arg) for arg in command], capture_output=True,
                          text=True, timeout=60, **kwargs)


def succeeded(result):
    require(result.returncode == 0, result.stdout + result.stderr)
    require("[ERROR]" not in result.stderr, result.stderr)


def check_permissions(tool, bins, root):
    workload = bins / "ze_gemm" / ("ze_gemm" + EXE)
    require(workload.is_file(), f"missing workload: {workload}")
    for mask in (0o022, 0o000):
        output = root / f"permissions-{mask:o}"
        result = run([tool, "--host-timing", "--metric-query", "--chrome-device-logging",
                      "--output-format", "json", "--result-dir", output,
                      workload, "64", "1"], umask=mask)
        succeeded(result)
        require("Results are CORRECT" in result.stdout, result.stdout)
        files = [path for path in output.rglob("*") if path.is_file()]
        for pattern in ("chrome_trace.json", "host_timing.txt", "metrics/*.csv"):
            matches = list(output.glob("*/" + pattern))
            require(matches and all(path.stat().st_size for path in matches),
                    f"missing/nonempty output required for {pattern}: {files}")
        for path in [output, *output.rglob("*")]:
            info = path.lstat()
            require(not stat.S_ISLNK(info.st_mode), f"unexpected symlink: {path}")
            expected = 0o700 if path.is_dir() else 0o600
            require(info.st_uid == os.geteuid(), f"wrong owner: {path}")
            require(stat.S_IMODE(info.st_mode) == expected,
                    f"{path}: mode {stat.S_IMODE(info.st_mode):o}, expected {expected:o}")


def untrusted_owner():
    """A uid/gid other than ours to own attacker symlinks; needs root (CI runs as root)."""
    if os.geteuid() != 0:
        return None
    import pwd
    for name in ("nobody", "daemon"):
        try:
            entry = pwd.getpwnam(name)
            return entry.pw_uid, entry.pw_gid
        except KeyError:
            continue
    return None


def refused(result, what):
    require(result.returncode != 0 and "symbolic link owned by another user" in result.stderr,
            f"{what} was not refused as an untrusted symlink:\n{result.stdout}{result.stderr}")


def check_symlinks(probe, root):
    # Policy under test (utils/unilogger.h, SymlinkPolicy): a symbolic link owned
    # by the invoking user or root is followed; one owned by anyone else is
    # refused; a component the logger creates is never a link.
    normal = root / "normal.txt"
    succeeded(run([probe, "--log", normal]))
    require(normal.read_text() == "security probe\n", "positive logger control")

    # Trusted (own) links are followed: symlinked home directories and
    # /dev/stdout-style outputs keep working.
    trusted_dir = root / "trusted"
    trusted_dir.mkdir()
    trusted_link = root / "trusted-link"
    trusted_link.symlink_to(trusted_dir, target_is_directory=True)
    succeeded(run([probe, "--log", trusted_link / "through-link.txt"]))
    require((trusted_dir / "through-link.txt").read_text() == "security probe\n",
            "own symlinked directory was not followed")
    succeeded(run([probe, "--directory", trusted_link / "new-output"], umask=0))
    require(stat.S_IMODE((trusted_dir / "new-output").stat().st_mode) == 0o700,
            "directory created through an own symlink is not private")

    # Fresh directories are private whatever the umask.
    nested = root / "new" / "nested"
    succeeded(run([probe, "--directory", nested], umask=0))
    require(stat.S_IMODE(nested.stat().st_mode) == 0o700 and
            stat.S_IMODE(nested.parent.stat().st_mode) == 0o700, "new directories are not private")

    # Fork: independent buffers, private child output.
    parent, child = root / "parent.txt", root / "child.txt"
    succeeded(run([probe, "--fork-log", parent, child]))
    require(parent.read_text() == "parent\n" and child.read_text() == "child\n",
            "fork duplicated buffered output or mixed parent/child logs")
    require(stat.S_IMODE(child.stat().st_mode) == 0o600, "forked output is not private")

    # Untrusted links: planted by another user where the tool writes.
    owner = untrusted_owner()
    if owner is None:
        print("[SKIPPED] security: symlinks (untrusted-owner cases need root)", flush=True)
        return
    protected = root / "protected"
    protected.mkdir()
    victim = protected / "victim.txt"
    victim.write_text("unchanged\n")
    victim.chmod(0o640)
    initial = victim.stat()
    link = root / "file-link"
    link.symlink_to(victim)
    directory_link = root / "directory-link"
    directory_link.symlink_to(protected, target_is_directory=True)
    dangling = root / "dangling-link"
    missing = protected / "must-not-be-created.txt"
    dangling.symlink_to(missing)
    for path in (link, directory_link, dangling):
        os.lchown(path, *owner)
    for path in (link, directory_link / victim.name, dangling):
        refused(run([probe, "--log", path]), f"--log {path}")
        require(victim.read_text() == "unchanged\n", "symlink destination was overwritten")
        require(victim.stat().st_ino == initial.st_ino and
                victim.stat().st_mode == initial.st_mode, "destination metadata changed")
        require(not missing.exists(), "dangling symlink destination was created")
        require(link.is_symlink() and directory_link.is_symlink() and dangling.is_symlink(),
                "a refused symlink was removed")
    refused(run([probe, "--directory", directory_link / "new-output"]), "--directory through an untrusted link")
    require(not (protected / "new-output").exists(), "directory created through an untrusted symlink")
    refused(run([probe, "--fork-log", parent, link]), "forked logger through an untrusted link")
    require(victim.read_text() == "unchanged\n", "forked logger overwrote the symlink destination")


def matching_processes(probe, target):
    result = run([probe, "--processes", target.resolve()])
    succeeded(result)
    return [int(line) for line in result.stdout.splitlines() if line.strip()]


def cleanup_target(probe, target):
    # Only PIDs whose full executable path matches this test's unique copy.
    for pid in matching_processes(probe, target):
        subprocess.run(["taskkill", "/PID", str(pid), "/F"], capture_output=True,
                       text=True, timeout=15, check=True)


class WindowsCase:
    """A scenario sandbox: a uniquely named copy of the probe as the target, a
    private TEMP and the decoy marker, cleaned up (processes included) on exit."""

    def __init__(self, bins, root, scenario):
        self.probe = bins / "security" / "security_probe.exe"
        self.decoy = bins / "security" / "security_decoy.dll"
        self.case = root / scenario
        self.case.mkdir()
        self.target = self.case / ("target_" + uuid.uuid4().hex + ".exe")
        shutil.copy2(self.probe, self.target)
        self.env = os.environ.copy()
        temp = self.case / "temp"
        temp.mkdir()
        self.temp = temp
        self.env.update(TEMP=str(temp), TMP=str(temp))
        self.marker = self.case / "decoy-loaded"
        self.env["UNITRACE_TEST_DECOY_MARKER"] = str(self.marker)

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        cleanup_target(self.probe, self.target)


def check_windows_acl(tool, c):
    names = set()
    for _ in range(2):
        result = run([tool, "--metric-query", c.target, "--inspect-temp"], env=c.env, cwd=c.case)
        # This CPU-only probe checks the ACL, not metric output; no query records are produced.
        require(result.returncode == 0, result.stdout + result.stderr)
        require("PROBE_OK" in result.stdout, result.stdout + result.stderr)
        paths = re.findall(r"^DATA_DIR=(.+)$", result.stdout, re.MULTILINE)
        require(len(paths) == 1, result.stdout)
        path = Path(paths[0].strip())
        require(path.parent == c.temp and re.fullmatch(r"\.data\.[0-9a-f]{24}", path.name),
                f"unexpected temporary-directory location/name: {path}")
        require(not path.exists(), f"temporary directory was not removed: {path}")
        names.add(path.name)
    require(len(names) == 2, "temporary-directory name was reused")


def check_dll_loading(tool, c):
    require(c.decoy.is_file(), f"missing decoy DLL: {c.decoy}")
    planted = c.case / "planted"
    relative = planted / "relative"
    relative.mkdir(parents=True)
    library_name = "vtl_test_" + uuid.uuid4().hex + ".dll"
    for directory in (planted, relative):
        shutil.copy2(c.decoy, directory / "unitrace_tool.dll")
        shutil.copy2(c.decoy, directory / library_name)
    c.env["PATH"] = ".;relative;" + c.env.get("PATH", "")
    # Positive control: the decoy loads when named by full path.
    result = run([c.probe, "--load-library", planted / library_name], env=c.env, cwd=c.case)
    succeeded(result)
    require(c.marker.read_text() == "decoy loaded", "decoy positive control failed")
    c.marker.unlink()
    # A bare name is not searched in the working directory or a relative PATH entry.
    result = run([c.probe, "--load-library", library_name], env=c.env, cwd=planted)
    require(result.returncode != 0 and "[ERROR]" in result.stderr and not c.marker.exists(),
            "LibraryLoader searched the working directory or a relative PATH entry")
    # The launcher injects the installed collector, not the planted one.
    result = run([tool, c.target, "--inspect-library"], env=c.env, cwd=planted)
    succeeded(result)
    require("PROBE_OK" in result.stdout, result.stdout + result.stderr)
    loaded = re.findall(r"^LOADED_COLLECTOR=(.+)$", result.stdout, re.MULTILINE)
    require(len(loaded) == 1 and
            os.path.samefile(loaded[0].strip(), tool.parent / "unitrace_tool.dll"),
            f"wrong collector loaded: {loaded}")
    require(not c.marker.exists(), "decoy DLL was loaded")
    # An installation without the collector does not fall back to a bare name.
    incomplete = c.case / "incomplete" / "bin"
    incomplete.mkdir(parents=True)
    copied = incomplete / tool.name
    shutil.copy2(tool, copied)
    result = run([copied, c.target, "--inspect-library"], env=c.env, cwd=planted)
    require(result.returncode != 0 and "Installation is incomplete" in result.stderr,
            result.stdout + result.stderr)
    require(not c.marker.exists() and "PROBE_OK" not in result.stdout,
            "missing installed collector fell back to the planted DLL")


def check_injection_cleanup(tool, c):
    broken = c.case / "broken"
    broken.mkdir()
    copied = broken / tool.name
    shutil.copy2(tool, copied)
    (broken / "unitrace_tool.dll").write_bytes(b"not a loadable PE image\n")
    result = run([copied, c.target, "--inspect-library"], env=c.env, cwd=c.case)
    require(result.returncode == 1 and "Initialization thread failed" in result.stderr
            and "Failed to initialize the tool" in result.stderr,
            result.stdout + result.stderr)
    require("PROBE_OK" not in result.stdout, "target ran after injection failure")
    deadline = time.monotonic() + 5
    remaining = matching_processes(c.probe, c.target)
    while remaining and time.monotonic() < deadline:
        time.sleep(0.1)
        remaining = matching_processes(c.probe, c.target)
    require(not remaining, f"target left running/suspended after injection failure: {remaining}")


WINDOWS_CHECKS = {"windows-acl": check_windows_acl, "dll-loading": check_dll_loading,
                  "injection-cleanup": check_injection_cleanup}


def check_windows(tool, bins, root, scenario):
    with WindowsCase(bins, root, scenario) as case:
        WINDOWS_CHECKS[scenario](tool, case)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--unitrace", type=Path, default=ROOT / "build" / ("unitrace" + EXE))
    parser.add_argument("--bin-dir", type=Path, default=ROOT / "build" / "test" / "bin")
    parser.add_argument("--scenario", action="append", choices=[
        "permissions", "symlinks", "windows-acl", "dll-loading", "injection-cleanup"])
    args = parser.parse_args()
    cases = (["windows-acl", "dll-loading", "injection-cleanup"] if WINDOWS
             else ["permissions", "symlinks"])
    selected = args.scenario or cases
    if any(case not in cases for case in selected):
        parser.error("selected scenario is not supported on this platform")
    tool, bins = args.unitrace.resolve(), args.bin_dir.resolve()
    probe = bins / "security" / ("security_probe" + EXE)
    require(probe.is_file(), f"missing security probe: {probe}")
    if selected != ["symlinks"]:
        require(tool.is_file(), f"missing unitrace: {tool}")
    with tempfile.TemporaryDirectory(prefix="vtl-security-") as directory:
        # The Windows launcher currently concatenates target arguments without
        # quoting, so a path with spaces must be shortened (8.3 names). Remove
        # this block once the launcher quotes target arguments.
        if WINDOWS and " " in directory:
            short = ctypes.create_unicode_buffer(32768)
            kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
            kernel32.GetShortPathNameW.argtypes = [ctypes.c_wchar_p, ctypes.c_wchar_p, ctypes.c_uint32]
            kernel32.GetShortPathNameW.restype = ctypes.c_uint32
            length = kernel32.GetShortPathNameW(directory, short, len(short))
            require(0 < length < len(short) and " " not in short.value,
                    "a space-free temporary path is required by the launcher (8.3 names are "
                    "disabled on this volume; set TEMP to a space-free directory)")
            directory = short.value
        root = Path(directory)
        failures = []
        for case in selected:
            try:
                if case == "permissions":
                    check_permissions(tool, bins, root)
                elif case == "symlinks":
                    check_symlinks(probe, root)
                else:
                    check_windows(tool, bins, root, case)
                print(f"[PASSED] security: {case}", flush=True)
            except (AssertionError, OSError, subprocess.SubprocessError) as error:
                failures.append(case)
                print(f"[FAILED] security: {case}: {error}", file=sys.stderr, flush=True)
        return int(bool(failures))


if __name__ == "__main__":
    sys.exit(main())

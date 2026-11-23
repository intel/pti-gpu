# Secure deployment and configuration

unitrace is a developer tool: it launches an application you choose, loads a
collector library into that application's process, and writes the trace and
metric data it gathers to files you choose. This page describes the security
properties of that design, the defaults, and the settings that widen the
tool's reach so you can decide when to enable them. For reporting a
vulnerability see `SECURITY.md` in the repository root or the installed documentation directory.

## Trust model

* **Runs with the user's privileges.** unitrace needs no elevated rights for
  API tracing, device timing and host timing. It never installs a service,
  daemon or driver and, on a normal exit, leaves nothing behind but the
  output files you asked for. After an abnormal termination a session
  control segment (`/dev/shm/uctrl…`) or the Windows temporary data folder
  can remain; both are detected and reported on the next run.
* **The profiled application is the trust boundary.** The collector
  (`libunitrace_tool.so` / `unitrace_tool.dll`) runs inside the target
  process with that process's rights, and the target can see everything the
  collector does. Profile applications you trust, the same way you would run
  them under a debugger.
* **No network access by default.** The tool and the collector open no
  sockets. The optional analysis scripts that serve a web view bind to
  `localhost` only (see below).
* **Hardened binaries.** Release builds use the standard compiler and linker
  mitigations (stack protector, CET, FORTIFY, NX, PIE/ASLR, RELRO; `/GS`,
  `/guard:cf`, DEP, ASLR on Windows). To check a build, use
  `scripts/check_hardening.sh` on Linux or inspect the Windows DLL
  characteristics with `dumpbin`. The tool works unchanged under ASLR, with
  disk encryption and inside application sandboxes that allow `LD_PRELOAD` /
  DLL injection into the target.

## Secure defaults

| Area | Default | Notes |
|---|---|---|
| Privileges | user mode | Only OS kernel tracing (`--chrome-kmd-logging`, Linux) requires root; the tool refuses it otherwise. |
| Output directory / files | `0700` dirs, `0600` files (owner only) on Linux | Applied to the directories the tool creates and to the trace, timing, summary and metric files it opens through its logger; a few auxiliary files (kernel binaries, metric streams) are created with the process umask. On Windows this maps only to the read-only attribute, not a DACL. Pre-existing directories you point it at are left as they are. **Run with `umask 077` (or `027` for group sharing) and write to a directory only you can read** if other users share the host. |
| Windows temp data folder | random name, owner-only DACL | Replaces the predictable PID-based name; a pre-existing directory is never adopted — a colliding name is replaced by a fresh random one, and the run fails if no unique name is found. On a volume without ACL support (FAT/exFAT) the tool warns and continues with a non-private folder — point `%TEMP%` at an NTFS volume for private metric data. |
| Session control channel (`--session`) | owner-only shared memory, per-user name | Other users on the host cannot pause, resume or stop your run. On Linux the segment is created `0600` and an existing one is mapped only if it is owned by you and not group/world accessible (a stale segment from an older build, or one another user pre-created under your name, is rejected). On Windows the mapping relies on the creator's default DACL and the per-session `Local\` namespace. The launcher and the profiled application must run as the same user for session control; a target that drops privileges cannot attach. |
| Collector loading (Windows) | fully qualified path only | The collector is injected into the target by full path; a missing collector aborts the launch instead of falling back to a bare name. The collector's own in-process loads (`iga64.dll`, `ze_loader.dll`) use System32 / the application directory first and otherwise only absolute `%PATH%` entries. The target's `LoadLibrary` still resolves the collector's *dependent* DLLs by the target's search rules, so keep `%PATH%` free of user-writable directories on shared machines. |
| Collector loading (Linux) | installed path, `LD_PRELOAD` | The collector is preloaded by the path it was installed to; if neither install location exists the bare library name is used and resolved through `LD_LIBRARY_PATH`. Install under a prefix only an administrator can write to. |
| Path components from the target | sanitized | Application name and MPI rank taken from the target (`/proc/self/comm`, `PMI_RANK`, …) are reduced to `[A-Za-z0-9._-]` before use in file names. |
| Debug / verbose output | off | `--verbose`, call logging and kernel logging are opt-in per run. |
| Metric collection | off | Hardware metrics need an explicit `--metric-query`, `--metric-sampling` or `--stall-sampling` and, on Linux, the sysctl below. |
| Web viewers | off; `localhost` when started | See *Analysis scripts*. |

## Settings that widen the attack surface

Enable these only for the run that needs them.

* **GPU metrics on Linux** require `dev.i915.perf_stream_paranoid=0` or
  `dev.xe.observation_paranoid=0`. This lets any user on the host read GPU
  performance counters of any process. Set it only on development machines,
  and reset it afterwards; do not bake it into production images.
* **OS kernel tracing** (`--chrome-kmd-logging`) runs the collector as root.
  Use a dedicated development machine.
* **`--session` / `--start-paused` / `--pause` / `--resume` / `--stop`** create
  a shared-memory control channel. It is owner-only and per-user; on a shared
  host still prefer short-lived sessions.
* **Writing output to a shared location** (`--output-dir-path`, `--result-dir`,
  `-o`): traces contain kernel names, API arguments, file paths and host
  names of the profiled run. Treat them like logs of the application.

## Analysis scripts

The Python scripts in `bin/` (`analyzeperfmetrics.py`, `perfdashboard.py`,
`uniview.py`, …) read the tool's output files and render reports.

* The metrics server (`analyzeperfmetrics.py` with a web view) and the Bokeh
  dashboard bind to **`localhost`** only and never to all interfaces. To view
  from another machine, tunnel the port (e.g. `ssh -L 8000:localhost:8000`)
  rather than changing the bind address.
* `--https` is provided for backward compatibility only; the generated
  certificate is self-signed for `localhost`. Do not expose either server to
  an untrusted network.
* The scripts process only files produced by unitrace from applications you
  profiled. They are not designed to parse untrusted input from third parties.

## Installation layout

| Path (relative to the install prefix) | Contents |
|---|---|
| `bin/unitrace`, `lib/libunitrace_tool.so` (`bin/unitrace_tool.dll`) | the tool and the collector |
| `lib/libunitrace_mpi.so` | MPI interceptor (Linux, when built with MPI) |
| `bin/*.py` | analysis scripts |
| `etc/unitrace/metrics/` | metric group definitions |
| `share/doc/unitrace/` | `LICENSE`, `SECURITY.md`, this document, `third-party-programs.txt` and the bundled third-party licenses |

Install under a prefix writable only by an administrator so the collector
the tool injects cannot be replaced by another user. Nothing in the layout
needs to be world-writable at run time; the tool writes only to the output
location you choose and to a private temporary directory.

## Dependencies

Third-party components are built from pinned upstream commits and listed, with
their licenses, in `third-party-programs.txt`. Level Zero, OpenCL and the GPU
runtime are loaded from the system installation at run time and are not
bundled; keep them updated through your distribution or the oneAPI installer.

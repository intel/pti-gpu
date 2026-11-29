# Input validation and error handling

This document records where unitrace accepts data from outside its own
process, how each input is validated, and how errors are reported. It is the
reference for reviewing changes that add an input or an error path; the
fuzzing harnesses under `test/fuzz/` are the executable counterpart.

## External interfaces

unitrace has no network interface and no IPC that accepts commands from
other users. Its inputs are:

| # | Interface | Source | Where it is consumed |
|---|---|---|---|
| 1 | Command line | the invoking user | `unitrace.cc` option table and `cli::ParseArgs` |
| 2 | Environment variables `UNITRACE_*` | set by the launcher for the collector; the profiled application can read and alter them | collector (`tracer.cc`, `ze_collector.h`, `cl_collector.h`, `utils_host.h`, `utils_ze.h`) |
| 3 | Metric configuration files (`--metric-config`, `--kernel-metrics-config`) | the invoking user | `config_node.h` parser, `metric_config_validator.h` |
| 4 | Kernel filter lists (`--include-kernels`, `--exclude-kernels`, `--*-kernels-file`) | the invoking user | `unitrace.cc`, kernel filter in the collector |
| 5 | The profiled application's binary and modules | the target | `elf64_reader.h` (symbol and line tables for kernel source correlation), `source_capture.h` (the files the line tables name, with `--capture-source`) |
| 6 | Process identity used in output names: `/proc/self/comm`, `PMI_RANK` / `PMIX_RANK` | the target and the MPI launcher | `logger_factory.cc` |
| 7 | Session control block (`--session`, `--pause/--resume/--stop`) | the same user, via owner-only shared memory | `unicontrol.h`, `shared_memory.h` |
| 8 | The tool's own intermediate files (`.kprops`, `.ktime`, `.metrics`) | written by the collector, read back by the launcher | `ze_metrics.h`, `logger_factory.cc` |
| 9 | Trace and metric files consumed by the analysis scripts | files produced by 1–8 | `scripts/*.py` |

## Validation per interface

1. **Command line.** Every option is declared once in the option table
   (`cli_options.h`). Two kinds of information live there and must not be
   confused: the per-option `validate_` callback, which `cli::ParseArgs`
   runs before the option takes effect, and the *schema-only* modifiers
   (`PathFile`, `PathDir`, `ChoicesFrom`, `Conflicts`, `Requires`), which
   are emitted to the JSON schema for a launcher UI and are **not** read by
   the parser. Checks that need several options together run in
   `FinalizeParse`. A path option may therefore name a file that does not
   exist yet (e.g. `--output`); existence is checked where the file is used.
   Numeric options that go through the `utils_host.h` helpers (`ToInt`,
   `ToUint32`) never throw, require the whole token to be consumed and
   reject values that do not fit the type; the caller applies the
   option-specific range. `fuzz_cli_args` and `fuzz_env_numbers` exercise
   these paths.
2. **Environment variables.** The collector treats them as untrusted because
   the profiled process can change them. Most numeric values use the strict
   helpers (`ParseDeviceIndex`, `ParseChromeEventBufferSize`,
   `ParseTimestampResyncInterval`, `VTUNE_LITE_TeardownOnSignal` via `ToInt`)
   and fall back to the documented
   default, or report an error, on any failure. Exception:
   `UNITRACE_SamplingInterval` is parsed with `std::stod` inside `try`, so a
   trailing suffix is accepted and ignored. Path values
   (`UNITRACE_LogFilename`, `UNITRACE_TraceOutputDir`, the metric and
   filter files) are opened as given; they are not confined to the private
   data directory, which is why the launcher and the collector must run as
   the same user (see `doc/secure_deployment.md`).
3. **Metric configuration.** `config_node.h` is a strict parser: numbers must
   consume the whole token (`std::stoull` / `std::stoi` with position check
   inside `try`), every syntax error produces a message naming the key and
   returns failure rather than a partially built tree, and
   `metric_config_validator.h` checks the tree against the file format
   (allowed attributes and values) before the application starts; whether
   the named groups and programmables exist is checked again when the metric
   groups are created on the device. Covered by the `metric_config_parser`
   test (the fuzz harnesses `fuzz_metric_query`, `fuzz_metric_samples`,
   `fuzz_sample_lists` and `fuzz_stall_sampling` exercise the binary
   intermediate files and the device/rank list parser, not this text
   parser -- a `ConfigNode` fuzz target is an open item).
4. **Kernel filters.** Inline lists and file lines share one syntax
   (`ParseFilterList`): comma-separated entries, with quoting for an entry
   that contains a comma, so an unquoted `foo,bar` line is two filters.
   Each filter is matched as a **substring** of the demangled kernel name.
   The file is opened as given and read as text. Covered by
   `fuzz_kernel_filter`.
5. **Target binaries.** `elf64_reader.h` works on an in-memory buffer
   through a cursor that checks every read against the buffer size, bounds
   LEB128 decoding, and reports failure through a sticky flag instead of
   exceptions. The header and section table are validated; an
   out-of-range section payload becomes an empty view (and that section is
   unusable) rather than failing the whole read, and overlapping in-bounds
   payloads are accepted. A module whose header or tables are malformed
   loses source correlation for that module only. Covered by `fuzz_elf64`.
   With `--capture-source` the file names in a module's line tables are
   also used to copy the sources beside the report (`source_capture.h`).
   A name is only ever opened for reading, non-blocking, and the open
   handle itself must be a regular file, so a device or a FIFO is never
   read even if swapped in after the name was checked. The read stops at
   16 MiB whatever size the file reports. The copy is named after the
   file's canonical path (symbolic links, `.` and `..` resolved by the
   OS): its file and parent folder, more folders only to tell two files
   apart, compared without case, and a number when the folders run out.
   The manifest's name is reserved. So no name can place a copy outside
   `src/` or over `sources.json`, and no two files share a copy. Copies and the manifest are written through
   `UniLogger::OpenPrivateFile`, the same symbolic-link policy as the
   reports, so a link planted in a shared output directory is refused
   rather than followed. A network path (`\\host\share`) is refused on
   Windows, since testing whether it exists would log in to that host.
   Covered by `source_capture_test`.
6. **Target-provided names.** `SanitizePathComponent()` reduces the
   application name and rank to `[A-Za-z0-9._-]`, replaces everything else
   with `_`, and rejects `.` and `..`, so a target cannot steer output into
   another directory. The original name is still recorded unchanged inside
   the trace. Kernel names are also written unchanged into the
   `metrics_*.csv` files (`WriteOutInstanceHeader`), so a kernel whose name
   starts with `=`, `+`, `-` or `@` would be interpreted as a formula by a
   spreadsheet that imports the file; treat the output of an untrusted
   application accordingly (see "profile applications you trust" in
   `doc/secure_deployment.md`).
7. **Session control.** The shared-memory segment has a per-user name. On
   Linux it is created owner-only and an existing segment is mapped only if
   it is owned by the user with no group/other bits (see
   `doc/secure_deployment.md`); on Windows the mapping uses the creator's
   default DACL. The control block is a fixed-size struct: `state_` is a
   plain enumeration written by one side and polled by the other, and
   `resume_epoch_` is atomic. Unknown state values are ignored.
8. **Intermediate files.** Written and read by the same user in the private
   data directory, so they are trusted input; the readers are robust rather
   than strict. The `.kprops`/`.ktime` readers check the record shape (four
   lines, field count) and drop incomplete records, but parse numbers with
   `strtoull`/`strtol` without end-pointer checks, so a malformed number
   yields 0 or an accepted prefix. The KMD trace and JSON readers validate
   their fields. Covered by `fuzz_kernel_props`, `fuzz_kmd_trace`,
   `fuzz_trace_json` (crash/hang coverage, not value validation).
9. **Analysis scripts.** Operate on the tool's own output. CSV is read with
   the standard library parser; JSON is loaded with the standard library
   parser and missing or wrongly typed keys fail the operation with a message.
   The scripts read the CSV files; they do not produce spreadsheet-bound
   output. The
   metrics server and the dashboard bind to `localhost` only. Covered by
   `fuzz_analyzeperfmetrics`, `fuzz_categorize`, `fuzz_mergetrace`,
   `fuzz_metrics_server`, `fuzz_perfdashboard_upload`, `fuzz_roofline_csv`,
   `fuzz_summary`.

## Error handling

* **No silent failure at the tool boundary.** Every error that prevents the
  launcher from completing prints `[ERROR] <reason>` to stderr and exits
  non-zero, including command-line errors, a missing or unloadable
  collector, failure to create the private data directory, failure to
  launch the target, and (Windows) failure to inject the collector -- in
  that case the still-suspended target is terminated rather than left
  behind. On Windows the collector confirms its initialization through an
  event the launcher waits on, so an injected library that fails to
  initialize is detected. On Linux the collector is loaded by the dynamic
  loader via `LD_PRELOAD`; a library that cannot be preloaded is reported
  by `ld.so` on stderr ("cannot be preloaded ... ignored") but the
  application runs without it and the run ends with the application's
  exit status -- the launcher itself does not detect this case. Known
  exception: in the Linux metric and KMD-tracing modes the parent waits for
  the child with `waitpid(..., nullptr, ...)` and does not propagate the
  child's exit status, so a target that fails after launch can still end
  the run with status 0 -- an open item.
* **Collector failures are reported, and fatal ones stop the run.** If
  Level Zero cannot be initialized the collector reports it and the run
  fails. If an optional capability cannot be set up -- a metric streamer
  that cannot be opened (`[WARNING] ...`, with the paranoid-setting remedy),
  a collector that cannot be created -- the tool reports it and continues
  without that capability rather than failing the profiled application.
  The output then lacks that data, which the warning says.
* **Errors are checked before results are used.** Level Zero and OpenCL
  return codes are checked wherever the result is consumed; a failure in an
  optional feature disables that feature with a message rather than
  aborting collection. Return values of release/teardown calls whose
  failure has no consequence for the data (e.g. `clReleaseDevice`, a final
  `zeCommandListHostSynchronize` before destruction) are intentionally not
  checked. Internal invariants use `UNITRACE_ASSERT`, which reports file,
  line and function and terminates, so an inconsistent state is never
  carried forward.
* **Messages do not disclose internals.** Error text names the operation,
  the user-supplied value or path and the OS/driver error string. It does
  not print pointers, memory contents or stack addresses. (Trace files, by
  design, do contain API arguments including handles; they are written
  owner-only — see `doc/secure_deployment.md`.)
* **Security controls fail closed, with documented exceptions.** On
  Windows the collector is not injected unless its path is fully qualified,
  and the private temp directory never adopts a pre-existing directory: a
  colliding name is replaced by a fresh random one and the run fails if no
  unique name is found; on a
  volume without ACL support the tool warns and continues. On Linux the
  collector is preloaded by its installed path, with a bare-name
  `LD_LIBRARY_PATH` fallback if neither install location exists. A named
  session (`--session`) reopens its existing control segment after the
  ownership check; the unnamed metric-control segments are always recreated.

## Open items

* Propagate the child's exit status in the Linux metric/KMD launch paths.
* Add a fuzz target for the metric configuration text parser (`ConfigNode`).
* End-pointer checks in the `.kprops`/`.ktime` numeric fields (low value:
  same-user input).

## Keeping this current

A change that adds a command-line option, an environment variable, a file
format the tool reads, or a new error path should update the table above
and, where the input is parsed, add or extend a harness in `test/fuzz/`.

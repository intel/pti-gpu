#==============================================================
# Copyright (C) Intel Corporation
#
# SPDX-License-Identifier: MIT
# =============================================================

# Checks the chrome trace of a ze_graph_api run with repeated graph executions
# (or, with --eager, repeated direct appends of the same commands):
# every execution of every round must produce its own device records, with a
# positive duration for each kernel and no overlap on any device engine (the
# graph is a chain of dependent commands, so nothing may run concurrently).
# Usage (from run_test.py -e): check_graph_replays.py <output files> --cmd <vtune-lite command line>

import argparse
import json
import os
import sys
from collections import Counter, defaultdict

# Chrome timestamps are microseconds since the epoch stored as doubles, whose
# resolution at that magnitude is 0.25 us; each interval end point may be off by
# that much. Smaller overlaps between consecutive records are quantization, not
# concurrency. Duplicate records (the failure this guards against) overlap by a
# whole kernel duration, well above this.
TIMESTAMP_TOLERANCE_US = 0.5

# Device records of one graph execution (see CaptureGraphWithForks in main.cc).
RECORDS_PER_EXECUTION = {
    "add_one": 2,
    "multiply_two": 1,
    "zeCommandListAppendMemoryCopy(H2D)": 1,
    "zeCommandListAppendMemoryCopy(D2D)": 2,
    "zeCommandListAppendMemoryCopy(D2H)": 1,
}
KERNELS = ("add_one", "multiply_two")


def parse_workload_args(cmd):
  # cmd is the vtune-lite command line: [vtune-lite options..., <path>/ze_graph_api, <count>, options...]
  exe = next((i for i, a in enumerate(cmd)
              if os.path.basename(a) in ("ze_graph_api", "ze_graph_api.exe")), None)
  args = cmd[exe + 1:] if exe is not None else []
  count = int(args[0]) if args and args[0].isdigit() else 3
  rounds = 1
  if "--rounds" in args:
    rounds = int(args[args.index("--rounds") + 1])
  return count, rounds


def record_kind(name):
  # Chrome names carry a suffix: "add_one[SIMD32 {64; 1; 1} {1; 1; 1}]", "...Copy(H2D)[256]".
  return name.split("[", 1)[0]


def engine_overlaps(events, ops):
  # vtune-lite puts partially overlapping records of one engine on sibling tracks
  # (same pid and thread name, different tid), so overlaps must be checked per
  # engine, across its tracks, not per track.
  thread_names = {(e["pid"], e["tid"]): e["args"]["name"] for e in events
                  if e.get("ph") == "M" and e.get("name") == "thread_name"}
  engines = defaultdict(list)
  for e in ops:
    key = (e["pid"], thread_names.get((e["pid"], e["tid"]), e["tid"]))
    engines[key].append((float(e["ts"]), float(e["ts"]) + float(e.get("dur", 0)), e["name"]))

  errors = []
  for (pid, engine), records in engines.items():
    records.sort()
    latest_end, latest_name = None, None
    for start, end, name in records:
      if latest_end is not None and latest_end - start > TIMESTAMP_TOLERANCE_US:
        errors.append(f"{engine} (pid {pid}): '{name}' starts {latest_end - start:.3f} us "
                      f"before '{latest_name}' ends")
      if latest_end is None or end > latest_end:
        latest_end, latest_name = end, name
  return errors


def check_file(filename, executions):
  with open(filename, 'r') as fp:
    data = json.loads(fp.read(), strict=False)
  events = data.get("traceEvents", data) if isinstance(data, dict) else data
  ops = [e for e in events if e.get("ph") == "X" and e.get("cat") == "gpu_op"]

  errors = []
  counts = Counter(record_kind(e["name"]) for e in ops)
  for name, per_execution in RECORDS_PER_EXECUTION.items():
    expected = per_execution * executions
    if counts.get(name, 0) != expected:
      errors.append(f"{name}: {counts.get(name, 0)} records, expected {expected}")

  zero = [e for e in ops if record_kind(e["name"]) in KERNELS and float(e.get("dur", 0)) <= 0]
  if zero:
    errors.append(f"{len(zero)} kernel records with non-positive duration, e.g. {zero[0]}")

  overlaps = engine_overlaps(events, ops)
  if overlaps:
    errors.append(f"{len(overlaps)} overlapping records, e.g. {overlaps[0]}")
  return errors


def resolve_trace(filename):
  # run_test.py renames chrome traces (output_chrome_<scenario>_<name>.json)
  # before running the checker, but passes the original paths.
  if os.path.exists(filename):
    return filename
  folder, name = os.path.split(filename)
  if os.path.isdir(folder):
    for candidate in sorted(os.listdir(folder)):
      if candidate.endswith("_" + name):
        return os.path.join(folder, candidate)
  return None


def main():
  parser = argparse.ArgumentParser(description="Check per-execution device records of ze_graph_api.")
  parser.add_argument('output_files', nargs='*', help='output files')
  parser.add_argument('--cmd', type=str, nargs=argparse.REMAINDER, help='workload command line')
  args = parser.parse_args()

  count, rounds = parse_workload_args(args.cmd or [])
  executions = count * rounds

  checked = 0
  for filename in args.output_files:
    if not filename.endswith(".json"):
      continue
    trace = resolve_trace(filename)
    if trace is None:
      continue
    checked += 1
    errors = check_file(trace, executions)
    if errors:
      print(f"[ERROR] {trace} ({executions} graph executions):")
      for error in errors:
        print(f"  {error}")
      return 1
  if checked == 0:
    print(f"[ERROR] No chrome trace found in the output files: {args.output_files}")
    return 1
  print(f"[INFO] {checked} trace(s) checked: {executions} graph executions, all records present")
  return 0


if __name__ == "__main__":
  sys.exit(main())

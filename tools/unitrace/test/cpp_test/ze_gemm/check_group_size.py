#==============================================================
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: MIT
# =============================================================

# Checks that the GEMM kernel is reported with its real work-group size when the
# group size is passed with the launch (zeCommandListAppendLaunchKernelWithArguments)
# and zeKernelSetGroupSize is never called. Before the fix it was reported as {0; 0; 0}.

import argparse
import re
import sys

# e.g. "GEMM[SIMD32 {64; 1024; 1} {16; 1; 1}]": group count, then group size.
KERNEL_RE = re.compile(r'GEMM\[SIMD\w* \{\d+; \d+; \d+\} \{(\d+); (\d+); (\d+)\}\]')


def main():
  parser = argparse.ArgumentParser(description="Check the reported GEMM work-group size.")
  parser.add_argument('output_files', nargs='*', help='output files')
  parser.add_argument('--cmd', type=str, nargs=argparse.REMAINDER, help='command argument')
  args = parser.parse_args()

  found = 0
  for filename in args.output_files:
    try:
      with open(filename, 'r', errors='replace') as f:
        content = f.read()
    except OSError:
      continue
    for m in KERNEL_RE.finditer(content):
      found += 1
      if any(int(v) == 0 for v in m.groups()):
        print(f"[ERROR] GEMM reported with work-group size {{{'; '.join(m.groups())}}} in {filename}")
        return 1

  if found == 0:
    print(f"[ERROR] No GEMM kernel with group size found in: {args.output_files}")
    return 1
  print(f"[INFO] GEMM work-group size reported correctly ({found} occurrences)")
  return 0


if __name__ == "__main__":
  sys.exit(main())

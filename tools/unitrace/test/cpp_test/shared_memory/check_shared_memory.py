# ==============================================================
# Copyright (C) Intel Corporation
#
# SPDX-License-Identifier: MIT
# =============================================================

# Run the session control shared memory unit test (shared_memory_test). Linux only, no GPU needed.

import os
import subprocess
import sys


def main():
    if len(sys.argv) != 2:
        print(f"[ERROR] usage: {sys.argv[0]} <test-bin-dir>", file=sys.stderr)
        return 1
    binary = os.path.join(sys.argv[1], "shared_memory", "shared_memory_test")
    if not os.path.exists(binary):
        print(f"[ERROR] {binary} not found", file=sys.stderr)
        return 1
    return subprocess.run([binary]).returncode


if __name__ == "__main__":
    sys.exit(main())

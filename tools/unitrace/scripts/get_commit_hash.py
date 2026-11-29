#==============================================================
# Copyright (C) Intel Corporation
#
# SPDX-License-Identifier: MIT
# =============================================================

import os
import subprocess
import sys
import re

def get_commit_hash(source_dir):
  try:
    result = subprocess.run(['git', '-C', source_dir, 'rev-parse', 'HEAD'],
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE, universal_newlines=True)
  except OSError as e:
    print("warning: get_commit_hash.py: cannot run git: " + str(e), file=sys.stderr)
    return None
  commit_hash = result.stdout.strip()
  if result.returncode != 0 or not re.fullmatch(r'[0-9a-fA-F]{7,64}', commit_hash):
    print("warning: get_commit_hash.py: git rev-parse HEAD failed in " + source_dir + ": " +
          result.stderr.strip(), file=sys.stderr)
    return None
  return commit_hash

def main():
  if len(sys.argv) < 3:
    print("Usage: python get_commit_hash.py <directory> <file_name> [<source_dir>] [<commit_hash_override>]")
    return

  source_dir = sys.argv[3] if len(sys.argv) > 3 else os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
  commit_hash = sys.argv[4] if len(sys.argv) > 4 and sys.argv[4] else get_commit_hash(source_dir)
  if not commit_hash:
    commit_hash = "unknown"
  elif not re.fullmatch(r'[0-9A-Za-z._+-]+', commit_hash):
    print("error: get_commit_hash.py: invalid commit hash: " + commit_hash, file=sys.stderr)
    sys.exit(1)

  dir_path = sys.argv[1]
  if (not os.path.exists(dir_path)):
    os.mkdir(dir_path)

  file_path = os.path.join(dir_path, sys.argv[2])
  if (os.path.isfile(file_path)):
    os.remove(file_path)

  of = open(file_path, "wt")

  of.write("#ifndef PTI_TOOLS_UNITRACE_COMMIT_HASH_H_\n")
  of.write("#define PTI_TOOLS_UNITRACE_COMMIT_HASH_H_\n\n")

  of.write("#define COMMIT_HASH \"" + commit_hash + "\"\n\n")

  of.write("#endif /* PTI_TOOLS_UNITRACE_COMMIT_HASH_ */\n")
  of.close()

if __name__ == "__main__":
  main()

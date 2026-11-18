#!/usr/bin/env bash
#==============================================================
# Copyright (C) Intel Corporation
#
# SPDX-License-Identifier: MIT
# =============================================================
# Verify the standard compiler/linker hardening flags on built ELF binaries.
#   usage: scripts/check_hardening.sh <binary>...
# Checks: RELRO (PT_GNU_RELRO), stack canary (for binaries large enough to
# have protectable frames), non-executable stack, CET IBT+SHSTK property,
# PIE for executables. The collector (libunitrace_tool.so) must also carry
# no link-time dependency on libxptifw: it resolves the XPTI dispatcher at run
# time so one binary works across oneAPI releases whose libxptifw SONAME
# differs. Every file is checked; the exit status is non-zero if any check
# failed. x86-64 ELF and GNU binutils/coreutils only.
set -uo pipefail
rc=0
fail() { echo "FAIL $1: $2"; rc=1; frc=1; }
for f in "$@"; do
  if [ ! -f "$f" ]; then fail "$f" "file not found"; continue; fi
  h=$(readelf -h "$f"); l=$(readelf -lW "$f"); d=$(readelf -dW "$f"); s=$(readelf -sW "$f"); n=$(readelf -n "$f")
  ok=(); frc=0
  grep -q GNU_RELRO <<<"$l" && ok+=(RELRO) || fail "$f" "no RELRO"
  if [ "$(stat -c %s "$f")" -gt 65536 ]; then
    grep -qE '__stack_chk_fail|__stack_chk_guard' <<<"$s" && ok+=(canary) || fail "$f" "no stack canary"
  fi
  grep -q GNU_STACK <<<"$l" && ! grep GNU_STACK <<<"$l" | grep -q RWE && ok+=(NX) || fail "$f" "executable stack"
  grep -q 'x86 feature: IBT, SHSTK' <<<"$n" && ok+=(CET) || fail "$f" "no CET (IBT, SHSTK) property"
  if grep -q SONAME <<<"$d"; then kind="shared object"
  elif grep -q 'Type:.*DYN' <<<"$h"; then kind="PIE executable"; ok+=(PIE)
  else kind="executable"; fail "$f" "not PIE (ET_EXEC)"; fi
  grep -qE '\b__[a-z_]+_chk\b' <<<"$s" && ok+=(FORTIFY)
  if [ "$(basename "$f")" = libunitrace_tool.so ]; then
    if grep NEEDED <<<"$d" | grep -q libxptifw; then fail "$f" "links libxptifw (NEEDED); the dispatcher must be resolved at run time"
    elif grep -E '\bUND\b' <<<"$s" | grep -qE '\bxpti[A-Za-z]+'; then fail "$f" "undefined xpti* symbol; call the dispatcher through XptiFramework"
    else ok+=(no-xptifw-link); fi
  fi
  [ $frc -eq 0 ] && echo "OK   $f ($kind): ${ok[*]}"
done
exit $rc

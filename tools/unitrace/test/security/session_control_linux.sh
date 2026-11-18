#!/bin/bash
# Linux session/metric control shared memory scenarios for unitrace (per-release
# checks of the control channel; see doc/security_validation_plan.md). Needs a GPU,
# a built tree with the test workloads installed, and a second local account for
# the foreign-owner cases: create it beforehand (sudo useradd -m shmtest, or set
# OTHER_USER) -- this script creates nothing on the machine. sudo is used only to
# run the segment-creation helper as that account and to remove its segments.
# Usage: session_control_linux.sh <unitrace build dir> <test bin dir>
# Exit status: number of failed checks (2: usage or setup error).
set -u
[ $# -eq 2 ] || { echo "usage: $0 <unitrace build dir> <test bin dir>" >&2; exit 2; }
B=$1; TB=$2
VL="$B/unitrace"
ZE="$TB/ze_gemm/ze_gemm"
[ -x "$VL" ] || { echo "not executable: $VL" >&2; exit 2; }
[ -x "$ZE" ] || { echo "not executable: $ZE" >&2; exit 2; }
UID_=$(id -u)
TAG=/dev/shm/uctrl${UID_}_
OTHER=${OTHER_USER:-shmtest}
id "$OTHER" >/dev/null 2>&1 || { echo "second local account '$OTHER' does not exist; create it first (sudo useradd -m $OTHER) or set OTHER_USER" >&2; exit 2; }
FAIL=0; PASS=0
OUT="$HOME/unitrace_session_control"; rm -rf "$OUT"; mkdir -p "$OUT"; cd "$OUT" || exit 2

check() { if [ "$2" = 0 ]; then PASS=$((PASS+1)); echo "  [PASS] $1"; else FAIL=$((FAIL+1)); echo "  [FAIL] $1"; fi; }
mode()  { stat -c %a "$1" 2>/dev/null || echo none; }
owner() { stat -c %u "$1" 2>/dev/null || echo none; }
mkseg() { # user name mode
  sudo -u $1 -H python3 - "$2" "$3" <<'EOF'
import os,sys,ctypes
rt=ctypes.CDLL("librt.so.1",use_errno=True); os.umask(0)
fd=rt.shm_open(("/"+sys.argv[1]).encode(),os.O_CREAT|os.O_RDWR,int(sys.argv[2],8))
assert fd>=0, os.strerror(ctypes.get_errno()); os.ftruncate(fd,64); os.close(fd)
EOF
}
ME=$(id -un)
# a long-running GPU app (several ze_gemm runs) so --pause/--resume/--stop have a live target
cat > "$OUT/longapp.sh" <<EOF
#!/bin/bash
echo \$\$ > "$OUT/longapp.pid"
for i in 1 2 3 4 5 6; do "$ZE" >/dev/null 2>&1; sleep 1; done
echo LONGAPP_DONE
EOF
chmod +x "$OUT/longapp.sh"

echo "=== setup: second account '$OTHER', clean /dev/shm"
rm -f /dev/shm/uctrl${UID_}_* 2>/dev/null

echo "=== B1: --session start-paused; resume/pause/stop from another process"
S=b1
"$VL" --session $S --start-paused -c --output-dir-path "$OUT/b1" "$OUT/longapp.sh" >"$OUT/b1.log" 2>&1 & APP=$!
sleep 2
check "B1 segment exists 0600 ($(mode ${TAG}$S))" $([ "$(mode ${TAG}$S)" = 600 ] && echo 0 || echo 1)
check "B1 segment owned by us" $([ "$(owner ${TAG}$S)" = "$UID_" ] && echo 0 || echo 1)
"$VL" --resume $S >"$OUT/b1_resume.log" 2>&1; check "B1 --resume rc=0" $?
sleep 1; "$VL" --pause $S >"$OUT/b1_pause.log" 2>&1; check "B1 --pause rc=0" $?
sleep 1; "$VL" --stop $S >"$OUT/b1_stop.log" 2>&1; check "B1 --stop rc=0" $?
wait $APP; RC=$?
check "B1 app exit 0 after stop (rc=$RC)" $([ $RC = 0 ] && echo 0 || echo 1)
grep -q LONGAPP_DONE "$OUT/b1.log"; check "B1 app ran to completion" $?
check "B1 segment unlinked after stop" $([ "$(mode ${TAG}$S)" = none ] && echo 0 || echo 1)

echo "=== B2: --stop on a session that does not exist"
"$VL" --stop nosuch >"$OUT/b2.log" 2>&1; RC=$?
grep -q "already stopped" "$OUT/b2.log"; check "B2 'already stopped' message" $?
check "B2 rc=0 (rc=$RC)" $([ $RC = 0 ] && echo 0 || echo 1)

echo "=== C1: launcher over an owned 0666 segment (older-build leftover) -> refused, left in place"
S=c1; mkseg $ME uctrl${UID_}_$S 666
check "C1 precondition 0666" $([ "$(mode ${TAG}$S)" = 666 ] && echo 0 || echo 1)
"$VL" --session $S -c --output-dir-path "$OUT/c1" "$ZE" >"$OUT/c1.log" 2>&1; RC=$?
check "C1 launcher refuses (rc=$RC)" $([ $RC != 0 ] && echo 0 || echo 1)
grep -q "older version of the tool" "$OUT/c1.log" && grep -q "rm /dev/shm/uctrl${UID_}_$S" "$OUT/c1.log"; check "C1 message names the file to remove" $?
check "C1 segment untouched (still 0666)" $([ "$(mode ${TAG}$S)" = 666 ] && echo 0 || echo 1)
rm -f ${TAG}$S

echo "=== C2: --stop on an owned 0666 leftover works and unlinks it"
S=c2; mkseg $ME uctrl${UID_}_$S 666
"$VL" --stop $S >"$OUT/c2.log" 2>&1; RC=$?
check "C2 rc=0 (rc=$RC)" $([ $RC = 0 ] && echo 0 || echo 1)
grep -q "accessible to other users" "$OUT/c2.log"; check "C2 warning printed" $?
check "C2 segment unlinked" $([ "$(mode ${TAG}$S)" = none ] && echo 0 || echo 1)

echo "=== D1: another user squats our session name (0600)"
S=d1; mkseg $OTHER uctrl${UID_}_$S 600
check "D1 precondition foreign owner" $([ "$(owner ${TAG}$S)" != "$UID_" ] && echo 0 || echo 1)
"$VL" --session $S -c --output-dir-path "$OUT/d1" "$ZE" >"$OUT/d1.log" 2>&1; RC=$?
check "D1 launcher refuses (rc=$RC)" $([ $RC != 0 ] && echo 0 || echo 1)
grep -q "another user" "$OUT/d1.log"; check "D1 'another user' diagnosis" $?
"$VL" --stop $S >"$OUT/d1s.log" 2>&1; RC=$?
check "D1 --stop refuses (rc=$RC)" $([ $RC != 0 ] && echo 0 || echo 1)
grep -q "another user" "$OUT/d1s.log"; check "D1 --stop 'another user' diagnosis" $?
grep -q "already stopped" "$OUT/d1s.log"; check "D1 --stop NOT reported as stopped" $([ $? = 1 ] && echo 0 || echo 1)
sudo rm -f ${TAG}$S

echo "=== D2: another user squats our session name (0666)"
S=d2; mkseg $OTHER uctrl${UID_}_$S 666
"$VL" --session $S -c --output-dir-path "$OUT/d2" "$ZE" >"$OUT/d2.log" 2>&1; RC=$?
check "D2 launcher refuses (rc=$RC)" $([ $RC != 0 ] && echo 0 || echo 1)
grep -q "another user" "$OUT/d2.log"; check "D2 'another user' diagnosis" $?
check "D2 foreign segment untouched" $([ "$(mode ${TAG}$S)" = 666 ] && echo 0 || echo 1)
sudo rm -f ${TAG}$S

echo "=== D3: metric control: old fixed names squatted by another user -> -k run unaffected"
for n in unitrace_metric_sampling_control unitrace_metric_flush_control; do mkseg $OTHER uctrl${UID_}_$n 600; done
"$VL" -k --output-dir-path "$OUT/d3" "$ZE" >"$OUT/d3.log" 2>&1; RC=$?
check "D3 -k rc=0 with squatted fixed names (rc=$RC)" $([ $RC = 0 ] && echo 0 || echo 1)
grep -q "Failed to remove stale\|File exists\|another user" "$OUT/d3.log"; check "D3 no stale/exists/foreign noise" $([ $? = 1 ] && echo 0 || echo 1)
grep -q "Metrics ===" "$OUT/d3.log"; check "D3 metric output produced" $?
check "D3 per-run segments cleaned up" $([ -z "$(ls ${TAG}unitrace_metric_*control_* 2>/dev/null)" ] && echo 0 || echo 1)
sudo rm -f ${TAG}unitrace_metric_*

echo "=== D4: --session with -k: UNITRACE_ControlId reaches the child (pause/resume propagates)"
S=d4
"$VL" --session $S --start-paused -k --output-dir-path "$OUT/d4" "$OUT/longapp.sh" >"$OUT/d4.log" 2>&1 & APP=$!
sleep 2; N0=$(ls ${TAG}unitrace_metric_*_* 2>/dev/null | wc -l)
"$VL" --resume $S >/dev/null 2>&1; sleep 2; "$VL" --stop $S >/dev/null 2>&1; wait $APP; RC=$?
check "D4 per-run metric segments present during run ($N0)" $([ "$N0" -ge 1 ] && echo 0 || echo 1)
check "D4 rc=0 (rc=$RC)" $([ $RC = 0 ] && echo 0 || echo 1)
check "D4 metric segments removed after run" $([ -z "$(ls ${TAG}unitrace_metric_* 2>/dev/null)" ] && echo 0 || echo 1); rm -f ${TAG}$S

echo "=== E1: two concurrent -k runs (previously shared fixed-name segments)"
"$VL" -k --output-dir-path "$OUT/e1a" "$ZE" >"$OUT/e1a.log" 2>&1 & P1=$!
"$VL" -k --output-dir-path "$OUT/e1b" "$ZE" >"$OUT/e1b.log" 2>&1 & P2=$!
wait $P1; R1=$?; wait $P2; R2=$?
check "E1 both runs rc=0 ($R1,$R2)" $([ $R1 = 0 ] && [ $R2 = 0 ] && echo 0 || echo 1)
grep -q "Failed to remove stale\|owned by another\|File exists" "$OUT/e1a.log" "$OUT/e1b.log"; check "E1 no cross-run interference" $([ $? = 1 ] && echo 0 || echo 1)

echo "=== E2: 40x session runs with a parallel --stop hammer (O_EXCL retry path)"
S=e2; ERR=0
( for i in $(seq 1 600); do "$VL" --stop $S >/dev/null 2>&1; sleep 0.05; done ) & HAM=$!
for i in $(seq 1 40); do
  "$VL" --session $S -c --output-dir-path "$OUT/e2" "$ZE" >"$OUT/e2_$i.log" 2>&1 || ERR=$((ERR+1))
done
kill $HAM 2>/dev/null; wait $HAM 2>/dev/null
check "E2 all 40 runs rc=0 (failures=$ERR)" $([ $ERR = 0 ] && echo 0 || echo 1)
grep -l "was not stopped before reusing" "$OUT/e2_*.log" >/dev/null 2>&1; check "E2 no spurious zero-block reuse warning" $([ $? = 1 ] && echo 0 || echo 1)
grep -l "Failed to create shared memory" "$OUT/e2_*.log" >/dev/null 2>&1; check "E2 no create failures" $([ $? = 1 ] && echo 0 || echo 1)
sleep 1; check "E2 no leftover segment" $([ "$(mode ${TAG}$S)" = none ] && echo 0 || echo 1)

echo "=== E3: 200x --stop against a foreign-owned segment: no crash, stable rc"
S=e3; mkseg $OTHER uctrl${UID_}_$S 600; BAD=0
for i in $(seq 1 200); do "$VL" --stop $S >/dev/null 2>&1; [ $? = 0 ] && BAD=$((BAD+1)); done
check "E3 all 200 refused (accepted=$BAD)" $([ $BAD = 0 ] && echo 0 || echo 1)
sudo rm -f ${TAG}$S

echo "=== F1: collector attach on a foreign-owned segment -> app keeps running"
S=f1
cat > "$OUT/forker.sh" <<EOF
#!/bin/bash
sleep 3
"$ZE" >"$OUT/child.out" 2>"$OUT/child.err"
echo CHILD_RC=\$?
EOF
chmod +x "$OUT/forker.sh"
"$VL" --session $S -c --output-dir-path "$OUT/f1" "$OUT/forker.sh" >"$OUT/f1.log" 2>&1 & APP=$!
sleep 1; "$VL" --stop $S >/dev/null 2>&1
mkseg $OTHER uctrl${UID_}_$S 600
wait $APP; RC=$?
grep -q "CHILD_RC=0" "$OUT/f1.log"; check "F1 forked child ran to completion" $?
grep -q "control is unavailable in this process" "$OUT/child.err" && grep -q "another user" "$OUT/child.err"; check "F1 diagnostic logged in the child" $?
grep -q "zeCommandListAppendLaunchKernel\|GEMM" "$OUT/child.err" "$OUT/child.out"; check "F1 child still profiled (trace output present)" $?
sudo rm -f ${TAG}$S

echo "=== F2: collector attach on an owned 0666 segment -> app keeps running"
S=f2
"$VL" --session $S -c --output-dir-path "$OUT/f2" "$OUT/forker.sh" >"$OUT/f2.log" 2>&1 & APP=$!
sleep 1; "$VL" --stop $S >/dev/null 2>&1
mkseg $ME uctrl${UID_}_$S 666
wait $APP; RC=$?
grep -q "CHILD_RC=0" "$OUT/f2.log"; check "F2 forked child ran to completion" $?
grep -q "control is unavailable in this process" "$OUT/child.err" && grep -q "accessible to other users" "$OUT/child.err"; check "F2 loose-segment diagnostic logged in the child" $?
grep -q "zeCommandListAppendLaunchKernel\|GEMM" "$OUT/child.err" "$OUT/child.out"; check "F2 child still profiled (trace output present)" $?
rm -f ${TAG}$S

echo "=== G1: nested launcher inside a -k run gets its own control id; outer segments intact"
cat > "$OUT/nested.sh" <<EOF
#!/bin/bash
echo OUTER_ID=\$UNITRACE_ControlId
ls /dev/shm | grep "uctrl${UID_}_unitrace_metric" > "$OUT/g1_outer_segs.txt"
"$VL" -c --output-dir-path "$OUT/g1_inner" "$ZE" >"$OUT/g1_inner.log" 2>&1
echo INNER_RC=\$?
ls /dev/shm | grep "uctrl${UID_}_unitrace_metric" > "$OUT/g1_outer_segs_after.txt"
EOF
chmod +x "$OUT/nested.sh"
"$VL" -k --output-dir-path "$OUT/g1" "$OUT/nested.sh" >"$OUT/g1.log" 2>&1; RC=$?
check "G1 outer -k run rc=0 (rc=$RC)" $([ $RC = 0 ] && echo 0 || echo 1)
grep -q "INNER_RC=0" "$OUT/g1.log"; check "G1 inner run rc=0" $?
OUTER=$(grep OUTER_ID= "$OUT/g1.log" | cut -d= -f2)
grep -q "another sampling instance is active" "$OUT/g1_inner.log"; check "G1 inner run inherits -k and is refused a second streamer (outer keeps it)" $?
cmp -s "$OUT/g1_outer_segs.txt" "$OUT/g1_outer_segs_after.txt"; check "G1 outer segments unchanged across the inner run" $?
[ -n "$OUTER" ] && [ "$(wc -l < "$OUT/g1_outer_segs.txt")" -ge 1 ] && grep -q "$OUTER" "$OUT/g1_outer_segs.txt"; check "G1 outer segments carry the outer id" $?

echo "=== G2: launcher killed mid -k run leaves segments; next launcher sweeps only those"
rm -f "$OUT/longapp.pid"
"$VL" -k --output-dir-path "$OUT/g2a" "$OUT/longapp.sh" >"$OUT/g2a.log" 2>&1 & VICTIM=$!
sleep 3; kill -9 $VICTIM; wait $VICTIM 2>/dev/null
[ -f "$OUT/longapp.pid" ] && kill -9 $(cat "$OUT/longapp.pid") 2>/dev/null; sleep 2
LEFT=$(ls ${TAG}unitrace_metric_*_control_* 2>/dev/null | wc -l)
check "G2 killed launcher left per-run segments ($LEFT)" $([ "$LEFT" -ge 1 ] && echo 0 || echo 1)
"$VL" -k --output-dir-path "$OUT/g2live" "$OUT/longapp.sh" >"$OUT/g2live.log" 2>&1 & LIVE=$!
sleep 2
"$VL" -k --output-dir-path "$OUT/g2b" "$ZE" >"$OUT/g2b.log" 2>&1; RC=$?
check "G2 next launcher rc=0 (rc=$RC)" $([ $RC = 0 ] && echo 0 || echo 1)
NOW=$(ls ${TAG}unitrace_metric_*_control_* 2>/dev/null | wc -l)
wait $LIVE; RCL=$?
check "G2 live concurrent run unaffected (rc=$RCL)" $([ $RCL = 0 ] && echo 0 || echo 1)
check "G2 dead run's segments swept, live run's kept (left=$NOW, expected 1: sampling only without --session)" $([ "$NOW" = 1 ] && echo 0 || echo 1)
check "G2 nothing left after all runs" $([ -z "$(ls ${TAG}unitrace_metric_* 2>/dev/null)" ] && echo 0 || echo 1)

echo "=== H1: own session segment held LOCK_EX by another process -> launcher fails fast, no hang"
S=h1
python3 - "uctrl${UID_}_$S" <<'PYEOF' &
import os,sys,ctypes,fcntl,time
rt=ctypes.CDLL("librt.so.1"); fd=rt.shm_open(("/"+sys.argv[1]).encode(),os.O_CREAT|os.O_RDWR,0o600); os.ftruncate(fd,64)
fcntl.flock(fd,fcntl.LOCK_EX); time.sleep(20)
PYEOF
HOLDER=$!; sleep 1
START=$(date +%s); timeout 15 "$VL" --session $S -c --output-dir-path "$OUT/h1" "$ZE" >"$OUT/h1.log" 2>&1; RC=$?; DUR=$(( $(date +%s) - START ))
check "H1 launcher failed (rc=$RC) within ${DUR}s" $([ $RC != 0 ] && [ $RC != 124 ] && [ $DUR -le 5 ] && echo 0 || echo 1)
grep -q "Failed to lock shared memory" "$OUT/h1.log"; check "H1 lock failure reported" $?
kill $HOLDER 2>/dev/null; wait $HOLDER 2>/dev/null; rm -f ${TAG}$S

echo "=== H2: own session segment with mode 0400 -> --stop reports a permission problem on our segment"
S=h2; mkseg $ME uctrl${UID_}_$S 400
"$VL" --stop $S >"$OUT/h2.log" 2>&1; RC=$?
check "H2 --stop rc!=0 (rc=$RC)" $([ $RC != 0 ] && echo 0 || echo 1)
grep -q "cannot be opened with the required access" "$OUT/h2.log"; check "H2 own-segment permission message" $?
grep -q "another user" "$OUT/h2.log"; check "H2 not blamed on another user" $([ $? = 1 ] && echo 0 || echo 1)
rm -f ${TAG}$S

echo "=== I1: 8 simultaneous -k launches (sweep vs create race)"
PIDS=""; for i in 1 2 3 4 5 6 7 8; do "$VL" -k --output-dir-path "$OUT/i1_$i" "$ZE" >"$OUT/i1_$i.log" 2>&1 & PIDS="$PIDS $!"; done
BAD=0; for p in $PIDS; do wait $p || BAD=$((BAD+1)); done
check "I1 all 8 concurrent -k runs rc=0 (failed=$BAD)" $([ $BAD = 0 ] && echo 0 || echo 1)
grep -l "Metrics ===" "$OUT/i1_*.log" | wc -l | grep -qx 8; check "I1 all 8 produced metrics" $?
grep -q "Failed to lock\|Failed to create shared memory\|File exists" "$OUT/i1_*.log"; check "I1 no create/lock failures" $([ $? = 1 ] && echo 0 || echo 1)
check "I1 no leftover segments" $([ -z "$(ls ${TAG}unitrace_metric_* 2>/dev/null)" ] && echo 0 || echo 1)

echo "=== unit test"
"$TB/shared_memory/shared_memory_test" >"$OUT/unit.log" 2>&1; check "shared_memory_test" $?

echo; echo "RESULT: pass=$PASS fail=$FAIL"
sudo rm -f /dev/shm/uctrl${UID_}_* 2>/dev/null
exit $FAIL

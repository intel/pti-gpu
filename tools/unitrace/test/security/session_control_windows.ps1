# Windows session-control scenarios for unitrace (per-release checks of the
# control channel; see doc/security_validation_plan.md). Run as an ordinary user:
#   powershell -NoProfile -ExecutionPolicy Bypass -File session_control_windows.ps1 <build dir> <test bin dir>
# Exit status: number of failed checks.
param([string]$Build, [string]$TestBin)
$ErrorActionPreference = "Continue"
$VL = Join-Path $Build "unitrace.exe"
$ZE = Join-Path $TestBin "ze_gemm\ze_gemm.exe"
$OUT = Join-Path $env:USERPROFILE "unitrace_session_control"
if (Test-Path $OUT) { Remove-Item -Recurse -Force $OUT }
New-Item -ItemType Directory -Path $OUT | Out-Null
$script:pass = 0; $script:fail = 0
function Check($name, $cond) { if ($cond) { $script:pass++; "  [PASS] $name" } else { $script:fail++; "  [FAIL] $name" } }
function RunVL($vlargs, $log) {
  $p = Start-Process -FilePath $VL -ArgumentList $vlargs -NoNewWindow -PassThru -RedirectStandardOutput "$log.out" -RedirectStandardError "$log.err"
  $null = $p.Handle; $p.WaitForExit()
  return $p.ExitCode
}
function LogHas($log, $pattern) { return ((Get-Content "$log.out","$log.err" -ErrorAction SilentlyContinue) -join "`n") -match $pattern }
$user = $env:USERNAME
$tag = "/uctrl${user}_"
"user=$user tag=$tag"

# A longer-running app: several ze_gemm runs
$longapp = "$OUT\longapp.cmd"
"@echo off`r`nfor %%i in (1 2 3 4 5 6) do ( `"$ZE`" >nul 2>&1 & ping -n 2 127.0.0.1 >nul )`r`necho LONGAPP_DONE" | Set-Content -Encoding ASCII $longapp

"=== W1: --session start-paused; resume/pause/stop from other processes (same logon session)"
$S = "w1"
$app = Start-Process -FilePath $VL -ArgumentList "--session $S --start-paused -c --output-dir-path $OUT\w1 $longapp" -NoNewWindow -PassThru -RedirectStandardOutput "$OUT\w1.out" -RedirectStandardError "$OUT\w1.err"
$null = $app.Handle
Start-Sleep -Seconds 3
Check "W1 --resume rc=0" ((RunVL "--resume $S" "$OUT\w1_resume") -eq 0)
Start-Sleep -Seconds 1
Check "W1 --pause rc=0" ((RunVL "--pause $S" "$OUT\w1_pause") -eq 0)
Start-Sleep -Seconds 1
Check "W1 --stop rc=0" ((RunVL "--stop $S" "$OUT\w1_stop") -eq 0)
$app.WaitForExit(120000) | Out-Null
Check "W1 app exit 0 after stop (rc=$($app.ExitCode))" ($app.ExitCode -eq 0)
Check "W1 app ran to completion" ((Get-Content "$OUT\w1.out") -match "LONGAPP_DONE")
Check "W1 stop message" (LogHas "$OUT\w1_stop" "is stopped")

"=== W2: --stop on a session that does not exist -> already stopped, rc 0"
$rc = RunVL "--stop nosuch" "$OUT\w2"
Check "W2 'already stopped' message" (LogHas "$OUT\w2" "already stopped")
Check "W2 rc=0 (rc=$rc)" ($rc -eq 0)

"=== W3: mapping pre-created under our name by another process of the same account"
$S = "w3"
$holder = Start-Process -FilePath powershell -ArgumentList "-NoProfile -Command `"`$m=[System.IO.MemoryMappedFiles.MemoryMappedFile]::CreateNew('${tag}$S',1024); Start-Sleep 40`"" -NoNewWindow -PassThru
Start-Sleep -Seconds 3
$rc = RunVL "--session $S -c --output-dir-path $OUT\w3 $ZE" "$OUT\w3"
# Windows has no ownership check by design (creator's default DACL): a same-account mapping is adopted.
Check "W3 launcher runs over a same-account pre-created mapping (rc=$rc)" ($rc -eq 0)
Check "W3 pre-existing mapping was noticed (reuse warning)" (LogHas "$OUT\w3" "was not stopped before reusing")
Stop-Process -Id $holder.Id -Force -ErrorAction SilentlyContinue

"=== W4: mapping under our name that denies us access -> error, not 'stopped'"
$S = "w4"
$sec = New-Object System.IO.MemoryMappedFiles.MemoryMappedFileSecurity
$me = [System.Security.Principal.WindowsIdentity]::GetCurrent().User
$rule = New-Object System.Security.AccessControl.AccessRule[System.IO.MemoryMappedFiles.MemoryMappedFileRights]($me,[System.IO.MemoryMappedFiles.MemoryMappedFileRights]::FullControl,[System.Security.AccessControl.AccessControlType]::Deny)
$sec.AddAccessRule($rule)
$denied = [System.IO.MemoryMappedFiles.MemoryMappedFile]::CreateNew("${tag}$S",1024,[System.IO.MemoryMappedFiles.MemoryMappedFileAccess]::ReadWrite,[System.IO.MemoryMappedFiles.MemoryMappedFileOptions]::None,$sec,[System.IO.HandleInheritability]::None)
$rc = RunVL "--stop $S" "$OUT\w4"
Check "W4 --stop rc!=0 (rc=$rc)" ($rc -ne 0)
Check "W4 'created under another account' diagnosis" (LogHas "$OUT\w4" "another account")
Check "W4 not reported as stopped" (-not (LogHas "$OUT\w4" "already stopped"))
$rc = RunVL "--session $S -c --output-dir-path $OUT\w4run $ZE" "$OUT\w4run"
Check "W4 launcher over the denied mapping fails (rc=$rc)" ($rc -ne 0)
$denied.Dispose()

"=== W5: nested launcher inside a run gets its own control id"
$nested = "$OUT\nested.cmd"
"@echo off`r`necho OUTER_ID=%UNITRACE_ControlId%`r`n`"$VL`" -c --output-dir-path $OUT\w5_inner `"$ZE`" > $OUT\w5_inner.log 2>&1`r`necho INNER_RC=%ERRORLEVEL%" | Set-Content -Encoding ASCII $nested
$rc = RunVL "-c --output-dir-path $OUT\w5 $nested" "$OUT\w5"
$outer = ((Get-Content "$OUT\w5.out") | Select-String "OUTER_ID=(\S+)").Matches.Groups[1].Value
Check "W5 outer rc=0 (rc=$rc)" ($rc -eq 0)
Check "W5 inner rc=0" ((Get-Content "$OUT\w5.out") -match "INNER_RC=0")
Check "W5 outer exported a 16-hex control id ($outer)" ($outer -match '^[0-9a-f]{16}$')

"=== W6: 8 concurrent named sessions"
$procs = @()
for ($i = 1; $i -le 8; $i++) {
  $pp = Start-Process -FilePath $VL -ArgumentList "--session w6s$i -c --output-dir-path $OUT\w6_$i $ZE" -NoNewWindow -PassThru -RedirectStandardOutput "$OUT\w6_$i.out" -RedirectStandardError "$OUT\w6_$i.err"
  $null = $pp.Handle; $procs += $pp
}
$bad = 0; foreach ($p in $procs) { $p.WaitForExit(180000) | Out-Null; if ($p.ExitCode -ne 0) { $bad++ } }
Check "W6 all 8 rc=0 (failed=$bad)" ($bad -eq 0)
$errs = (Get-Content "$OUT\w6_*.err" -ErrorAction SilentlyContinue) -match "\[ERROR\]"
Check "W6 no [ERROR] lines" (-not $errs)

"=== W7: --teardown-on-signal validation"
$rc = RunVL "--teardown-on-signal 0 $ZE" "$OUT\w7a"; Check "W7 value 0 rejected (rc=$rc)" (($rc -ne 0) -and (LogHas "$OUT\w7a" "Invalid value"))
$rc = RunVL "--teardown-on-signal abc $ZE" "$OUT\w7b"; Check "W7 value abc rejected (rc=$rc)" (($rc -ne 0) -and (LogHas "$OUT\w7b" "Invalid value"))

""
"RESULT: pass=$($script:pass) fail=$($script:fail)"
exit $script:fail

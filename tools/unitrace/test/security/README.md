# Session control scenario scripts

Per-release checks of the session and metric control channels (shared memory on
Linux, named mappings on Windows) that need a GPU and, on Linux, a second local
user, so they do not run in CI. They implement the `R` rows of
`doc/security_validation_plan.md` (SV-15, SV-17, SV-18, SV-22 and the GPU parts of
SV-14/SV-16).

| Script | Scenarios |
|---|---|
| `session_control_linux.sh <build> <test bin>` | B1-B2 session control end to end; C1-C2 owned world-accessible segment; D1-D4 another user squats the session or metric names; E1-E3 concurrency and `--stop` hammering; F1-F2 the collector never terminates the application; G1-G2 nested launcher and orphan sweep; H1-H2 locked and unreadable own segments; I1 simultaneous launches; the `shared_memory` unit test |
| `session_control_windows.ps1 <build> <test bin>` | W1 session control end to end; W2 missing session; W3 same-account pre-created mapping; W4 mapping with a deny ACL; W5 nested launcher; W6 concurrent sessions; W7 `--teardown-on-signal` validation |

The Linux script needs a second local account for the foreign-owner cases
(`sudo useradd -m shmtest` beforehand, or point `OTHER_USER` at an existing
account; the script creates no accounts itself and uses `sudo` only to run the
segment-creation helper as that account and to remove its segments).

Each check prints `[PASS]`/`[FAIL]`; the exit status is the number of failures
(2 for a usage or setup error).
Logs are written under `$HOME/unitrace_session_control` (Linux) or
`%USERPROFILE%\unitrace_session_control` (Windows).

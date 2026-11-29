# ==============================================================
# Copyright (C) Intel Corporation
#
# SPDX-License-Identifier: MIT
# =============================================================

import os
import subprocess
import shutil
import argparse
import sys
import platform
import fnmatch
import json

import fuzz_tests
import test_layout

def clean_up_testing_folder(output_dir, test_names=None):
    """Remove previous logs and results under output_dir: everything, or only
    those of test_names (tests.txt names, already expanded from a glob).
    The workload build tree is left alone so rebuilds stay incremental."""
    logs_folder = test_layout.logs_dir(output_dir)
    result_folder = test_layout.results_dir(output_dir)
    scratch_folder = test_layout.metric_scratch_dir(output_dir)
    
    cleanup_status = True
    
    if test_names is not None:
        for test_name in test_names:
            # Remove this test's per-scenario <name>.<scenario>.log files
            if os.path.exists(logs_folder):
                for item in os.listdir(logs_folder):
                    if item.startswith(f"{test_name}."):
                        item_path = os.path.join(logs_folder, item)
                        if os.path.isfile(item_path):
                            os.remove(item_path)
                            print(f"Removed file: {item_path}")
                        elif os.path.isdir(item_path):
                            shutil.rmtree(item_path, ignore_errors=False)
                            print(f"Removed folder: {item_path}")

            # Remove the test's results/<name> and metric_scratch/<name> folders
            for folder in (test_layout.results_dir(output_dir, test_name),
                           test_layout.metric_scratch_dir(output_dir, test_name)):
                if not os.path.exists(folder):
                    continue
                print(f"Removing folder {folder}")
                shutil.rmtree(folder, ignore_errors=False)
                if not os.path.exists(folder):
                    print(f"[INFO] Successfully removed folder: {folder}")
                else:
                    print(f"[ERROR] Unable to delete the folder '{folder}'.")
                    cleanup_status = False

            print(f"[INFO] Cleaned up folders for test: {test_name}")
    else:
        # Clean up all logs, results and metric scratch folders
        for folder in (logs_folder, result_folder, scratch_folder):
            if os.path.exists(folder):
                print("Removing folder " + folder)
                shutil.rmtree(folder, ignore_errors=False)

            # Verify if the folder was successfully removed
            if not os.path.exists(folder):
                print(f"[INFO] Successfully removed folder : {folder}")
            else:
                print(f"[ERROR] Unable to delete the folder '{folder}'.")
                cleanup_status = False

    if cleanup_status == False:
        return 1
    else:
        return 0


def build(test_dir, test_name=None, unitrace_build_dir=None):
    """Build the test project in <test_dir>/build and install the binaries
    into <unitrace build>/test/bin. If test_name is provided, build and
    install only that test. Both steps are incremental: unchanged workloads
    are not recompiled and up-to-date binaries are not copied again."""
    if not os.path.exists(test_dir):
        raise FileNotFoundError(f"[ERROR] Test directory does not exist: {test_dir}")

    # cpp_test/CMakeLists.txt takes the compilers from $CMPLR_ROOT; configuring
    # without it caches a broken toolchain (e.g. CMAKE_EXECUTABLE_FORMAT=Unknown).
    # python_test needs only Python, and CI runs it without sourcing oneAPI.
    if (os.path.basename(os.path.normpath(test_dir)) == GROUP_DIRS["cpp-test"]
            and not os.environ.get("CMPLR_ROOT")):
        print("[ERROR] CMPLR_ROOT is not set; source oneAPI setvars.sh before building the tests.")
        return 1

    # Set up paths
    build_dir = os.path.join(test_dir, "build")
    os.makedirs(build_dir, exist_ok = True)

    # Change to the build directory
    os.chdir(build_dir)
    try:
        print("Build started ... ")
        configure = ['cmake', '..', '-G', 'Ninja']
        if unitrace_build_dir:
            configure.append(f"-DUNITRACE_BUILD_ROOT={unitrace_build_dir}")
        subprocess.run(configure, check = True)
        
        # Build only the specific test if test_name is provided, otherwise build all
        if test_name:
            print(f"Building test: {test_name}")
            subprocess.run(['ninja', test_name], check = True)
        else:
            subprocess.run(['ninja'], check = True)

        test_layout.remove_flat_bin_files(unitrace_build_dir)
        install = ['cmake', '--install', '.', '--prefix', test_layout.test_root(unitrace_build_dir)]
        if test_name:
            # each workload is its own install component
            install += ['--component', test_name]
        subprocess.run(install, check = True)

        print("Build completed ...")
        return 0
    except subprocess.CalledProcessError as e:
        print(f"[ERROR] during build: {e}")
        print(f"Return Code: {e.returncode}")
        if e.output:
            print(f"Output: {e.output.decode()}")
        if e.stderr:
            print(f"[ERROR] Output: {e.stderr.decode()}")
        return 1
    except Exception as ex:
        print(f"Unexpected [ERROR]: {ex}")
        return 1

# The "build" keys of 'unitrace --print-options-schema' (src/unitrace.cc).
KNOWN_BUILD_FEATURES = ("L0", "OPENCL", "ITT", "XPTI", "MPI", "OMP", "PERFETTO")

def load_test_definitions():
    """Parse tests.txt into ([defaults] block, list of test blocks)."""
    manifest_path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "tests.txt")
    blocks = []
    current = None
    with open(manifest_path, 'r') as manifest:
        for line in manifest:
            line = line.strip()
            if not line or line.startswith('#'):
                continue
            if line.startswith('[') and line.endswith(']'):
                current = {"name": line[1:-1], "command": None, "platform": None,
                           "requires": None,
                           "options": [], "scenarios": [], "skips": [],
                           "defaults_scenario": []}
                blocks.append(current)
                continue
            if current is None:
                raise ValueError(f"line outside a [test] block in {manifest_path}: {line}")
            key, _, value = line.partition('=')
            key, value = key.strip(), value.strip()
            base, _, os_qualifier = key.partition(':')
            os_qualifier = os_qualifier.strip() or None
            if base == "command":
                current["command"] = value
            elif base == "platform":
                current["platform"] = value.split()
            elif base == "requires":
                features = value.split()
                if not features:
                    raise ValueError(f"[{current['name']}] empty 'requires'; "
                                     f"use 'requires = none' for no requirements")
                if any(f.lower() == "none" for f in features):
                    if len(features) > 1:
                        raise ValueError(f"[{current['name']}] 'none' cannot be combined "
                                         f"with other features in 'requires'")
                    features = []
                unknown = [f for f in features if f not in KNOWN_BUILD_FEATURES]
                if unknown:
                    raise ValueError(f"[{current['name']}] unknown feature(s) in 'requires': "
                                     f"{' '.join(unknown)}; known: {' '.join(KNOWN_BUILD_FEATURES)}")
                current["requires"] = features
            elif base == "options":
                current["options"].append((os_qualifier, value))
            elif base == "scenario":
                current["scenarios"].append((os_qualifier, value))
            elif base == "skip-scenario":
                current["skips"].append((os_qualifier, value))
            elif base == "defaults-scenario":
                current["defaults_scenario"].append((os_qualifier, value))
            else:
                raise ValueError(f"unknown key '{key}' in {manifest_path}")
    defaults = next((b for b in blocks if b["name"] == "defaults"), None)
    if defaults is None:
        raise ValueError(f"no [defaults] block in {manifest_path}")
    return defaults, [b for b in blocks if b["name"] != "defaults"]

def applicable(qualified_values, current_os):
    return [value for (os_qualifier, value) in qualified_values
            if os_qualifier in (None, current_os)]

def resolve_test(test, defaults, current_os):
    """Resolve one test block for one OS: platform gate, scenario list
    (own lines, else defaults), skip-scenario subtraction, options merge.
    Returns the resolved scenario list, or None if the test does not run."""
    platforms = test["platform"] or defaults["platform"] or []
    if current_os not in platforms:
        return None
    scenarios = applicable(test["scenarios"], current_os)
    # defaults-scenario = True/False decides whether the [defaults] list is
    # included; when the key is absent, a block with its own scenario lines
    # replaces the defaults and a block without any inherits them.
    include_defaults = applicable(test["defaults_scenario"], current_os)
    if include_defaults:
        value = include_defaults[-1].strip().lower()
        if value == "true":
            scenarios = applicable(defaults["scenarios"], current_os) + scenarios
        elif value != "false":
            raise ValueError(f"[{test['name']}] defaults-scenario must be "
                             f"True or False, got '{include_defaults[-1]}'")
        elif not scenarios:
            # defaults-scenario = False with no scenario lines: an empty
            # matrix - the test runs once (plus the native run).
            scenarios = [""]
    elif not scenarios:
        scenarios = applicable(defaults["scenarios"], current_os)
    skips = applicable(test["skips"], current_os)
    # A skip matches every scenario containing all of its tokens.
    scenarios = [s for s in scenarios
                 if not any(set(skip.split()) <= set(s.split()) for skip in skips)]
    options = " ".join(applicable(test["options"], current_os))
    if options:
        scenarios = [f"{s} {options}".strip() for s in scenarios]
    return scenarios

def requirements_of(test, defaults):
    """Build features a test needs: its own 'requires', else [defaults]'s."""
    if test["requires"] is not None:
        return test["requires"]
    return defaults["requires"] or []

def query_build_features(unitrace_exe):
    """Set of features the unitrace binary was built with, read from the
    "build" object of --print-options-schema. None when it cannot be
    determined; callers then run every test as before."""
    try:
        result = subprocess.run([unitrace_exe, "--print-options-schema"],
                                capture_output=True, text=True, timeout=60)
        build = json.loads(result.stdout)["build"]
    except Exception as e:
        print(f"[WARNING] Could not query build features of '{unitrace_exe}' ({e}); "
              f"running all tests without capability checks.")
        return None
    if set(build) != set(KNOWN_BUILD_FEATURES):
        print(f"[WARNING] Build features reported by '{unitrace_exe}' "
              f"({' '.join(sorted(build))}) differ from KNOWN_BUILD_FEATURES "
              f"({' '.join(sorted(KNOWN_BUILD_FEATURES))}); update test_unitrace.py.")
    return {name for name, enabled in build.items() if enabled}

def missing_features(test, defaults, features):
    if features is None:
        return []
    return sorted(set(requirements_of(test, defaults)) - features)

def test_name_matches(name, test_name):
    """Exact match, or fnmatch glob when the selector contains wildcards."""
    if any(ch in test_name for ch in "*?["):
        return fnmatch.fnmatch(name, test_name)
    return name == test_name

def build_target_of(test):
    """The ninja target of a test's workload, or None when there is no
    dedicated target (check scripts, python tests) and the whole project
    must be built. A test name is not necessarily a target: e.g.
    selective_kernels builds 'graph' and the event_reset variants build
    'event_reset'."""
    tokens = test["command"].split()
    # skip leading NAME=VALUE environment prefixes
    while tokens and "=" in tokens[0] and not tokens[0].endswith(".py"):
        tokens.pop(0)
    if not tokens or not tokens[0].endswith("run_test.py"):
        return None
    skip_next = False
    for token in tokens[1:]:
        if skip_next:
            skip_next = False
            continue
        if token in ("-e", "-t", "-n", "-c", "-s", "--scenario"):
            skip_next = True
            continue
        if token.startswith("-"):
            continue
        if "{" in token or "/" in token:
            return None
        return token
    return None

def test_group_of(test):
    """The group a tests.txt test belongs to, from its command: python-test for commands
    under python_test/, cpp-test for the rest (the fuzz tests under fuzz/ included)."""
    return "python-test" if "python_test/" in test["command"] else "cpp-test"

def is_fuzz_test(test):
    """true for a fuzz test: a [fuzz_*] block, running fuzz/replay.py."""
    return "fuzz/replay.py" in test["command"]

def resolve_unitrace_exe(test_dir, unitrace_exe=None):
    if unitrace_exe:
        return unitrace_exe
    build_dir = test_layout.unitrace_build_dir()
    return (test_layout.unitrace_exe_in(build_dir)
            or os.path.join(build_dir, test_layout.exe("unitrace")))

def build_test_command(test_entry, test_dir, scenario, bin_dir, output_dir, unitrace_exe=None, skip_golden_compare=False, unitrace_build_dir=None):
    """Expands one tests.txt command line for one scenario.

    test_entry: {"name", "cmd"}; scenario: the unitrace options, "native" or "check";
    bin_dir, output_dir: where the workloads are and where logs and results go;
    unitrace_exe: the unitrace under test (None: the default build's);
    skip_golden_compare: forwarded to run_test.py; unitrace_build_dir: the unitrace
    build, for {fuzz_bin}. Placeholders {python}, {unitrace}, {bin} and {fuzz_bin} are
    replaced; a run_test.py command gets the scenario and the directories.

    Returns the command and the extra environment set by leading NAME=VALUE tokens
    (formerly per-test ctest ENVIRONMENT properties).
    """
    tokens = [token.format(python=sys.executable,
                           unitrace=resolve_unitrace_exe(test_dir, unitrace_exe),
                           bin=bin_dir,
                           fuzz_bin=test_layout.fuzz_bin_dir(unitrace_build_dir))
              for token in test_entry["cmd"].split()]
    extra_env = {}
    while "=" in tokens[0] and not tokens[0].endswith(".py"):
        name, _, value = tokens.pop(0).partition("=")
        extra_env[name] = value
    if tokens[0].endswith("run_test.py"):
        # --scenario=<value> form: scenario values start with '-'
        tokens.insert(1, f"--scenario={scenario}")
        tokens[2:2] = ["--test-bin-dir", bin_dir, "--output-dir", output_dir,
                       "--results-subdir", test_entry["name"]]
        if unitrace_exe:
            tokens[2:2] = ["--unitrace-exe", unitrace_exe]
        if skip_golden_compare:
            tokens.insert(2, "--skip-golden-compare")
    return [sys.executable] + tokens, extra_env

# A scenario-independent check, or the native run of an application, exits with
# this status when it cannot run here (e.g. a fuzz target without clang, or a
# driver without a required extension); it is reported as Skipped.
SKIPPED_RETURN_CODE = 77

# vtune-lite options that exist only in builds with a feature (src/vtune_lite.cc
# compiles them out otherwise, so vtune-lite would reject them). A scenario using
# one is reported as Skipped when the vtune-lite under test lacks the feature.
OPTION_REQUIRES = {"--output-format": "PERFETTO"}

YELLOW = '\033[33m'
RED = '\033[31m'
RESET = '\033[0m'  # Resets text formatting to default

def scenario_missing_features(scenario, features):
    """Build features the options of one scenario need that the vtune-lite under
    test lacks (OPTION_REQUIRES). Empty when features is None (unknown build)."""
    if features is None:
        return []
    needed = {OPTION_REQUIRES[token] for token in scenario.split() if token in OPTION_REQUIRES}
    return sorted(needed - features)

def print_skipped(seq, label, reason):
    print(f"{YELLOW}{seq} : {label} : Skipped ({reason}){RESET}")

def launch_test_with_scenarios(test_entry, scenarios, test_dir, bin_dir, output_dir, seq, vtune_lite_exe=None, skip_golden_compare=False, vtune_lite_build_dir=None):
    """Runs one test: a run_test.py command natively and then once per scenario, any
    other command once ("check").

    Each run's output goes to <logs>/<test>.<scenario>.log. A check, or a native run of
    the application, exiting with SKIPPED_RETURN_CODE is reported as Skipped with the
    last line it printed (a skipped native run also skips the scenarios). If the
    native run fails, the scenarios are not run (a driver or environment problem).

    seq: the sequence number of the last result printed so far; every result line
    (Passed, Failed or Skipped) printed here takes the next number.

    Returns (results printed, passed count, failed (label, log path) pairs,
    skipped count).
    """
    test = test_entry["name"]
    failed_options = []
    skipped = 0
    passed = 0
    results = 0

    # "native" runs the app without unitrace first, as a driver/environment
    # sanity check; if it fails, skip the unitrace scenarios (not our problem).
    # Commands not using run_test.py ignore the scenario, so they run once.
    if any(token.endswith("run_test.py") for token in test_entry["cmd"].split()):
        run_list = ["native"] + scenarios
    else:
        run_list = ["check"]
    for index, cmd in enumerate(run_list):
        results += 1
        label = f"{test} {cmd}".strip()
        command, extra_env = build_test_command(test_entry, test_dir, cmd, bin_dir, output_dir, unitrace_exe, skip_golden_compare, unitrace_build_dir)
        result = subprocess.run(command, capture_output=True, text=True,
                                env={**os.environ, **extra_env},
                                cwd=os.path.dirname(os.path.abspath(__file__)))

        # One log per scenario: <logs>/<test>.<scenario>.log.
        # '.' delimits the test name from the scenario so per-test cleanup
        # cannot match tests whose names extend this one (ze_gemm vs
        # ze_gemm_metric).
        log_name = test+"."+cmd.replace('--', '_').replace('-', '_').replace(" ", "")+".log"
        logs_folder = test_layout.logs_dir(output_dir)
        os.makedirs(logs_folder, exist_ok=True)
        log_file_path = os.path.join(logs_folder, log_name)
        with open(log_file_path, 'w') as log_file:
            env_prefix = "".join(f"{k}={v} " for k, v in extra_env.items())
            log_file.write("Command: " + env_prefix + " ".join(command) + "\n")
            log_file.write(result.stdout or "")
            log_file.write(result.stderr or "")

        not_run = len(run_list) - index - 1
        if result.returncode == SKIPPED_RETURN_CODE and cmd in ("check", "native"):
            reason = (result.stdout or "").strip().splitlines()
            reason = reason[-1] if reason else "exit status 77"
            if not_run:
                # The application cannot run on this platform: no unitrace scenarios.
                reason += f"; {not_run} vtune-lite scenario(s) not run"
            skipped += 1
            print_skipped(seq + results, label, reason)
            if cmd == "native":
                break
        elif result.returncode == 0:
            passed += 1
            print(f"{seq + results} : {label} : Passed")
        else:
            failed_options.append((label, log_file_path))
            print(f"{RED}{seq + results} : {label} : Failed{RESET}")
            if cmd == "native":
                print(f"[ERROR] '{test}' failed to run natively (driver/environment issue, "
                      f"not a vtune-lite problem); its {not_run} vtune-lite scenario(s) "
                      f"were not run.")
                break
    return results, passed, failed_options, skipped

def run_tests(test_dir, test_group, bin_dir, output_dir, test_name=None, unitrace_exe=None, skip_golden_compare=False, unitrace_build_dir=None):
    """Runs the tests of one group, as tests.txt defines them for this OS.

    test_name: a name or glob to run only matching tests. Tests needing a build
    feature the vtune-lite under test lacks (a 'requires' feature, or an option of
    OPTION_REQUIRES in a scenario), or whose check exits with SKIPPED_RETURN_CODE,
    are counted as Skipped. Every result line is numbered, and the summary counts
    the same lines: Total = Passed + Failed + Skipped. Prints the summary and, for
    each failure, the errors of its log. Returns 1 if any test failed, else 0.
    """
    failed_test_flag = 0
    failed_options = []
    skipped_tests = 0
    passed_tests = 0
    seq = 0  # sequence number of the last result line printed
    current_os = platform.system()

    features = query_build_features(resolve_unitrace_exe(test_dir, unitrace_exe))
    if features is not None:
        print(f"Unitrace build features: {' '.join(sorted(features))}")

    defaults, tests = load_test_definitions()
    for test in tests:
        if test_group_of(test) != test_group:
            continue
        if test_name is not None and not test_name_matches(test["name"], test_name):
            continue
        scenarios = resolve_test(test, defaults, current_os)
        if scenarios is None:
            continue
        missing = missing_features(test, defaults, features)
        if missing:
            seq += 1
            reason = f"vtune-lite built without {' '.join(missing)}"
            skipped_tests += 1
            print_skipped(seq, test["name"], reason)
            continue
        if "run_test.py" in test["command"]:
            runnable = []
            for scenario in scenarios:
                scenario_missing = scenario_missing_features(scenario, features)
                if scenario_missing:
                    seq += 1
                    label = f"{test['name']} {scenario}"
                    reason = f"vtune-lite built without {' '.join(scenario_missing)}"
                    skipped_tests += 1
                    print_skipped(seq, label, reason)
                else:
                    runnable.append(scenario)
            if scenarios and not runnable:
                continue  # every scenario skipped: no point in the native run
            scenarios = runnable
        test_entry = {"name": test["name"], "cmd": test["command"]}
        results, passed, tests_status, skipped = launch_test_with_scenarios(test_entry, scenarios, test_dir, bin_dir, output_dir, seq, vtune_lite_exe, skip_golden_compare, vtune_lite_build_dir)
        seq += results
        passed_tests += passed
        failed_options.extend(tests_status)
        skipped_tests += skipped
    print("\n\n------------------------------------------------------------")
    print(f"Total : {seq}  Passed : {passed_tests}  Failed : {len(failed_options)}"
          f"  Skipped : {skipped_tests}")
    print("------------------------------------------------------------")
    if len(failed_options) > 0:
        print("-" * 70)
        print("\n Sub-Test Failure Report:")
        print("{:<20} {:<50} {:<30}".format("[Test Scenario]", "[Failed Test Log Path]", "[Error Messages]"))
        print("-" * 70)

        failed_test_flag = 1
        for failed_option, log_file_path in failed_options:
            error_messages = []

            if os.path.exists(log_file_path):
                try:
                    with open(log_file_path, 'r') as log_file:
                        error_block = []
                        capture_error = False

                        for line in log_file:
                            line = line.strip()
                            if '[ERROR]' in line:
                                if capture_error and error_block:
                                    # Save the previous block when a new [ERROR] is found before 'return code'
                                    error_messages.append("\n".join(error_block))
                                    error_block = []
                                capture_error = True

                            # Append lines to the current error block
                            if capture_error:
                                error_block.append(line)

                            # Stop capturing at 'return code' and save the block
                            if ('return code' in line or '<end of output>' in line) and capture_error:
                                error_messages.append("\n".join(error_block))
                                error_block = []
                                capture_error = False

                    # Handle any leftover error block
                    if capture_error and error_block:
                        error_messages.append("\n".join(error_block))

                except Exception as read_error:
                    print(f"[ERROR] reading log file {log_file_path}: {read_error}", file=sys.stderr)
            else:
                print(f"[ERROR] Log file does not exist or is empty at: {log_file_path}")

            # Format the error messages
            if error_messages:
                errors_str = "\n\n".join(error_messages)
            else:
                errors_str = "No [ERROR] found"

            # Print the error information
            print("{:<20} {:<50} {:<30}".format(failed_option, log_file_path, "\n" + errors_str))
    return failed_test_flag

def list_tests(test_group, test_name=None):
    """Print each test's command line and its resolved scenario matrix."""
    current_os = platform.system()
    defaults, tests = load_test_definitions()
    for test in tests:
        if test_group_of(test) != test_group:
            continue
        if test_name is not None and not test_name_matches(test["name"], test_name):
            continue
        scenarios = resolve_test(test, defaults, current_os)
        if scenarios is None:
            print(f"{test['name']}  [not enabled on {current_os}]")
            print(f"  command: {test['command']}")
            print()
            continue
        print(f"{test['name']}")
        print(f"  command: {test['command']}")
        print(f"  requires: {' '.join(requirements_of(test, defaults)) or 'none'}")
        if not any(token.endswith("run_test.py") for token in test["command"].split()):
            print("  scenarios: scenario-independent (single check)")
        elif scenarios == [""]:
            print("  scenarios: none (single run + native)")
        else:
            print(f"  scenarios ({len(scenarios)} + native):")
            for scenario in scenarios:
                print(f"    {scenario}")
        print()
    return 0

TEST_GROUPS = ("cpp-test", "python-test")
# The directory of each group's tests (and of its output under test/output).
GROUP_DIRS = {"cpp-test": "cpp_test", "python-test": "python_test"}

def parse_arguments():
    """Parse command-line arguments."""
    parser = argparse.ArgumentParser(description="Unitrace Test Script")

    # Optional argument for the test directory
    parser.add_argument(
        "--test-dir",
        type=str,
        default=os.path.dirname(os.path.abspath(__file__)),
        help="Path to the test directory. Defaults to the directory of this script."
    )
    parser.add_argument(
        "--test-group",
        type=str,
        choices=TEST_GROUPS,
        default="cpp-test",
        help="cpp-test or python-test group to run. default is cpp-test, "
             "which includes the fuzz tests."
    )
    # Flags for actions
    parser.add_argument(
        "--run",
        action="store_true",
        help="Run tests only."
    )
    parser.add_argument(
        "--test-name",
        type=str,
        default=None,
        help="Name of the test to run."
    )
    parser.add_argument(
        "--list",
        action="store_true",
        help="List each test with its command and resolved scenarios, without running anything."
    )
    parser.add_argument(
        "--unitrace-exe",
        type=str,
        default=None,
        help="Path to the unitrace binary. Defaults to the unitrace of the "
             "unitrace build directory (<dir>/unitrace or <dir>/bin/unitrace)."
    )
    parser.add_argument(
        "--unitrace-build-dir",
        type=str,
        default=None,
        help="Path to the unitrace build directory holding build-time "
             "artifacts the test workloads reuse (ITT library, downloaded "
             "Level Zero headers) when unitrace was built outside the "
             "standalone tools/unitrace layout. Forwarded to the workload "
             "configure step as -DUNITRACE_BUILD_ROOT. Test binaries are "
             "installed into <dir>/test/bin and logs and results are written "
             "to <dir>/test/output. Auto-detected when omitted: $UNITRACE_BUILD_DIR, "
             "the current directory or a parent inside tools/unitrace holding a "
             "unitrace build, the only built tools/unitrace/<dir> (an error if there "
             "are several), else tools/unitrace/build."
    )
    parser.add_argument(
        "--output-dir",
        type=str,
        default=None,
        help="Write logs and results to <dir>/<cpp_test|python_test> instead "
             "of <unitrace build>/test/output. Use a short path on Windows, "
             "where unitrace output paths must stay under MAX_PATH (260)."
    )
    parser.add_argument(
        "--skip-golden-compare",
        action="store_true",
        help="Skip golden-output content comparisons (for environments "
             "without validated golden files); execution and output checks "
             "still apply. Forwarded to run_test.py."
    )
    return parser.parse_args()

def run_group(args, test_group):
    """Builds (unless --run) and runs one test group: cpp-test or python-test.

    args: the parsed command line; test_group: the group. Cleans up the group's
    output, builds its tests, then runs them. For cpp-test the build is the workloads
    (CMake) and the fuzz targets (fuzz_tests.build()); a --test-name that selects
    only fuzz tests builds only the fuzz targets, one that selects none builds no
    fuzz targets. With --list, prints the group's tests instead. Returns 0 on
    success, non-zero on a build error or a failed test.
    """
    build_target = None
    matched_names = None
    build_workloads = True
    build_fuzz = test_group == "cpp-test"
    if args.test_name is not None:
        _, tests = load_test_definitions()
        group_tests = [t for t in tests if test_group_of(t) == test_group]
        matched = [t for t in group_tests
                   if test_name_matches(t["name"], args.test_name)]
        if not matched:
            print(f"[ERROR] No test matches '{args.test_name}' in group "
                  f"'{test_group}'. Available tests:")
            for t in group_tests:
                print(f"  {t['name']}")
            return 1
        # Clean up exactly the matched tests (the selector may be a glob).
        matched_names = [t["name"] for t in matched]
        # Build only what the matched tests need: the fuzz targets only for fuzz
        # tests, and only the matched workload when it is unambiguous; a test
        # name is not necessarily a ninja target (see build_target_of).
        workload_tests = [t for t in matched if not is_fuzz_test(t)]
        build_workloads = bool(workload_tests)
        build_fuzz = build_fuzz and len(workload_tests) < len(matched)
        targets = {build_target_of(t) for t in workload_tests}
        if len(targets) == 1:
            build_target = targets.pop()

    if args.list:
        return list_tests(test_group, args.test_name)

    error = test_layout.default_build_dir_error(args.unitrace_build_dir)
    if error:
        print(error)
        return 1

    test_dir = os.path.join(args.test_dir, GROUP_DIRS[test_group])
    bin_dir = test_layout.bin_dir(args.unitrace_build_dir)
    output_dir = test_layout.output_dir(args.unitrace_build_dir, os.path.basename(test_dir),
                                        args.output_dir)

    if args.run == False:
        print("Cleaning up test folder ...")
        status = clean_up_testing_folder(output_dir, matched_names)
        # Build the tests now; a failed cleanup would leave stale results behind
        if status == 0 and build_workloads:
            status = build(test_dir, build_target, args.unitrace_build_dir)
        if status == 0 and build_fuzz:
            status = fuzz_tests.build(args.unitrace_build_dir)
        if status != 0: #cleanup/build error check and return
            return status
    print("Start testing...")
    print(f"Test binaries: {bin_dir}")
    print(f"Test output:   {output_dir}")
    status = run_tests(test_dir, test_group, bin_dir, output_dir, args.test_name, args.unitrace_exe, args.skip_golden_compare, args.unitrace_build_dir)
    return(status)

def main():
    """Builds (unless --run) and runs the --test-group group; returns the exit status."""
    args = parse_arguments()
    if args.unitrace_exe:
        args.unitrace_exe = os.path.abspath(args.unitrace_exe)
    if args.unitrace_build_dir:
        args.unitrace_build_dir = os.path.abspath(args.unitrace_build_dir)
    else:
        detected = test_layout.find_unitrace_build_dir()
        # Use it only when it holds unitrace; run_group reports the error otherwise.
        if test_layout.unitrace_exe_in(detected):
            args.unitrace_build_dir = detected
    if args.unitrace_build_dir:
        if not args.unitrace_exe:
            args.unitrace_exe = test_layout.unitrace_exe_in(args.unitrace_build_dir)
        # Child scripts (run_test.py, trace_utils) resolve the same build directory.
        os.environ[test_layout.BUILD_DIR_ENV] = args.unitrace_build_dir
    args.test_dir = os.path.abspath(args.test_dir)
    return run_group(args, args.test_group)

if __name__ == "__main__":
    sys.exit(main())

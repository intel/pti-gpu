# ==============================================================
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: MIT
# =============================================================

"""The vtune-lite(1) manual page installed with the product.

A build configured with -DVTUNE_LITE_INSTALL_MAN_PAGE=ON generates
doc/vtune-lite.1.in into <prefix>/share/man/man1/vtune-lite.1. This test reads
the installed page and checks that:

  * it is installed, is a troff manual page (.TH VTUNE-LITE 1) and no
    @PLACEHOLDER@ of the template is left in it;
  * its version is the one `vtune-lite --version` prints;
  * every option `vtune-lite -h` lists is documented in it, and it documents
    no option the tool does not know;
  * it renders: `man --warnings -l` (or `groff -man`) accepts it, when one
    of them is installed.

It needs neither a GPU nor a build tree. The install prefix is, first match
wins: --install-dir, the prefix of --vtune-lite (<prefix>/bin/vtune-lite) or
the package directory of a Fusion asset beside it
(<asset>/packages/intel-vtune-lite), $VTUNE_LITE_ROOT, the prefix this test
suite is installed under and the prefix of the vtune-lite found in PATH. When
the vtune-lite under test is not an installed one (a build tree) there is
nothing to check and the test exits with status 77, reported as Skipped by
test_vtune_lite.py. So does it for an installed product without the page: the
option is off by default, and an ordinary install has none. --expect-man-page,
for the builds that are configured with the option, makes both a failure.
"""

import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys


SKIPPED_RETURN_CODE = 77
# Where CMakeLists.txt installs the page, below the install prefix.
INSTALLED_MAN_PAGE = Path("share") / "man" / "man1" / "vtune-lite.1"
# The documentation directory marks an install tree (installed_readme_test.py).
INSTALLED_DOC_DIR = Path("share") / "doc" / "vtune-lite"
# Options described in the page but, being hidden, absent from -h.
HIDDEN_OPTIONS = {"--print-options-schema"}


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def is_installed(prefix):
    return (prefix / INSTALLED_DOC_DIR).is_dir()


def find_install_dir(install_dir, vtune_lite):
    """(install prefix, how it was chosen, whether the caller named it). A
    candidate that is not an install tree gives way to the next one."""
    if install_dir:
        return Path(install_dir), "--install-dir", True
    candidates = []
    if vtune_lite:
        prefix = Path(vtune_lite).resolve().parent.parent
        candidates.append((prefix, "--vtune-lite"))
        # The Fusion asset: a flat bin/ lib/ copy of the product next to the
        # package directories; share/ is only in the package directory.
        candidates.append((prefix / "packages" / "intel-vtune-lite", "the asset's package directory"))
    if os.environ.get("VTUNE_LITE_ROOT"):
        candidates.append((Path(os.environ["VTUNE_LITE_ROOT"]), "$VTUNE_LITE_ROOT"))
    candidates.append((Path(__file__).resolve().parents[2], "the location of this test"))
    tool = shutil.which("vtune-lite")
    if tool:
        candidates.append((Path(tool).resolve().parent.parent, "vtune-lite in PATH"))
    for prefix, source in candidates:
        if is_installed(prefix):
            return prefix, source, False
    return candidates[0][0], candidates[0][1], False


def find_vtune_lite(vtune_lite, install_dir):
    for candidate in (vtune_lite, install_dir / "bin" / "vtune-lite", shutil.which("vtune-lite")):
        if candidate and Path(candidate).is_file():
            return Path(candidate)
    return None


def run(exe, *args):
    return subprocess.run([str(exe), *args], capture_output=True, text=True, timeout=60)


def help_options(exe):
    """The long options `vtune-lite -h` lists (the hidden ones are not printed)."""
    out = run(exe, "-h")
    text = out.stdout + out.stderr
    options = set(re.findall(r"^(--[a-z][a-z0-9-]*)", text, re.MULTILINE))
    require(len(options) >= 20, f"{exe} -h listed only {len(options)} options; expected the full table")
    return options


def missing_features(exe):
    """The build features (L0, OPENCL, ITT, XPTI, MPI, OMP, PERFETTO) the tool was
    built without, from --print-options-schema; options of those features are
    compiled out, so -h does not list them. None when the schema is unavailable."""
    out = run(exe, "--print-options-schema")
    try:
        build = json.loads(out.stdout)["build"]
    except (ValueError, KeyError, TypeError):
        return None
    return sorted(name for name, enabled in build.items() if not int(enabled))


def tool_version(exe):
    out = run(exe, "--version")
    match = re.search(r"\b(\d+\.\d+(?:\.\d+)?)\b", out.stdout + out.stderr)
    require(match, f"{exe} --version printed no version: {out.stdout!r} {out.stderr!r}")
    return match.group(1)


def page_options(text):
    """The long options the page documents in its .TP/.B/.BI/.BR entries. troff
    spells a dash as \\-."""
    plain = text.replace("\\-", "-")
    options = set()
    for line in plain.splitlines():
        if re.match(r"\.(B|BI|BR|TP)\b", line):
            options.update(re.findall(r"(?<![\w-])(--[a-z][a-z0-9-]*[a-z0-9])(?![\w*-])", line))
    return options


def check_render(page):
    """Render the page with man or groff, whichever is installed; its warnings
    are errors. Returns the renderer used, or None when neither exists."""
    env = dict(os.environ, MANWIDTH="80", LC_ALL="C")
    if shutil.which("man"):
        out = subprocess.run(["man", "--warnings=w", "-l", "-P", "cat", str(page)],
                             capture_output=True, text=True, env=env, timeout=60)
        require(out.returncode == 0 and "vtune-lite" in out.stdout.lower(),
                f"man -l {page} failed ({out.returncode}): {out.stderr.strip()[:300]}")
        require(not out.stderr.strip(), f"man warns about {page}: {out.stderr.strip()[:300]}")
        return "man"
    if shutil.which("groff"):
        out = subprocess.run(["groff", "-man", "-Tascii", "-ww", str(page)],
                             capture_output=True, text=True, env=env, timeout=60)
        require(out.returncode == 0 and not out.stderr.strip(),
                f"groff -man {page} failed ({out.returncode}): {out.stderr.strip()[:300]}")
        return "groff"
    return None


def check_man_page(install_dir, exe):
    page = install_dir / INSTALLED_MAN_PAGE
    require(page.is_file(), f"{page} is not installed: the build was not configured with "
                            "-DVTUNE_LITE_INSTALL_MAN_PAGE=ON")
    require(page.stat().st_size, f"{page} is empty")
    text = page.read_text(encoding="utf-8")
    header = re.search(r'^\.TH VTUNE-LITE 1 "(\S+)" "vtune-lite (\S+)"', text, re.MULTILINE)
    require(header, f"{page}: no '.TH VTUNE-LITE 1 \"<date>\" \"vtune-lite <version>\"' header")
    leftovers = sorted(set(re.findall(r"@[A-Z_]+@", text)))
    require(not leftovers, f"{page}: template placeholders left: {', '.join(leftovers)}")
    for section in ("NAME", "SYNOPSIS", "DESCRIPTION", "OPTIONS", "ENVIRONMENT", "FILES", "EXAMPLES"):
        require(re.search(rf"^\.SH {section}\b", text, re.MULTILINE), f"{page}: no .SH {section} section")

    documented = page_options(text)
    if exe:
        version = tool_version(exe)
        require(header.group(2) == version,
                f"{page} is for version {header.group(2)}, {exe} --version says {version}")
        listed = help_options(exe)
        missing = sorted(listed - documented)
        require(not missing, f"{page}: {len(missing)} option(s) of 'vtune-lite -h' not documented: "
                             f"{', '.join(missing)}")
        unknown = sorted(documented - listed - HIDDEN_OPTIONS)
        without = missing_features(exe)
        if unknown and without:
            # A reduced build: its -h cannot vouch for the options of the features
            # left out; the full builds the page ships with do.
            print(f"[INFO] built without {', '.join(without)}; not listed by -h: {', '.join(unknown)}")
        else:
            require(not unknown, f"{page} documents option(s) vtune-lite -h does not list: "
                                 f"{', '.join(unknown)}")
    renderer = check_render(page)
    return page, header.group(2), len(documented), renderer


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    where = parser.add_mutually_exclusive_group()
    where.add_argument("--install-dir", type=Path,
                       help="install prefix of vtune-lite")
    where.add_argument("--vtune-lite", type=Path, metavar="EXE",
                       help="the vtune-lite under test; its install prefix is the parent of its bin directory")
    parser.add_argument("--expect-man-page", action="store_true",
                        help="a build configured with -DVTUNE_LITE_INSTALL_MAN_PAGE=ON: "
                             "fail, rather than skip, if the page is not installed")
    args = parser.parse_args()

    install_dir, source, named = find_install_dir(args.install_dir, args.vtune_lite)
    print(f"[INFO] install prefix: {install_dir} (from {source})")
    if not args.expect_man_page:
        if not (named or is_installed(install_dir)):
            print(f"SKIPPED: vtune-lite is not installed under {install_dir}; "
                  "pass --install-dir <prefix> to check an install tree")
            return SKIPPED_RETURN_CODE
        if not (install_dir / INSTALLED_MAN_PAGE).is_file():
            print(f"SKIPPED: no manual page under {install_dir}: built without "
                  "-DVTUNE_LITE_INSTALL_MAN_PAGE=ON (pass --expect-man-page to require it)")
            return SKIPPED_RETURN_CODE

    exe = find_vtune_lite(args.vtune_lite, install_dir)
    if not exe:
        print("[INFO] no vtune-lite executable found; the version and option checks are not made")
    page, version, options, renderer = check_man_page(install_dir, exe)
    rendered = f"renders with {renderer}" if renderer else "no man/groff here to render it"
    print(f"PASS: {page} (version {version}, {options} options documented; {rendered})")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except AssertionError as error:
        print(f"FAIL: {error}", file=sys.stderr)
        sys.exit(1)

# ==============================================================
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: MIT
# =============================================================

"""The README.md installed with the product, and the files it links to.

README.md is installed at <prefix>/share/doc/unitrace/, with the images and
example files it refers to beside it. A release build is configured with
-DUNITRACE_OSS_STRIP_DOCS=ON, which leaves the text between
<!-- OSS-STRIP-BEGIN --> and <!-- OSS-STRIP-END --> out of the installed file
(cmake/OssStrip.cmake). This test reads the installed files:

  * README.md is installed and not empty;
  * every file linked from the text that is released, i.e. outside the
    OSS-STRIP blocks, is installed beside it;
  * with --expect-stripped, for a release build: no OSS-STRIP marker is left.
    A build made without the option installs the complete file, markers
    included.

It needs neither a GPU nor a build tree. The install prefix is, first match wins:
--install-dir, the prefix of --unitrace (<prefix>/bin/unitrace),
$UNITRACE_ROOT, the prefix this test suite is installed under and the prefix
of the unitrace found in PATH. When the unitrace under test is not an
installed one (a build tree) there is nothing to check and the test exits with
status 77, reported as Skipped by test_unitrace.py - unless --install-dir or
--expect-stripped says an installed README.md is expected.
"""

import argparse
import os
from pathlib import Path
import re
import shutil
import sys


SKIPPED_RETURN_CODE = 77
# Where CMakeLists.txt installs the documentation, below the install prefix.
INSTALLED_DOC_DIR = Path("share") / "doc" / "unitrace"
BEGIN = "<!-- OSS-STRIP-BEGIN -->"
END = "<!-- OSS-STRIP-END -->"
# Anything that looks like a marker, as cmake/OssStrip.cmake defines it.
MARKER_LIKE = re.compile(r"OSS[-_ ]?STRIP", re.IGNORECASE)


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def is_installed(prefix):
    """True when unitrace's documentation is installed under prefix; the
    license files have always been installed there."""
    return (prefix / INSTALLED_DOC_DIR).is_dir()


def find_install_dir(install_dir, unitrace):
    """(install prefix, how it was chosen, whether the caller named it). A
    candidate that is not an install tree gives way to the next one, so the
    unitrace of a build tree does not hide the installed test suite's own
    prefix. The prefix found in PATH comes last: it may be another release."""
    if install_dir:
        return Path(install_dir), "--install-dir", True
    candidates = []
    if unitrace:
        candidates.append((Path(unitrace).resolve().parent.parent, "--unitrace"))
    if os.environ.get("UNITRACE_ROOT"):
        candidates.append((Path(os.environ["UNITRACE_ROOT"]), "$UNITRACE_ROOT"))
    # The suite may be installed below the product, at <prefix>/tests/test.
    candidates.append((Path(__file__).resolve().parents[2], "the location of this test"))
    tool = shutil.which("unitrace")
    if tool:
        candidates.append((Path(tool).resolve().parent.parent, "unitrace in PATH"))
    for prefix, source in candidates:
        if is_installed(prefix):
            return prefix, source, False
    return candidates[0][0], candidates[0][1], False


def released_text(text, readme):
    """text without its OSS-STRIP blocks: what a release build installs."""
    kept = []
    rest = text
    while BEGIN in rest:
        head, _, rest = rest.partition(BEGIN)
        require(END in rest, f"{readme}: {BEGIN} without {END}")
        kept.append(head)
        rest = rest.partition(END)[2]
    kept.append(rest)
    return "".join(kept)


def local_links(text):
    """Targets of the Markdown links to files, outside code blocks and code spans."""
    targets = []
    fenced = False
    for line in text.splitlines():
        if line.lstrip().startswith("```"):
            fenced = not fenced
            continue
        if fenced:
            continue
        line = re.sub(r"(`+).*?\1", "", line)  # `code`, ``code with ` inside``
        for target in re.findall(r"\]\(([^)\s]+)", line):
            if re.match(r"[a-z][a-z0-9+.-]*:|#", target, re.IGNORECASE):
                continue  # a URL, or an anchor in the same file
            targets.append(target.split("#", 1)[0])
    return targets


def check_readme(install_dir, expect_stripped):
    readme = install_dir / INSTALLED_DOC_DIR / "README.md"
    require(readme.is_file(), f"{readme} is not installed")
    text = readme.read_text(encoding="utf-8")
    require(text.strip(), f"{readme} is empty")

    stripped = not MARKER_LIKE.search(text)
    if expect_stripped:
        left = sorted({line.strip() for line in text.splitlines() if MARKER_LIKE.search(line)})
        require(stripped,
                f"{readme} still has OSS-STRIP markers ({len(left)}, first: "
                f"{left[0] if left else ''}): the build was not configured with "
                "-DUNITRACE_OSS_STRIP_DOCS=ON")

    targets = local_links(released_text(text, readme))
    require(targets, f"{readme}: no link to a file found; update this test")
    # A link from the repository root ("/doc/images/x.png") only resolves on GitHub.
    missing = sorted({t for t in targets
                      if t.startswith("/") or not (readme.parent / t).is_file()})
    require(not missing,
            f"{readme}: {len(missing)} linked file(s) are not installed beside it: "
            f"{', '.join(missing[:5])}")
    return readme, len(set(targets)), stripped


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    where = parser.add_mutually_exclusive_group()
    where.add_argument("--install-dir", type=Path,
                       help="install prefix of unitrace; an installed README.md is "
                            "then required")
    where.add_argument("--unitrace", type=Path, metavar="EXE",
                       help="the unitrace under test; its install prefix is the "
                            "parent of its bin directory")
    parser.add_argument("--expect-stripped", action="store_true",
                        help="release build: fail if an OSS-STRIP marker is left, or "
                             "if no README.md is installed")
    args = parser.parse_args()

    install_dir, source, named = find_install_dir(args.install_dir, args.unitrace)
    print(f"[INFO] install prefix: {install_dir} (from {source})")
    if not (named or args.expect_stripped or is_installed(install_dir)):
        print(f"SKIPPED: unitrace is not installed under {install_dir}; "
              "pass --install-dir <prefix> to check an install tree")
        return SKIPPED_RETURN_CODE

    readme, files, stripped = check_readme(install_dir, args.expect_stripped)
    variant = ("stripped, no OSS-STRIP marker left" if stripped
               else "complete, OSS-STRIP blocks kept")
    print(f"PASS: {readme} ({variant}); its {files} linked files are installed")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except AssertionError as error:
        print(f"FAIL: {error}", file=sys.stderr)
        sys.exit(1)

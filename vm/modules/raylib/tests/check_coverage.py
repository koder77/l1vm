#!/usr/bin/env python3
"""Statically verify that the raylib module tests cover every exported API.

The raylib module wraps 605 raylib functions as ``U1 *raylib_<name>(...)`` C
wrappers (see ``../raylib.c``), each declared in ``raylib.l1h``.  The
exhaustive smoke test ``raylib_test_api.l1com`` calls every one of them with
well-formed arguments; the single exception ``raylib_open_url`` is isolated in
``raylib_test_open_url.l1com`` because it spawns a browser.

This checker parses the sources (no program execution) and confirms that the
union of the API test and the open-url test references every wrapped function.
It exits 0 when coverage is complete and 1 otherwise, printing the missing
functions.

Usage:
    ./check_coverage.py [--source ../raylib.c] [--header <raylib.l1h>]
                        [--api raylib_test_api.l1com]
                        [--open-url raylib_test_open_url.l1com]

Defaults point at the repository layout used by the other test generators.
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
DEFAULT_SOURCE = HERE.parent / "raylib.c"
DEFAULT_HEADER = HERE.parent.parent.parent.parent / "l1vm" / "include" / "raylib.l1h"
DEFAULT_API = HERE / "raylib_test_api.l1com"
DEFAULT_OPEN_URL = HERE / "raylib_test_open_url.l1com"

# A C wrapper has the exact module-entry signature used by every raylib.c
# export; this is the same pattern gen_api_test.py keys off.
WRAPPER_RE = re.compile(
    r"^U1 \*(raylib_[A-Za-z0-9_]+) "
    r"\(U1 \*sp, U1 \*sp_top, U1 \*sp_bottom, U1 \*data\)",
    re.M,
)
HEADER_FUNC_RE = re.compile(r"^\(raylib_([A-Za-z0-9_]+) func\)$", re.M)
# A call site in an .l1com source:  (arg... :raylib_name !)  or  (:raylib_name !)
CALL_RE = re.compile(r":(raylib_[A-Za-z0-9_]+)\s*!")


def parse_source(path: Path) -> set[str]:
    return set(WRAPPER_RE.findall(path.read_text(encoding="utf-8", errors="replace")))


def parse_header(path: Path) -> set[str]:
    names = HEADER_FUNC_RE.findall(path.read_text(encoding="utf-8", errors="replace"))
    return {f"raylib_{n}" for n in names}


def parse_calls(path: Path) -> set[str]:
    return set(CALL_RE.findall(path.read_text(encoding="utf-8", errors="replace")))


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--source", type=Path, default=DEFAULT_SOURCE)
    ap.add_argument("--header", type=Path, default=DEFAULT_HEADER)
    ap.add_argument("--api", type=Path, default=DEFAULT_API)
    ap.add_argument("--open-url", type=Path, default=DEFAULT_OPEN_URL)
    args = ap.parse_args()

    source_funcs = parse_source(args.source)
    header_funcs = parse_header(args.header)

    # Target = every C wrapper that also has a header declaration.  Header-only
    # entries (raylib_init and the raylib_init_mid* chunks) are module-loading
    # scaffolding, not part of the 605-function API surface.
    target = source_funcs & header_funcs

    api_calls = parse_calls(args.api)
    open_url_calls = parse_calls(args.open_url)
    covered = api_calls | open_url_calls

    missing = sorted(target - covered)
    # Reported for transparency only; extra references are not a failure.
    extra = sorted(covered - target)

    print(f"wrapped C functions (raylib.c)      : {len(source_funcs)}")
    print(f"header-declared wrappers (raylib.l1h): {len(header_funcs)}")
    print(f"API surface to cover (source ∩ header): {len(target)}")
    print(f"calls in {args.api.name:<28}: {len(api_calls & target)} of target")
    print(f"calls in {args.open_url.name:<28}: {len(open_url_calls & target)} of target")
    print(f"covered                             : {len(target & covered)}/{len(target)}")

    if extra:
        # e.g. raylib_init is called by the API test but is not part of the API
        # surface; that is expected and harmless.
        print(f"note: {len(extra)} referenced name(s) outside the target set "
              f"(module-loading scaffolding, e.g. raylib_init)")

    if missing:
        print(f"\nMISSING {len(missing)} function(s):")
        for name in missing:
            print(f"  {name}")
        return 1

    print("\nOK: every wrapped raylib function is exercised by the test suite.")
    return 0


if __name__ == "__main__":
    sys.exit(main())

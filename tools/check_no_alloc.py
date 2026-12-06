#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
"""Verify that compiled Atlas core archives reference no heap allocation, exception, or RTTI symbols."""

from __future__ import annotations

import argparse
import subprocess
import sys
from pathlib import Path


FORBIDDEN_SYMBOLS: frozenset[str] = frozenset(
    {
        "malloc",
        "calloc",
        "realloc",
        "free",
        "aligned_alloc",
        "posix_memalign",
        "strdup",
        "strndup",
        # Itanium C++ ABI allocating operator new / delete (LP64 'm' and ILP32 'j' size_t forms)
        "_Znwm",
        "_Znwj",
        "_Znam",
        "_Znaj",
        "_ZnwmSt11align_val_t",
        "_ZnwjSt11align_val_t",
        "_ZnamSt11align_val_t",
        "_ZnajSt11align_val_t",
        "_ZnwmRKSt9nothrow_t",
        "_ZnwjRKSt9nothrow_t",
        "_ZnamRKSt9nothrow_t",
        "_ZnajRKSt9nothrow_t",
        "_ZnwmSt11align_val_tRKSt9nothrow_t",
        "_ZnwjSt11align_val_tRKSt9nothrow_t",
        "_ZnamSt11align_val_tRKSt9nothrow_t",
        "_ZnajSt11align_val_tRKSt9nothrow_t",
        "_ZdlPv",
        "_ZdlPvm",
        "_ZdlPvj",
        "_ZdaPv",
        "_ZdaPvm",
        "_ZdaPvj",
        "_ZdlPvSt11align_val_t",
        "_ZdaPvSt11align_val_t",
        "_ZdlPvmSt11align_val_t",
        "_ZdlPvjSt11align_val_t",
        "_ZdaPvmSt11align_val_t",
        "_ZdaPvjSt11align_val_t",
        # Exception / RTTI runtime hooks
        "__cxa_throw",
        "__cxa_allocate_exception",
        "__cxa_begin_catch",
        "__cxa_end_cleanup",
        "__gxx_personality_v0",
        "__dynamic_cast",
    }
)


def parse_nm_output(archive_name: str, nm_stdout: str) -> list[str]:
    """Return forbidden-symbol violation strings parsed from `nm -u` stdout."""
    violations: list[str] = []
    current_obj = archive_name
    for line in nm_stdout.splitlines():
        stripped = line.strip()
        if not stripped:
            continue
        if stripped.endswith(":"):
            current_obj = stripped[:-1]
            continue
        parts = stripped.split()
        sym = parts[-1]
        base_sym = sym.split("@", 1)[0]
        if base_sym in FORBIDDEN_SYMBOLS:
            violations.append(f"{archive_name}({current_obj}): forbidden undefined symbol '{sym}'")
    return violations


def check_archive(path: Path, nm_tool: str = "nm") -> list[str]:
    proc = subprocess.run(
        [nm_tool, "-u", "--defined-only=no", str(path)],
        capture_output=True,
        text=True,
        check=False,
    )
    if proc.returncode != 0:
        proc = subprocess.run(
            [nm_tool, "-u", str(path)],
            capture_output=True,
            text=True,
            check=True,
        )
    return parse_nm_output(path.name, proc.stdout)


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(
        description="Verify zero dynamic allocation / exception / RTTI symbols in Atlas archives."
    )
    parser.add_argument("--nm", default="nm", help="Path or name of nm binary (default: nm)")
    parser.add_argument("archives", nargs="+", help="Static archive(s) or object file(s) to check")
    args = parser.parse_args(argv)

    all_violations: list[str] = []
    for item in args.archives:
        path = Path(item)
        if not path.exists():
            print(f"Missing target file: {path}", file=sys.stderr)
            return 2
        all_violations.extend(check_archive(path, args.nm))

    if all_violations:
        print("Dynamic allocation / exception / RTTI verification FAILED:", file=sys.stderr)
        for v in all_violations:
            print(f"  - {v}", file=sys.stderr)
        return 1

    print(
        f"Verified zero dynamic allocation / exception / RTTI symbols across {len(args.archives)} archive(s)."
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))

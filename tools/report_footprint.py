#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
"""Report static code (text) and RAM (data + bss) footprint for Atlas archives."""

from __future__ import annotations

import argparse
import os
import subprocess
import sys
from pathlib import Path


def archive_sizes(path: Path, size_tool: str = "size") -> tuple[int, int, int]:
    """Return (text, data, bss) totals in bytes across all objects in an archive."""
    proc = subprocess.run(
        [size_tool, "--format=berkeley", str(path)],
        capture_output=True,
        text=True,
        check=True,
    )
    text_total = 0
    data_total = 0
    bss_total = 0
    for line in proc.stdout.splitlines():
        parts = line.split()
        if len(parts) < 4 or parts[0] == "text":
            continue
        try:
            text_total += int(parts[0])
            data_total += int(parts[1])
            bss_total += int(parts[2])
        except ValueError:
            continue
    return text_total, data_total, bss_total


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(
        description="Report static code and RAM footprint for Atlas archives."
    )
    parser.add_argument("--size", default="size", help="Path or name of size binary (default: size)")
    parser.add_argument("--arch", default="", help="Optional target architecture label for heading")
    parser.add_argument("archives", nargs="+", help="Static archive(s) to measure")
    args = parser.parse_args(argv)

    rows: list[tuple[str, int, int, int]] = []
    tot_text = 0
    tot_data = 0
    tot_bss = 0

    for item in args.archives:
        path = Path(item)
        if not path.exists():
            print(f"Missing archive: {path}", file=sys.stderr)
            return 2
        t, d, b = archive_sizes(path, args.size)
        rows.append((path.name, t, d, b))
        tot_text += t
        tot_data += d
        tot_bss += b

    heading = (
        f"### Atlas Static Footprint ({args.arch}, `-Os`)"
        if args.arch
        else "### Atlas Static Footprint (`-Os`)"
    )
    lines = [
        heading,
        "",
        "| Archive | Code (`.text`) | Init Data (`.data`) | Zero RAM (`.bss`) | Flash (`.text+.data`) | Static RAM (`.data+.bss`) |",
        "|---|---:|---:|---:|---:|---:|",
    ]
    for name, t, d, b in rows:
        lines.append(f"| `{name}` | {t} B | {d} B | {b} B | {t + d} B | {d + b} B |")
    lines.append(
        f"| **Total** | **{tot_text} B** | **{tot_data} B** | **{tot_bss} B** "
        f"| **{tot_text + tot_data} B** | **{tot_data + tot_bss} B** |"
    )
    lines.append("")

    report = "\n".join(lines)
    print(report)

    summary_path = os.environ.get("GITHUB_STEP_SUMMARY")
    if summary_path:
        with Path(summary_path).open("a", encoding="utf-8") as f:
            f.write(report + "\n")

    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))

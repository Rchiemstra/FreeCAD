#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Deterministic, balanced file sharding for freecad-mcp tests/live_gui.

Partitions tests/live_gui/test_*.py into N disjoint non-empty shards sorted by
file size (LPT greedy bin-packing) so each shard has comparable runtime.
Prints pytest ``--ignore=...`` flags for files belonging to OTHER shards so
``tools/mcp/freecad-mcp/scripts/run_live_gui_tests.sh`` can run a single shard
without modifying the freecad-mcp submodule.
"""
from __future__ import annotations

import argparse
from pathlib import Path
import sys


def discover_live_gui_files(root: Path) -> list[Path]:
    live_dir = root / "tests" / "live_gui"
    if not live_dir.is_dir():
        raise SystemExit(f"live_gui directory missing: {live_dir}")
    files = sorted(live_dir.glob("test_*.py"))
    if not files:
        raise SystemExit(f"no live_gui test files found under {live_dir}")
    return files


def partition_files(root: Path, total_shards: int) -> list[list[Path]]:
    if total_shards < 1:
        raise SystemExit(f"total_shards must be >= 1, got {total_shards}")
    files = discover_live_gui_files(root)
    if total_shards > len(files):
        raise SystemExit(
            f"total_shards={total_shards} exceeds live_gui file count ({len(files)})"
        )
    # Longest-processing-time-first heuristic using file size (tie-broken by name).
    weighted = sorted(files, key=lambda p: (-p.stat().st_size, p.name))
    buckets: list[list[Path]] = [[] for _ in range(total_shards)]
    loads = [0] * total_shards
    for path in weighted:
        idx = min(range(total_shards), key=lambda i: (loads[i], i))
        buckets[idx].append(path)
        loads[idx] += max(path.stat().st_size, 1)
    for bucket in buckets:
        bucket.sort()
    return buckets


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=Path("."))
    parser.add_argument("--shard", type=int, help="1-based shard index")
    parser.add_argument("--total", type=int, default=2, help="total shard count")
    parser.add_argument("--check", action="store_true", help="validate shard partition")
    parser.add_argument(
        "--ignore-args",
        action="store_true",
        help="print --ignore=<relpath> arguments for files NOT in --shard",
    )
    args = parser.parse_args(argv)
    root = args.root.resolve()
    buckets = partition_files(root, args.total)

    if args.check:
        seen: set[Path] = set()
        for idx, bucket in enumerate(buckets, start=1):
            if not bucket:
                print(f"EMPTY SHARD {idx}/{args.total}", file=sys.stderr)
                return 1
            overlap = seen.intersection(bucket)
            if overlap:
                print(f"OVERLAPPING SHARD {idx}: {overlap}", file=sys.stderr)
                return 1
            seen.update(bucket)
            size_kb = sum(p.stat().st_size for p in bucket) / 1024.0
            print(f"shard {idx}/{args.total}: {len(bucket)} files ({size_kb:.1f} KiB)")
        print(f"total: {len(seen)} files")
        return 0

    if args.shard is None or args.shard < 1 or args.shard > args.total:
        parser.error(f"--shard must be between 1 and {args.total}")

    selected = set(buckets[args.shard - 1])
    if args.ignore_args:
        for idx, bucket in enumerate(buckets, start=1):
            if idx == args.shard:
                continue
            for path in bucket:
                print(f"--ignore={path.relative_to(root).as_posix()}")
    else:
        for path in sorted(selected):
            print(path.relative_to(root).as_posix())
    return 0


if __name__ == "__main__":
    sys.exit(main())

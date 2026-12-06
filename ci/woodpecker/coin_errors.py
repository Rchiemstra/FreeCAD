#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Reject Coin runtime/read errors, including output hidden by test runners."""

import argparse
from pathlib import Path
import re
import sys

COIN_ERROR_RE = re.compile(r"Coin (?:read )?error\b[^\r\n]*")


def require_clean(output: str) -> None:
    match = COIN_ERROR_RE.search(output)
    if match:
        raise ValueError(f"Coin error is never allowed: {match.group(0)}")


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--gui-logs", type=Path, help="pytest basetemp containing native GUI logs")
    parser.add_argument("logs", nargs="*", type=Path)
    args = parser.parse_args(argv)
    try:
        paths = args.logs
        if args.gui_logs:
            launchers = sorted(args.gui_logs.rglob("freecad_output.log"))
            if not launchers:
                raise ValueError(f"no native GUI logs in {args.gui_logs}")
            for launcher in launchers:
                paths.extend((launcher, launcher.with_name("freecad.log")))
        if not paths:
            raise ValueError("no log files supplied")
        for path in paths:
            require_clean(path.read_text(encoding="utf-8", errors="replace"))
    except (OSError, ValueError) as error:
        print(f"FATAL: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())

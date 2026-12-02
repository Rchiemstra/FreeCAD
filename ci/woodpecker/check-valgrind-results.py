#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Fail closed on Valgrind Memcheck and Helgrind XML reports.

Memcheck failures are unsuppressed invalid accesses, uninitialized values,
use-after-free, double-free, and definite, indirect, or possible leaks.
Leak_StillReachable is printed and does not fail the gate.

Helgrind failures are unsuppressed races, lock-order inversions, and
synchronization errors. A report that is missing, empty, or not FINISHED
fails. Suppression files are reported; this checker does not invent any.
"""

from __future__ import annotations

import argparse
from pathlib import Path
import re
import sys
import xml.etree.ElementTree as ET


MEMCHECK_FAIL_KINDS = frozenset({
    "InvalidRead",
    "InvalidWrite",
    "InvalidJump",
    "InvalidFree",
    "MismatchedFree",
    "Overlap",
    "InvalidMemPool",
    "UninitCondition",
    "UninitValue",
    "SyscallParam",
    "FishyValue",
    "Leak_DefinitelyLost",
    "Leak_IndirectlyLost",
    "Leak_PossiblyLost",
})
MEMCHECK_REACHABLE = frozenset({"Leak_StillReachable"})
HELGRIND_FAIL_KINDS = frozenset({
    "Race",
    "UnlockUnlocked",
    "UnlockForeign",
    "UnlockBogus",
    "PthAPIerror",
    "LockOrder",
    "Misc",
    "InvalidThread",
})
REQUIRED_HELGRIND_TOKENS = (
    "DocumentExecutionLane",
    "DocumentRecomputeCoordinator",
    "DocumentCrossDocument",
    "cancellation",
    "Shutdown",
    "PropertyTouchPublication",
    "GuiShutdown",
)


class ReportError(Exception):
    pass


def _text(node: ET.Element, path: str) -> str:
    found = node.find(path)
    if found is None or found.text is None:
        return ""
    return found.text.strip()


def parse_report(path: Path) -> ET.Element:
    if not path.is_file():
        raise ReportError(f"missing report {path}")
    raw = path.read_bytes()
    if not raw.strip():
        raise ReportError(f"empty report {path}")
    try:
        root = ET.fromstring(raw)
    except ET.ParseError as exc:
        raise ReportError(f"unreadable report {path}: {exc}") from exc
    if root.tag != "valgrindoutput":
        raise ReportError(f"{path} is not a Valgrind XML report")
    states = [_text(status, "state") for status in root.findall("status")]
    if "FINISHED" not in states:
        raise ReportError(f"{path} did not finish (states={states or ['none']})")
    return root


def _kinds(root: ET.Element) -> list[str]:
    kinds = []
    for error in root.findall("error"):
        kind = _text(error, "kind")
        if not kind:
            raise ReportError("Valgrind error is missing a kind")
        kinds.append(kind)
    return kinds


def _supp_summary(root: ET.Element) -> list[str]:
    lines = []
    for pair in root.findall("./suppcounts/pair"):
        count = _text(pair, "count")
        name = _text(pair, "name")
        if count or name:
            lines.append(f"{count or '?'} {name or '(unnamed)'}")
    return lines


def evaluate_memcheck(root: ET.Element) -> tuple[list[str], list[str]]:
    failures: list[str] = []
    reachable: list[str] = []
    for kind in _kinds(root):
        if kind in MEMCHECK_REACHABLE:
            reachable.append(kind)
        elif kind in MEMCHECK_FAIL_KINDS:
            failures.append(kind)
        elif kind.startswith("Leak_"):
            failures.append(kind)
        else:
            failures.append(kind)
    return failures, reachable


def evaluate_helgrind(root: ET.Element) -> list[str]:
    failures = []
    for kind in _kinds(root):
        if kind not in HELGRIND_FAIL_KINDS:
            failures.append(f"unclassified:{kind}")
        else:
            failures.append(kind)
    return failures


def load_expected(path: Path) -> list[str]:
    names = []
    for line in path.read_text(encoding="utf-8").splitlines():
        line = line.split("#", 1)[0].strip()
        if line:
            names.append(line.split()[0])
    if not names:
        raise ReportError(f"expected-target list {path} is empty")
    return names


def load_helgrind_targets(path: Path) -> list[tuple[str, str, str]]:
    rows = []
    for line_number, raw in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        parts = raw.split("#", 1)[0].split("\t")
        if len(parts) != 3 or not all(part.strip() for part in parts):
            raise ReportError(f"{path}:{line_number} must be binary, filter, and reason")
        rows.append((parts[0].strip(), parts[1].strip(), parts[2].strip()))
    if not rows:
        raise ReportError(f"Helgrind target list {path} is empty")
    text = path.read_text(encoding="utf-8")
    missing = [token for token in REQUIRED_HELGRIND_TOKENS if token not in text]
    if missing:
        raise ReportError("Helgrind targets omit required scenarios: " + ", ".join(missing))
    return rows


# Valgrind writes <name>.xml, or <name>.<pid>.xml through --xml-file=...%p.
# Other XML shares the directory: run-one keeps each binary's gtest results in
# <name>.gtest.xml, which pipeline 1331 read as a broken Valgrind report.
_REPORT_NAME = re.compile(r"(?P<name>[^.]+)(?P<pid>\.[0-9]+)?\.xml")


def _valgrind_reports(reports: Path, name: str | None = None) -> list[Path]:
    found = []
    for path in reports.glob("*.xml"):
        match = _REPORT_NAME.fullmatch(path.name)
        if match and path.is_file() and name in (None, match["name"]):
            found.append((match["name"], match["pid"] is not None, path.name, path))
    return [path for *_, path in sorted(found)]


def check_inventory(tool: str, reports: Path, expected: list[str]) -> int:
    failures = 0
    reachable_lines = []
    for name in expected:
        paths = _valgrind_reports(reports, name)
        if not paths:
            print(f"FATAL: missing report {reports / (name + '.xml')}", file=sys.stderr)
            failures += 1
            continue
        kinds: list[str] = []
        reachable: list[str] = []
        supps: list[str] = []
        broken = False
        for path in paths:
            try:
                root = parse_report(path)
            except ReportError as exc:
                print(f"FATAL: {exc}", file=sys.stderr)
                broken = True
                continue
            supps.extend(_supp_summary(root))
            if tool == "memcheck":
                found, still = evaluate_memcheck(root)
                kinds.extend(found)
                reachable.extend(still)
            else:
                kinds.extend(evaluate_helgrind(root))
        if tool == "memcheck":
            reachable_lines.append(f"{name}: reachable={len(reachable)} reports={len(paths)}")
        if broken:
            failures += 1
            continue
        if kinds:
            print(
                f"FATAL: {name}: {len(kinds)} unsuppressed {tool} error(s) "
                f"across {len(paths)} report(s): {sorted(set(kinds))}",
                file=sys.stderr,
            )
            failures += 1
        else:
            print(f"{name}: {tool} errors=0 reports={len(paths)} suppressions={len(supps)}")
            for line in supps:
                print(f"  suppression {line}")
    if tool == "memcheck":
        print("reachable memory (not a failure):")
        for line in reachable_lines:
            print(f"  {line}")
    if failures:
        print(f"valgrind {tool}: FAIL ({failures} report(s))", file=sys.stderr)
        return 1
    print(f"valgrind {tool}: PASS ({len(expected)} report(s))")
    return 0


def _frame_line(frame: ET.Element) -> str:
    function = _text(frame, "fn") or "??"
    filename = _text(frame, "file")
    line = _text(frame, "line")
    if filename and line:
        return f"{function} {filename}:{line}"
    obj = _text(frame, "obj")
    return f"{function} {obj}".strip()


def summarize_reports(reports: Path, name: str | None, limit: int) -> int:
    """Print a short stack for each Valgrind error so a failed step keeps evidence.

    The worker log is redirected, and --xml=yes omits the text report. The
    process then exits before the inventory checker runs, and the report
    directory is removed. This summary is what remains in the CI log.
    """
    if name:
        paths = _valgrind_reports(reports, name)
    else:
        paths = _valgrind_reports(reports)
    printed = 0
    for path in paths:
        try:
            root = parse_report(path)
        except ReportError as exc:
            print(f"VALGRIND-FRAME {path.name}: {exc}", file=sys.stderr)
            continue
        for error in root.findall("error"):
            if printed >= limit:
                print(f"VALGRIND-FRAME truncated after {limit}", file=sys.stderr)
                return 0
            kind = _text(error, "kind") or "?"
            what = _text(error, "what") or _text(error, "xwhat/text")
            print(f"VALGRIND-FRAME {path.name} {kind} {what}", file=sys.stderr)
            for frame in error.findall("./stack/frame")[:12]:
                print(f"  {_frame_line(frame)}", file=sys.stderr)
            printed += 1
    if printed == 0:
        print("VALGRIND-FRAME no errors in finished reports", file=sys.stderr)
    return 0


def check_control(path: Path, expect_kind: str | None, expect_clean: bool) -> int:
    root = parse_report(path)
    tool = _text(root, "tool") or "memcheck"
    kinds = evaluate_helgrind(root) if tool == "helgrind" else evaluate_memcheck(root)[0]
    if expect_clean:
        if kinds:
            print(f"FATAL: clean control {path} reported {sorted(set(kinds))}", file=sys.stderr)
            return 1
        print(f"control clean: PASS ({path.name})")
        return 0
    if expect_kind is None:
        raise ReportError("a negative control needs --expect-kind")
    if expect_kind not in kinds:
        print(
            f"FATAL: negative control {path} did not report {expect_kind} (saw {sorted(set(kinds)) or ['none']})",
            file=sys.stderr,
        )
        return 1
    print(f"control defect: PASS ({path.name} reported {expect_kind})")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser()
    sub = parser.add_subparsers(dest="command", required=True)

    inventory = sub.add_parser("inventory")
    inventory.add_argument("--tool", choices=("memcheck", "helgrind"), required=True)
    inventory.add_argument("--reports", type=Path, required=True)
    inventory.add_argument("--expect", type=Path, required=True)

    control = sub.add_parser("control")
    control.add_argument("--xml", type=Path, required=True)
    control.add_argument("--expect-kind")
    control.add_argument("--expect-clean", action="store_true")

    targets = sub.add_parser("helgrind-targets")
    targets.add_argument("--manifest", type=Path, required=True)

    summary = sub.add_parser("summarize")
    summary.add_argument("--reports", type=Path, required=True)
    summary.add_argument("--name")
    summary.add_argument("--limit", type=int, default=8)

    args = parser.parse_args(argv)
    try:
        if args.command == "inventory":
            expected = load_expected(args.expect)
            return check_inventory(args.tool, args.reports, expected)
        if args.command == "summarize":
            return summarize_reports(args.reports, args.name, args.limit)
        if args.command == "helgrind-targets":
            rows = load_helgrind_targets(args.manifest)
            for binary, filt, reason in rows:
                print(f"{binary} filter={filt} reason={reason}")
            print(f"helgrind targets: {len(rows)}")
            return 0
        if args.expect_clean == bool(args.expect_kind):
            print("FATAL: choose exactly one of --expect-clean and --expect-kind", file=sys.stderr)
            return 2
        return check_control(args.xml, args.expect_kind, args.expect_clean)
    except ReportError as exc:
        print(f"FATAL: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())

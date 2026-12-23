#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Fail closed on Valgrind Memcheck and Helgrind XML reports.

Memcheck failures are unsuppressed invalid accesses, uninitialized values,
use-after-free, double-free, and definite or indirect leaks.
Leak_StillReachable is printed and does not fail the gate.

Possibly lost memory is reported on its own. It is memory that only a pointer
into the middle of the block still refers to, which library pools and thread
stacks do by design. A committed baseline holds the number of blocks per
program and allocating call chain, and entries that are new or have grown are
printed with a stack. They need a look, but do not fail the gate.

Helgrind failures are unsuppressed races, lock-order inversions, and
synchronization errors. A report that is missing, empty, or not FINISHED
fails. Suppression files are reported; this checker does not invent any.
"""

from __future__ import annotations

import argparse
from collections import Counter
import os
from pathlib import Path
import re
import sys
import xml.etree.ElementTree as ET


# Every other kind fails, also one that this list does not know.
MEMCHECK_POSSIBLE = "Leak_PossiblyLost"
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
    with path.open("rb") as stream:
        if not stream.read(4096).strip():
            raise ReportError(f"empty report {path}")
        stream.seek(0)
        try:
            events = ET.iterparse(stream, events=("start", "end"))
            _, root = next(events)
            for event, node in events:
                # A GUI report is over 200 MB, nearly all of it the stacks of
                # still-reachable blocks. Only their number is used.
                if event == "end" and node.tag == "error" and _text(node, "kind") in MEMCHECK_REACHABLE:
                    for child in list(node):
                        if child.tag != "kind":
                            node.remove(child)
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
        elif kind != MEMCHECK_POSSIBLE:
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


# Frames that only say "memory was allocated". Skipping them makes a signature
# start at the code that asked for the memory.
_ALLOCATOR_FRAME = re.compile(r"(?:std|__gnu_cxx)::|allocate$|operator new|\[libstdc")
_SIGNATURE_DEPTH = 4
_BRACKET_OPERATOR = re.compile(r"operator(?:\(\)|->\*?|<=>|<<=?|>>=?|[<>]=?)")
_HIDE_BRACKETS = str.maketrans("<>()", "\1\2\3\4")
_SHOW_BRACKETS = str.maketrans("\1\2\3\4", "<>()")


def _short_function(name: str) -> str:
    """Drop template arguments, parameters and the return type."""
    text = name.replace("(anonymous namespace)", "{anonymous}")
    text = _BRACKET_OPERATOR.sub(lambda match: match[0].translate(_HIDE_BRACKETS), text)
    kept = []
    depth = 0
    for char in text:
        if char in "<(":
            depth += 1
        elif char in ">)":
            depth = max(0, depth - 1)
        elif depth == 0:
            kept.append(char)
    short = "".join(kept).strip()
    if "operator" in short:
        short = re.sub(r"^(?:[^ ]+ )+(?=[^ ]*operator)", "", short.removesuffix(" const"))
    else:
        short = short.removesuffix(" const").split(" ")[-1]
    return short.translate(_SHOW_BRACKETS) or name


def _signature(error: ET.Element) -> str:
    """Name the allocating call chain without addresses, lines or versions."""
    names: list[str] = []
    allocators: list[str] = []
    for frame in error.findall("./stack/frame"):
        library = _text(frame, "obj").rsplit("/", 1)[-1]
        if library.startswith("vgpreload"):
            continue
        function = _text(frame, "fn")
        if function:
            short = _short_function(function)
        else:
            short = "[" + re.sub(r"(?:-[0-9].*)?\.so.*", ".so", library or "unknown") + "]"
        chosen = allocators if _ALLOCATOR_FRAME.match(short) else names
        if not chosen or chosen[-1] != short:
            chosen.append(short)
        if len(names) == _SIGNATURE_DEPTH:
            break
    return " < ".join(names or allocators[:_SIGNATURE_DEPTH] or ["(no stack)"])


def possibly_lost(root: ET.Element) -> dict[str, tuple[int, ET.Element]]:
    """Blocks and one example per signature in the report of one process."""
    found: dict[str, tuple[int, ET.Element]] = {}
    for error in root.findall("error"):
        if _text(error, "kind") == MEMCHECK_POSSIBLE:
            signature = _signature(error)
            blocks, example = found.get(signature, (0, error))
            found[signature] = (blocks + int(_text(error, "xwhat/leakedblocks") or 1), example)
    return found


def merge_possibly_lost(
    into: dict[str, tuple[int, ET.Element]], found: dict[str, tuple[int, ET.Element]]
) -> None:
    """Keep the largest count of one process: more workers are not more leaks."""
    for signature, (blocks, example) in found.items():
        if signature not in into or blocks > into[signature][0]:
            into[signature] = (blocks, example)


def load_baseline(path: Path) -> dict[str, dict[str, int]]:
    if not path.is_file():
        raise ReportError(f"missing possibly-lost baseline {path}")
    baseline: dict[str, dict[str, int]] = {}
    for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        if not line.strip() or line.startswith("#"):
            continue
        parts = line.split("\t")
        if len(parts) != 3 or not parts[1].isdigit():
            raise ReportError(f"{path}:{number} must be program, blocks, and call chain")
        baseline.setdefault(parts[0], {})[parts[2]] = int(parts[1])
    return baseline


_EVERY_PROGRAM = "*"
_BASELINE_HEADER = """\
# Possibly lost blocks that Memcheck reported when this file was written, as
# program, blocks, and allocating call chain (innermost first), separated by
# tabs. "*" holds what at least three programs have in common; a line with the
# program's name goes before it. The memcheck step prints entries that are new
# or have grown and does not fail on them: find out why, fix what is a leak, and
# add only what is explained. To regenerate from the reports of one or more runs:
#   check-valgrind-results.py possibly-lost --build-dir DIR --reports DIR... --output FILE
# Supply the original build directory path recorded in the reports.
"""


def write_baseline(reports: list[Path], output: Path, build_dir: Path) -> int:
    build_dir = Path(os.path.abspath(build_dir))
    programs: dict[str, dict[str, tuple[int, ET.Element]]] = {}
    for directory in reports:
        for path in _valgrind_reports(directory):
            name = _REPORT_NAME.fullmatch(path.name)["name"]
            if name.startswith("control-"):
                continue
            try:
                root = parse_report(path)
                if not recorded_build_executable(root, path, build_dir):
                    continue
            except ReportError as exc:
                print(f"skipped: {exc}", file=sys.stderr)
                continue
            merge_possibly_lost(programs.setdefault(name, {}), possibly_lost(root))
    if not programs:
        raise ReportError("no report to write a baseline from")
    counts: dict[str, Counter[int]] = {}
    for found in programs.values():
        for key, (blocks, _) in found.items():
            counts.setdefault(key, Counter())[blocks] += 1
    shared = {}
    for key, seen in counts.items():
        blocks, times = seen.most_common(1)[0]
        if times >= 3:
            shared[key] = blocks
    lines = [f"{_EVERY_PROGRAM}\t{shared[key]}\t{key}" for key in sorted(shared)]
    for name, found in sorted(programs.items()):
        lines += [
            f"{name}\t{found[key][0]}\t{key}"
            for key in sorted(found)
            if found[key][0] != shared.get(key)
        ]
    output.write_text(_BASELINE_HEADER + "".join(f"{line}\n" for line in lines), encoding="utf-8")
    print(f"possibly lost: wrote {len(lines)} entries from {len(programs)} program(s) to {output}")
    return 0


def report_possibly_lost(
    observed: dict[str, dict[str, tuple[int, ET.Element]]],
    baseline: dict[str, dict[str, int]],
    stacks: int = 20,
) -> None:
    print("possibly lost memory (reported, not a failure):")
    suspects = []
    for name, found in observed.items():
        known = {**baseline.get(_EVERY_PROGRAM, {}), **baseline.get(name, {})}
        new = [key for key in found if key not in known]
        grown = [key for key in found if key in known and found[key][0] > known[key]]
        print(
            f"  {name}: entries={len(found)} blocks={sum(count for count, _ in found.values())} "
            f"new={len(new)} increased={len(grown)}"
        )
        suspects += [("NEW", name, key, 0) for key in new]
        suspects += [("INCREASED", name, key, known[key]) for key in grown]
    for index, (label, name, key, before) in enumerate(suspects):
        count, example = observed[name][key]
        print(f"POSSIBLY-LOST {label} {name} blocks={count} baseline={before}: {key}")
        if index < stacks:
            for frame in example.findall("./stack/frame")[:16]:
                print(f"    {_frame_line(frame)}")
    if suspects:
        print(f"possibly lost: {len(suspects)} new or increased entries need a look")


def checked_build_dir(build_dir: Path | None) -> Path:
    if build_dir is None or not build_dir.is_dir():
        raise ReportError("Memcheck requires an existing --build-dir")
    return build_dir.resolve(strict=True)


def check_inventory(
    tool: str, reports: Path, expected: list[str], baseline: dict[str, dict[str, int]] | None = None,
    build_dir: Path | None = None,
) -> int:
    if tool == "memcheck":
        build_dir = checked_build_dir(build_dir)
    failures = 0
    reachable_lines = []
    possible: dict[str, dict[str, tuple[int, ET.Element]]] = {}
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
        in_scope = 0
        for path in paths:
            try:
                root = parse_report(path)
                if tool == "memcheck":
                    exe = report_executable(root, path)
                    if not exe.is_relative_to(build_dir):
                        print(f"{name}: system helper {exe} (report {path.name})")
                        continue
                    in_scope += 1
            except ReportError as exc:
                print(f"FATAL: {exc}", file=sys.stderr)
                broken = True
                continue
            supps.extend(_supp_summary(root))
            if tool == "memcheck":
                found, still = evaluate_memcheck(root)
                kinds.extend(found)
                reachable.extend(still)
                merge_possibly_lost(possible.setdefault(name, {}), possibly_lost(root))
            else:
                kinds.extend(evaluate_helgrind(root))
        if tool == "memcheck" and not in_scope:
            print(f"FATAL: {name}: no report for an executable under {build_dir}", file=sys.stderr)
            broken = True
        report_count = in_scope if tool == "memcheck" else len(paths)
        if tool == "memcheck":
            reachable_lines.append(f"{name}: reachable={len(reachable)} reports={report_count}")
        if broken:
            failures += 1
            continue
        if kinds:
            print(
                f"FATAL: {name}: {len(kinds)} unsuppressed {tool} error(s) "
                f"across {report_count} report(s): {sorted(set(kinds))}",
                file=sys.stderr,
            )
            failures += 1
        else:
            print(f"{name}: {tool} errors=0 reports={report_count} suppressions={len(supps)}")
            for line in supps:
                print(f"  suppression {line}")
    if tool == "memcheck":
        print("reachable memory (not a failure):")
        for line in reachable_lines:
            print(f"  {line}")
        if baseline is not None:
            report_possibly_lost(possible, baseline)
    if failures:
        print(f"valgrind {tool}: FAIL ({failures} report(s))", file=sys.stderr)
        return 1
    print(f"valgrind {tool}: PASS ({len(expected)} report(s))")
    return 0


def recorded_executable(root: ET.Element, report: Path) -> Path:
    """Read the uniquely identified executable path from the report."""
    args = root.findall("./args")
    argv = args[0].findall("./argv") if len(args) == 1 else []
    exes = argv[0].findall("./exe") if len(argv) == 1 else []
    text = exes[0].text.strip() if len(exes) == 1 and exes[0].text else ""
    exe = Path(text)
    if not text or not exe.is_absolute() or len(exes[0]) != 0:
        raise ReportError(f"{report}: missing or ambiguous executable provenance")
    return exe


def recorded_build_executable(root: ET.Element, report: Path, build_dir: Path) -> bool:
    # Archived reports outlive the fetched build. Compare path components
    # without resolving links or requiring the original filesystem.
    exe = Path(os.path.normpath(recorded_executable(root, report)))
    return exe.is_relative_to(build_dir)


def report_executable(root: ET.Element, report: Path) -> Path:
    """Resolve the uniquely identified executable for the live inventory."""
    exe = recorded_executable(root, report)
    try:
        exe = exe.resolve(strict=True)
    except (OSError, RuntimeError) as exc:
        raise ReportError(f"{report}: cannot resolve executable {exe}: {exc}") from exc
    if not exe.is_file():
        raise ReportError(f"{report}: executable is not a file: {exe}")
    return exe


def _frame_line(frame: ET.Element) -> str:
    function = _text(frame, "fn") or "??"
    filename = _text(frame, "file")
    line = _text(frame, "line")
    if filename and line:
        return f"{function} {filename}:{line}"
    obj = _text(frame, "obj")
    return f"{function} {obj}".strip()


def summarize_reports(reports: Path, name: str | None, limit: int, build_dir: Path) -> int:
    """Print a short stack for each error that fails, so a failed step keeps evidence.

    The worker log is redirected, and --xml=yes omits the text report. The
    process then exits before the inventory checker runs, and the report
    directory is removed. This summary is what remains in the CI log.
    """
    build_dir = Path(os.path.abspath(build_dir))
    if name:
        paths = _valgrind_reports(reports, name)
    else:
        # The negative control is wrong on purpose and has its own check.
        paths = [
            path for path in _valgrind_reports(reports) if not path.name.startswith("control-")
        ]
    printed = 0
    for path in paths:
        try:
            root = parse_report(path)
            if _text(root, "tool") == "memcheck" and not recorded_build_executable(root, path, build_dir):
                continue
        except ReportError as exc:
            print(f"VALGRIND-FRAME {path.name}: {exc}", file=sys.stderr)
            continue
        for error in root.findall("error"):
            if printed >= limit:
                print(f"VALGRIND-FRAME truncated after {limit}", file=sys.stderr)
                return 0
            kind = _text(error, "kind") or "?"
            if kind in MEMCHECK_REACHABLE or kind == MEMCHECK_POSSIBLE:
                continue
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
    inventory.add_argument("--possibly-lost-baseline", type=Path)
    inventory.add_argument("--build-dir", type=Path)

    possible = sub.add_parser("possibly-lost")
    possible.add_argument("--build-dir", type=Path, required=True)
    possible.add_argument("--reports", type=Path, nargs="+", required=True)
    possible.add_argument("--output", type=Path, required=True)

    control = sub.add_parser("control")
    control.add_argument("--xml", type=Path, required=True)
    control.add_argument("--expect-kind")
    control.add_argument("--expect-clean", action="store_true")

    targets = sub.add_parser("helgrind-targets")
    targets.add_argument("--manifest", type=Path, required=True)

    summary = sub.add_parser("summarize")
    summary.add_argument("--build-dir", type=Path, required=True)
    summary.add_argument("--reports", type=Path, required=True)
    summary.add_argument("--name")
    summary.add_argument("--limit", type=int, default=8)

    args = parser.parse_args(argv)
    try:
        if args.command == "inventory":
            expected = load_expected(args.expect)
            baseline = args.possibly_lost_baseline
            return check_inventory(
                args.tool, args.reports, expected, None if baseline is None else load_baseline(baseline),
                args.build_dir,
            )
        if args.command == "possibly-lost":
            return write_baseline(args.reports, args.output, args.build_dir)
        if args.command == "summarize":
            return summarize_reports(args.reports, args.name, args.limit, args.build_dir)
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

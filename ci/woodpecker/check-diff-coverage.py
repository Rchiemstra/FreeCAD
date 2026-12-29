#!/usr/bin/env python3
"""Diff-line coverage gate.

Measures PR-modified C/C++ and Python lines only. C/C++ coverage comes from
gcov JSON (GCC) or llvm-cov export JSON (Clang). Python coverage comes from
coverage.py JSON. New or changed executable lines, and the branches on those
lines, must each be at least 85 percent covered, separately for FreeCAD code
(src/) and for CI tooling (everything else). Changed test files run but are
not scored. GCC's exception-edge branches are not counted; explicit
exception-handling code is. A changed executable line without coverage data
counts as unmeasured and fails the gate. The four parser files that flex and
bison write (see _GENERATED_SOURCES) are not measured.
"""

from __future__ import annotations

import argparse
import ast
from concurrent.futures import ThreadPoolExecutor, as_completed
from dataclasses import dataclass, field
import gzip
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import time

# The tests and "python3 -I" load this file without its folder on the path.
sys.path.insert(0, str(Path(__file__).resolve().parent))
import cpp_statements  # noqa: E402
from coin_errors import require_clean  # noqa: E402

THRESHOLD_PERCENT = 85
_CPP_SUFFIXES = (".c", ".cc", ".cpp", ".cxx")
_HEADER_SUFFIXES = (".h", ".hh", ".hpp", ".hxx")
_PY_SUFFIXES = (".py", ".pyi")
_SOURCE_SUFFIXES = _CPP_SUFFIXES + _HEADER_SUFFIXES + _PY_SUFFIXES
_SKIP_PREFIXES = ("src/3rdParty/", "src/3rdparty/")
# C/C++ under ci/ are gate fixtures such as the Valgrind controls. The gate
# scripts compile them with g++ outside CMake, so this tool cannot
# instrument them; their own positive and negative controls exercise them.
_NATIVE_SKIP_PREFIXES = ("ci/",)
# Written by flex and bison from Expression.l/.y and Quantity.l/.y. They are
# included by Expression.cpp and Quantity.cpp, so the build has no compile
# command for them and a change in them could never be measured. Exact names
# only: every other file, also one with the same suffix, stays measured.
_GENERATED_SOURCES = frozenset({
    "src/App/Expression.lex.c",
    "src/App/Expression.tab.c",
    "src/Base/Quantity.lex.c",
    "src/Base/Quantity.tab.c",
})
# The multi-config CMake build fixture is measured by its own isolated run,
# not skipped or treated as unscored test code.
_MULTICONFIG_FIXTURE_PREFIX = "tests/multiconfig/fixture/"
_MULTICONFIG_FEATURE_TEST = "tests/multiconfig/test_cmd_imports.py"
# Scored groups. Each must reach the threshold on its own, so well-tested CI
# tooling cannot carry untested FreeCAD code over the line, or the reverse.
GROUPS = ("freecad", "tooling")
_FREECAD_PREFIXES = ("src/",)
# Test code. The runners still receive and execute it; its own lines are not
# scored, because they would raise the result without testing product code.
# Directory names: test, tests, and FreeCAD's module suites such as parttests,
# SketcherTests, OpenSCADTest, femtest. Not words like "latest" or "fastest".
_TEST_DIR = re.compile(r"(?i:tests?|.*tests)|.*[A-Za-z0-9]Test|femtest")
_TEST_FILE = re.compile(r"^(test_.*\.py|Test[A-Z].*\.py|conftest\.py|.*_test\.[^.]+)$")


@dataclass
class LineCov:
    count: int = 0
    branches: list[int] = field(default_factory=list)


@dataclass(frozen=True)
class Report:
    line_covered: int
    line_total: int
    branch_covered: int
    branch_total: int
    missing: tuple[str, ...]
    ok: bool
    unmeasured: int = 0


def meets(covered: int, total: int, percent: int = THRESHOLD_PERCENT) -> bool:
    if total < 0 or covered < 0:
        raise ValueError("coverage counts must be non-negative")
    if total == 0:
        return True
    return covered * 100 >= percent * total


def parse_added_lines(diff_text: str) -> dict[str, set[int]]:
    """Return new-file line numbers added or modified by a unified diff."""
    changed: dict[str, set[int]] = {}
    path: str | None = None
    new_line = 0
    skipping_binary = False
    for raw in diff_text.splitlines():
        if raw.startswith("diff --git "):
            path = None
            skipping_binary = False
            continue
        if raw.startswith("Binary files "):
            skipping_binary = True
            path = None
            continue
        if raw.startswith("+++ "):
            name = raw[4:].strip()
            if name == "/dev/null" or skipping_binary:
                path = None
            else:
                if name.startswith("b/"):
                    name = name[2:]
                path = name
                changed.setdefault(path, set())
            continue
        if path is None or raw.startswith("--- "):
            continue
        match = re.match(r"^@@ -\d+(?:,\d+)? \+(\d+)(?:,\d+)? @@", raw)
        if match:
            new_line = int(match.group(1))
            continue
        if raw.startswith("+"):
            changed[path].add(new_line)
            new_line += 1
            continue
        if raw.startswith("-"):
            continue
        if raw.startswith("\\"):
            continue
        new_line += 1
    return {name: lines for name, lines in changed.items() if lines}


def measured_sources(changed: dict[str, set[int]]) -> dict[str, set[int]]:
    selected: dict[str, set[int]] = {}
    for name, lines in changed.items():
        suffix = Path(name).suffix.lower()
        if suffix not in _SOURCE_SUFFIXES:
            continue
        posix = name.replace("\\", "/")
        if posix.startswith(_SKIP_PREFIXES):
            continue
        if suffix not in _PY_SUFFIXES and posix.startswith(_NATIVE_SKIP_PREFIXES):
            continue
        if posix in _GENERATED_SOURCES:
            continue
        selected[posix] = set(lines)
    return selected


def _merge_line(existing: LineCov, count: int, branches: list[int]) -> None:
    existing.count = max(existing.count, count)
    if not existing.branches:
        existing.branches = list(branches)
        return
    if branches and len(existing.branches) == len(branches):
        existing.branches = [max(left, right) for left, right in zip(existing.branches, branches)]
    elif branches:
        existing.branches.extend(branches)


def _repo_key(candidate: str, repo_root: Path | None, known: set[str]) -> str:
    text = candidate.replace("\\", "/")
    if repo_root is not None:
        root = repo_root.resolve().as_posix().rstrip("/")
        try:
            resolved = Path(text).resolve().as_posix()
        except OSError:
            resolved = text
        if resolved == root or resolved.startswith(root + "/"):
            return resolved[len(root) + 1 :]
    if text in known:
        return text
    # A report written elsewhere: its root is unknown, so compare the ends. The
    # tests mirror the source tree, so tests/src/App/X.cpp is not src/App/X.cpp.
    matches = [
        name
        for name in known
        if text.endswith("/" + name)
        and not _TEST_DIR.fullmatch(text[: -len(name) - 1].rsplit("/", 1)[-1])
    ]
    if len(matches) == 1:
        return matches[0]
    return text


def is_test_file(name: str) -> bool:
    posix = name.replace("\\", "/")
    if (
        posix.startswith(_MULTICONFIG_FIXTURE_PREFIX)
        and Path(posix).suffix.lower() in _CPP_SUFFIXES + _HEADER_SUFFIXES
    ):
        return False
    parts = posix.split("/")
    if any(_TEST_DIR.fullmatch(part) for part in parts[:-1]):
        return True
    return bool(_TEST_FILE.match(parts[-1]))


def group_of(name: str) -> str:
    return "freecad" if name.replace("\\", "/").startswith(_FREECAD_PREFIXES) else "tooling"


def load_gcov_json(payload: dict, repo_root: Path | None = None, known: set[str] | None = None) -> dict[str, dict[int, LineCov]]:
    known = known or set()
    files: dict[str, dict[int, LineCov]] = {}
    for entry in payload.get("files", []):
        name = _repo_key(str(entry.get("file", "")), repo_root, known)
        lines = files.setdefault(name, {})
        for line in entry.get("lines", []):
            number = int(line.get("line_number", 0))
            if number <= 0:
                continue
            # GCC flags the edge from a call to its exception landing pad as
            # "throw". Every call that may throw gets one, so it measures the
            # compiler, not the change. Explicit if/throw/catch logic keeps
            # its branches (they carry no flag) and its lines stay scored.
            # Without the flag (older gcov) every branch is kept.
            branches = [
                int(branch.get("count", 0))
                for branch in line.get("branches", [])
                if branch.get("throw") is not True
            ]
            slot = lines.setdefault(number, LineCov())
            _merge_line(slot, int(line.get("count", 0)), branches)
    return files


def _segment_lines(segments: list) -> dict[int, int]:
    """Map a source line to the highest counted llvm-cov segment on it."""
    counts: dict[int, int] = {}
    seen: set[int] = set()
    for segment in segments:
        if not isinstance(segment, list) or len(segment) < 4:
            continue
        line = int(segment[0])
        count = int(segment[2])
        has_count = bool(segment[3])
        if line <= 0 or not has_count:
            continue
        seen.add(line)
        counts[line] = max(counts.get(line, 0), count)
    return {line: counts.get(line, 0) for line in seen}


def _llvm_branches(raw_branches: list) -> dict[int, list[int]]:
    grouped: dict[int, list[int]] = {}
    for branch in raw_branches:
        if isinstance(branch, dict):
            line = int(branch.get("line", branch.get("line_start", 0)))
            count = int(branch.get("count", branch.get("execution_count", 0)))
            if line > 0:
                grouped.setdefault(line, []).append(count)
            continue
        if not isinstance(branch, list) or len(branch) < 5:
            continue
        line = int(branch[0])
        if line <= 0:
            continue
        taken = int(branch[4])
        grouped.setdefault(line, []).append(taken)
        if len(branch) >= 6:
            grouped[line].append(int(branch[5]))
    return grouped


def load_llvm_cov_json(payload: dict, repo_root: Path | None = None, known: set[str] | None = None) -> dict[str, dict[int, LineCov]]:
    known = known or set()
    files: dict[str, dict[int, LineCov]] = {}
    data = payload.get("data", [])
    if not data and "files" in payload:
        data = [{"files": payload.get("files", [])}]
    for chunk in data:
        for entry in chunk.get("files", []):
            name = _repo_key(str(entry.get("filename", entry.get("file", ""))), repo_root, known)
            lines = files.setdefault(name, {})
            counts = _segment_lines(entry.get("segments", []))
            branches = _llvm_branches(entry.get("branches", []))
            for number, count in counts.items():
                slot = lines.setdefault(number, LineCov())
                _merge_line(slot, count, branches.get(number, []))
            for number, branch_counts in branches.items():
                slot = lines.setdefault(number, LineCov())
                _merge_line(slot, slot.count, branch_counts)
    return files


def load_coverage_py_json(payload: dict, repo_root: Path | None = None, known: set[str] | None = None) -> dict[str, dict[int, LineCov]]:
    known = known or set()
    files: dict[str, dict[int, LineCov]] = {}
    for name, entry in payload.get("files", {}).items():
        key = _repo_key(str(name), repo_root, known)
        lines = files.setdefault(key, {})
        executed = {int(number) for number in entry.get("executed_lines", [])}
        missing = {int(number) for number in entry.get("missing_lines", [])}
        branch_hits: dict[int, list[int]] = {}
        for source, _dest in entry.get("executed_branches", []):
            branch_hits.setdefault(int(source), []).append(1)
        for source, _dest in entry.get("missing_branches", []):
            branch_hits.setdefault(int(source), []).append(0)
        for number in executed | missing | set(branch_hits):
            slot = lines.setdefault(number, LineCov())
            _merge_line(slot, 1 if number in executed else 0, branch_hits.get(number, []))
    return files


def merge_coverage(*maps: dict[str, dict[int, LineCov]]) -> dict[str, dict[int, LineCov]]:
    merged: dict[str, dict[int, LineCov]] = {}
    for one in maps:
        for name, lines in one.items():
            dest = merged.setdefault(name, {})
            for number, line in lines.items():
                slot = dest.setdefault(number, LineCov())
                _merge_line(slot, line.count, line.branches)
    return merged


def _looks_like_code(text: str) -> bool:
    """True when a source line can produce executable code.

    Blank lines, comments, preprocessor lines, and structural punctuation are
    not executable. A changed line the coverage tool did not report is missing
    instrumentation only when this returns true. A tool that did report the
    line is authoritative: that line is executable even if this heuristic
    would have skipped it.
    """
    stripped = text.strip()
    if not stripped or stripped.startswith(("//", "#", "/*", "*/", '"""', "'''")):
        return False
    # A comment block continues with "*" and a space. "*out = value;" is code.
    if stripped == "*" or (stripped.startswith("*") and stripped[1] in " \t*/"):
        return False
    if stripped in {"{", "}", "};", "public:", "private:", "protected:"}:
        return False
    # A prototype or extern declaration has no body for gcov to count.
    if stripped.startswith("extern ") and stripped.endswith(";"):
        return False
    if re.fullmatch(r"[{}();,\s]+", stripped):
        return False
    return True


def _first_line(node: ast.AST) -> int:
    if isinstance(node, ast.match_case):
        return node.pattern.lineno
    decorators = getattr(node, "decorator_list", ())
    return min([node.lineno, *(decorator.lineno for decorator in decorators)])


def _python_statement_lines(text: list[str]) -> dict[int, int] | None:
    """Map each line of a Python file to the first line of its statement.

    coverage.py reports a statement on its first line only. The other lines
    of a multi-line statement inherit that line's result. Lines missing from
    the map cannot execute: docstrings, "else:", "finally:". A compound
    statement owns only its header; its body lines are statements of their
    own. None when the file does not parse here, so the caller falls back to
    _looks_like_code.
    """
    try:
        tree = ast.parse("\n".join(text))
    except (SyntaxError, ValueError):
        return None
    docstrings: set[int] = set()
    for node in ast.walk(tree):
        if isinstance(node, (ast.Module, ast.ClassDef, ast.FunctionDef, ast.AsyncFunctionDef)):
            body = node.body
            if (
                body
                and isinstance(body[0], ast.Expr)
                and isinstance(body[0].value, ast.Constant)
                and isinstance(body[0].value.value, str)
            ):
                docstrings.add(id(body[0]))
    starts: dict[int, int] = {}

    def claim(first: int, last: int) -> None:
        for number in range(first, last + 1):
            starts.setdefault(number, first)

    for node in ast.walk(tree):
        if id(node) in docstrings:
            continue
        if not isinstance(node, (ast.stmt, ast.ExceptHandler, ast.match_case)):
            continue
        first = node.pattern.lineno if isinstance(node, ast.match_case) else node.lineno
        children = node.cases if isinstance(node, ast.Match) else getattr(node, "body", None)
        if children:
            last = max(first, _first_line(children[0]) - 1)
        else:
            last = getattr(node, "end_lineno", None) or first
        claim(first, last)
        for decorator in getattr(node, "decorator_list", ()):
            claim(decorator.lineno, decorator.end_lineno or decorator.lineno)
    return starts


class _PythonLines:
    """Result of a Python line that coverage.py did not report."""

    def __init__(self, starts: dict[int, int], reported: dict[int, LineCov]) -> None:
        self.starts = starts
        self.reported = reported

    def count(self, number: int) -> int | None:
        """The run count, or None for a line that cannot execute."""
        first = self.starts.get(number)
        if first is None:
            return None
        if first not in self.reported:
            raise LookupError(number)
        return self.reported[first].count


class _CppLines:
    """Result of a C++ line that gcov did not report.

    A line inside a statement that gcov reported elsewhere takes the lowest
    count of that statement. A declaration has no code. Everything else is
    missing data, such as a template that no test instantiates.
    """

    def __init__(self, text: list[str], reported: dict[int, LineCov]) -> None:
        self.statements = cpp_statements.statements_by_line("\n".join(text))
        self.reported = reported
        self.compiled_blocks = {
            statement.block
            for number in reported
            for statement in self.statements.get(number, ())
        }

    def count(self, number: int) -> int | None:
        """The run count, or None for a line that cannot execute."""
        counts = []
        for statement in self.statements.get(number, ()):
            if statement.kind == cpp_statements.DECLARATION:
                continue
            known = [self.reported[line].count for line in statement.lines if line in self.reported]
            if known:
                counts.append(min(known))
            elif statement.kind == cpp_statements.CODE or statement.block not in self.compiled_blocks:
                raise LookupError(number)
        return min(counts, default=None)


def _line_results(name: str, text: list[str] | None, reported: dict[int, LineCov]) -> _PythonLines | _CppLines | None:
    if text is None:
        return None
    if name.endswith(_PY_SUFFIXES):
        starts = _python_statement_lines(text)
        return None if starts is None else _PythonLines(starts, reported)
    return _CppLines(text, reported)


def _source_line(sources: dict[str, list[str]], name: str, number: int) -> str | None:
    text = sources.get(name)
    if text is None or not (0 < number <= len(text)):
        return None
    return text[number - 1]


def evaluate(
    changed: dict[str, set[int]],
    coverage: dict[str, dict[int, LineCov]],
    sources: dict[str, list[str]],
    percent: int = THRESHOLD_PERCENT,
) -> Report:
    line_covered = 0
    line_total = 0
    branch_covered = 0
    branch_total = 0
    unmeasured = 0
    missing: list[str] = []
    for name in sorted(changed):
        file_lines = coverage.get(name) or {}
        numbers = changed[name]
        results = _line_results(name, sources.get(name), file_lines)
        for number in sorted(numbers):
            line = file_lines.get(number)
            if line is None:
                content = _source_line(sources, name, number)
                # No source text, or source that can execute: the report is
                # incomplete. Do not treat that as a non-executable line.
                if content is not None and not _looks_like_code(content):
                    continue
                if results is not None:
                    try:
                        count = results.count(number)
                    except LookupError:
                        pass
                    else:
                        # Its branches are counted on the reported line.
                        if count is not None:
                            line_total += 1
                            line_covered += count > 0
                            if not count:
                                missing.append(f"{name}:{number} line uncovered")
                        continue
                unmeasured += 1
                line_total += 1
                missing.append(f"{name}:{number} unmeasured line")
                continue
            line_total += 1
            if line.count > 0:
                line_covered += 1
            else:
                missing.append(f"{name}:{number} line uncovered")
            if not line.branches:
                continue
            taken = sum(1 for count in line.branches if count > 0)
            branch_total += len(line.branches)
            branch_covered += taken
            if taken != len(line.branches):
                missing.append(
                    f"{name}:{number} branch covered {taken}/{len(line.branches)}"
                )
    # An unmeasured executable line fails even when the measured subset is
    # above the threshold. Otherwise a partial report can pass.
    ok = (
        unmeasured == 0
        and meets(line_covered, line_total, percent)
        and meets(branch_covered, branch_total, percent)
    )
    return Report(
        line_covered, line_total, branch_covered, branch_total, tuple(missing), ok, unmeasured,
    )


@dataclass(frozen=True)
class GateResult:
    groups: tuple[tuple[str, Report], ...]
    tests: tuple[tuple[str, int], ...]
    ok: bool
    files: tuple[tuple[str, tuple[tuple[str, Report], ...]], ...] = ()


def evaluate_gate(
    changed: dict[str, set[int]],
    coverage: dict[str, dict[int, LineCov]],
    sources: dict[str, list[str]],
    percent: int = THRESHOLD_PERCENT,
) -> GateResult:
    """Score FreeCAD code and CI tooling apart; report test files unscored."""
    tests = {name: lines for name, lines in changed.items() if is_test_file(name)}
    groups = []
    files = []
    for group in GROUPS:
        part = {
            name: lines for name, lines in changed.items()
            if name not in tests and group_of(name) == group
        }
        report = evaluate(part, coverage, sources, percent)
        groups.append((group, report))
        if not report.ok:
            per_file = [(name, evaluate({name: lines}, coverage, sources, percent))
                        for name, lines in part.items()]
            per_file = [(name, item) for name, item in per_file if item.missing]
            per_file.sort(key=lambda item: (
                -(item[1].branch_total - item[1].branch_covered),
                -(item[1].line_total - item[1].line_covered), item[0]))
            files.append((group, tuple(per_file)))
    return GateResult(
        tuple(groups),
        tuple((name, len(tests[name])) for name in sorted(tests)),
        all(report.ok for _, report in groups),
        tuple(files),
    )


def _ratio(covered: int, total: int) -> str:
    if total == 0:
        return f"{covered}/{total} (n/a)"
    return f"{covered}/{total} ({covered * 100 / total:.1f}%)"


def _summary(report: Report, percent: int) -> str:
    return (
        f"lines {_ratio(report.line_covered, report.line_total)} "
        f"branches {_ratio(report.branch_covered, report.branch_total)} "
        f"unmeasured {report.unmeasured} "
        f"threshold {percent}%"
    )


def _limited(entries: list[str] | tuple[str, ...], limit: int = 40) -> list[str]:
    shown = list(entries[:limit])
    if len(entries) > len(shown):
        shown.append(f"... {len(entries) - len(shown)} more")
    return shown


def format_report(report: Report, percent: int = THRESHOLD_PERCENT) -> str:
    lines = [f"diff-line coverage: {_summary(report, percent)}"]
    lines.extend(_limited(report.missing))
    lines.append("PASS" if report.ok else "FAIL")
    return "\n".join(lines)


def format_gate(result: GateResult, percent: int = THRESHOLD_PERCENT) -> str:
    lines = []
    if result.tests:
        total = sum(count for _, count in result.tests)
        lines.append(
            f"diff-line coverage: {len(result.tests)} test files ({total} changed lines) "
            "were run, not scored"
        )
        lines.extend(_limited([f"  {name}: {count} lines" for name, count in result.tests]))
    for group, report in result.groups:
        status = "PASS" if report.ok else "FAIL"
        lines.append(f"diff-line coverage [{group}]: {_summary(report, percent)} {status}")
        per_file = dict(result.files).get(group, ())
        if per_file:
            lines.append(f"changed files with missing coverage [{group}]:")
            lines.extend(_limited([f"  {name}: {_summary(item, percent)}"
                                   for name, item in per_file]))
        lines.extend(_limited(report.missing))
    failed = [group for group, report in result.groups if not report.ok]
    lines.append("PASS" if result.ok else f"FAIL ({', '.join(failed)})")
    return "\n".join(lines)


def load_json_path(path: Path) -> dict:
    raw = path.read_bytes()
    if path.suffix == ".gz" or raw[:2] == b"\x1f\x8b":
        raw = gzip.decompress(raw)
    payload = json.loads(raw.decode("utf-8"))
    if not isinstance(payload, dict):
        raise ValueError(f"{path} is not a JSON object")
    return payload


def detect_git_base(repo_root: Path) -> str:
    target = os.environ.get("CI_COMMIT_TARGET_BRANCH", "").strip()
    for ref in ((f"origin/{target}", target) if target else ()):
        if subprocess.run(
            ["git", "-C", str(repo_root), "rev-parse", "--verify", "--quiet", ref],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            check=False,
        ).returncode == 0:
            return ref
    if subprocess.run(
        ["git", "-C", str(repo_root), "rev-parse", "--verify", "--quiet", "HEAD~1"],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        check=False,
    ).returncode == 0:
        return "HEAD~1"
    raise RuntimeError("no diff base: set CI_COMMIT_TARGET_BRANCH or fetch the PR base")


def git_diff(repo_root: Path, base: str) -> str:
    attempts = (["diff", "-U0", "--diff-filter=ACMR", f"{base}...HEAD"],
                ["diff", "-U0", "--diff-filter=ACMR", base, "HEAD"])
    error = ""
    for args in attempts:
        proc = subprocess.run(
            ["git", "-C", str(repo_root), *args],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            check=False,
        )
        if proc.returncode == 0:
            return proc.stdout
        error = proc.stderr.strip()
    raise RuntimeError(error or f"git diff against {base} failed")


def _read_sources(repo_root: Path, names: dict[str, set[int]]) -> dict[str, list[str]]:
    sources: dict[str, list[str]] = {}
    for name in names:
        path = repo_root / name
        if path.is_file():
            sources[name] = path.read_text(encoding="utf-8", errors="replace").splitlines()
    return sources


@dataclass
class NinjaEdge:
    output: str
    rule: str
    explicit: list[str]
    variables: dict[str, str]
    # Inputs after a single "|": CMake lists the libraries of a program there.
    implicit: list[str] = field(default_factory=list)
    order_only: list[str] = field(default_factory=list)


def _logical_lines(text: str) -> list[str]:
    logical: list[str] = []
    buffer = ""
    for line in text.splitlines():
        if line.endswith("$") and not line.endswith("$$"):
            buffer += line[:-1]
            continue
        logical.append(buffer + line)
        buffer = ""
    if buffer:
        logical.append(buffer)
    return logical


def _expand_ninja(text: str, variables: dict[str, str]) -> str:
    pieces: list[str] = []
    index = 0
    while index < len(text):
        if text[index] != "$":
            pieces.append(text[index])
            index += 1
            continue
        if index + 1 < len(text) and text[index + 1] == "$":
            pieces.append("$")
            index += 2
            continue
        if index + 1 < len(text) and text[index + 1] == "{":
            end = text.find("}", index + 2)
            if end < 0:
                raise ValueError(f"unclosed ninja variable in: {text}")
            key = text[index + 2 : end]
            pieces.append(variables.get(key, ""))
            index = end + 1
            continue
        end = index + 1
        while end < len(text) and (text[end].isalnum() or text[end] == "_"):
            end += 1
        key = text[index + 1 : end]
        pieces.append(variables.get(key, ""))
        index = end
    return "".join(pieces)


def _split_ninja_assignment(line: str) -> tuple[str, str]:
    """Split a ninja ``KEY = value`` line without dropping a meaningful trailing space."""
    body = line.lstrip()
    key, _, value = body.partition("=")
    if value.startswith(" "):
        value = value[1:]
    return key.rstrip(), value


def parse_ninja(text: str) -> tuple[dict[str, str], dict[str, NinjaEdge]]:
    rules: dict[str, str] = {}
    edges: dict[str, NinjaEdge] = {}
    current_rule: str | None = None
    current_edge: NinjaEdge | None = None
    for line in _logical_lines(text):
        if not line.strip() or line.lstrip().startswith("#"):
            current_rule = None
            current_edge = None
            continue
        if line.startswith("rule "):
            current_rule = line.split(None, 1)[1].strip()
            current_edge = None
            rules.setdefault(current_rule, "")
            continue
        if line.startswith("build "):
            current_rule = None
            header = line[len("build ") :]
            outputs, _, rest = header.partition(":")
            rest = rest.strip()
            rule, _, inputs = rest.partition(" ")
            dependencies, _, order_only = inputs.partition("||")
            explicit, _, implicit = dependencies.partition("|")
            output = outputs.split()[0]
            current_edge = NinjaEdge(output, rule, explicit.split(), {}, implicit.split(), order_only.split())
            edges[output] = current_edge
            continue
        if line.startswith(" ") and current_rule and "=" in line:
            key, value = _split_ninja_assignment(line)
            if key == "command":
                rules[current_rule] = value
            continue
        if line.startswith(" ") and current_edge is not None and "=" in line:
            key, value = _split_ninja_assignment(line)
            current_edge.variables[key] = value
    return rules, edges


def load_ninja_build(build_dir: Path) -> tuple[dict[str, str], dict[str, NinjaEdge]]:
    root = build_dir / "build.ninja"
    text = root.read_text(encoding="utf-8", errors="replace")
    rules, edges = parse_ninja(text)
    for line in text.splitlines():
        if line.startswith("include "):
            included = build_dir / line.split(None, 1)[1].strip()
            if included.is_file():
                more_rules, more_edges = parse_ninja(
                    included.read_text(encoding="utf-8", errors="replace")
                )
                rules.update(more_rules)
                edges.update(more_edges)
    return rules, edges


def _match_source(source: str, repo_root: Path, wanted: set[str]) -> str | None:
    return _repo_key(source, repo_root, wanted) if _repo_key(source, repo_root, wanted) in wanted else None


def instrumentation_targets(changed: set[str]) -> set[str]:
    """Production translation units whose objects must be rebuilt with coverage."""
    wanted: set[str] = set()
    for name in changed:
        suffix = Path(name).suffix.lower()
        if suffix in _CPP_SUFFIXES:
            wanted.add(name)
        elif suffix in _HEADER_SUFFIXES:
            wanted.add(str(Path(name).with_suffix(".cpp")).replace("\\", "/"))
    return wanted


def compile_with_coverage(command: str, output: Path) -> list[str]:
    args = shlex.split(command)
    if not args:
        raise ValueError("empty compile command")
    compiler_at = 0
    if Path(args[0]).name == "ccache" and len(args) > 1:
        compiler_at = 1
    compiler = Path(args[compiler_at]).name
    if compiler not in {"g++", "gcc", "c++", "clang++", "clang"}:
        raise ValueError(f"unsupported compiler in coverage compile: {compiler}")
    extra = ["--coverage", "-fprofile-update=atomic", "-DFC_DIFFCOV_GCOV_DUMP"]
    if compiler.startswith("clang"):
        extra = ["--coverage"]
    insert_at = compiler_at + 1
    args[insert_at:insert_at] = [flag for flag in extra if flag not in args]
    rewritten: list[str] = []
    pending: str | None = None
    replaced_output = False
    for arg in args:
        if pending == "-o":
            rewritten.append(str(output))
            pending = None
            replaced_output = True
            continue
        if pending == "-MF":
            rewritten.append(str(output.with_suffix(".o.d")))
            pending = None
            continue
        if arg in {"-o", "-MF"}:
            rewritten.append(arg)
            pending = arg
            continue
        rewritten.append(arg)
    if not replaced_output:
        raise ValueError("compile command has no -o output")
    return rewritten


def with_coverage_link(command: str) -> str:
    """Put --coverage on the g++/clang++ invocation, including after a PRE_LINK shell prefix."""
    for compiler in ("/usr/bin/g++", "/usr/bin/clang++", "clang++", "g++"):
        token = compiler + " "
        if token in command:
            return command.replace(token, token + "--coverage ", 1)
    return command + " --coverage"


def coverage_link_command(
    edge: NinjaEdge,
    rules: dict[str, str],
    object_map: dict[str, str],
    output: str,
) -> str:
    if edge.rule not in rules or not rules[edge.rule]:
        raise ValueError(f"ninja rule {edge.rule} has no command")
    inputs = [object_map.get(item, item) for item in edge.explicit]
    variables = dict(edge.variables)
    variables["in"] = " ".join(shlex.quote(item) for item in inputs)
    variables["out"] = shlex.quote(output)
    variables["TARGET_FILE"] = shlex.quote(output)
    return _expand_ninja(rules[edge.rule], variables)


def _run(
    command: list[str] | str, cwd: Path | None = None, env: dict[str, str] | None = None,
    merge_output: bool = False,
) -> subprocess.CompletedProcess[str]:
    stderr = subprocess.STDOUT if merge_output else subprocess.PIPE
    # Two streams in one pipe can split a multi-byte character. Such output is
    # only searched for summaries and error lines, so a broken one is replaced.
    errors = "replace" if merge_output else "strict"
    if isinstance(command, str):
        proc = subprocess.run(
            ["sh", "-c", command],
            cwd=cwd,
            env=env,
            stdout=subprocess.PIPE,
            stderr=stderr,
            text=True,
            errors=errors,
            check=False,
        )
    else:
        proc = subprocess.run(
            command,
            cwd=cwd,
            env=env,
            stdout=subprocess.PIPE,
            stderr=stderr,
            text=True,
            errors=errors,
            check=False,
        )
    if proc.returncode != 0:
        tail = (proc.stdout + (proc.stderr or ""))[-4000:]
        shown = command if isinstance(command, str) else shlex.join(command)
        raise RuntimeError(f"command failed ({proc.returncode}): {shown}\n{tail}")
    return proc


def _which(names: tuple[str, ...]) -> str | None:
    for name in names:
        found = shutil.which(name)
        if found:
            return found
    return None


def smoke_tools() -> None:
    """Compile and execute a tiny program under gcov, llvm-cov, and coverage.py."""
    gxx = _which(("g++",))
    gcov = _which(("gcov",))
    clang = _which(("clang++", "clang++-18"))
    llvm_cov = _which(("llvm-cov", "llvm-cov-18"))
    missing = [name for name, found in (
        ("g++", gxx), ("gcov", gcov), ("clang++", clang), ("llvm-cov", llvm_cov),
    ) if not found]
    try:
        import coverage  # noqa: F401
    except ImportError:
        missing.append("coverage.py")
    if missing:
        raise RuntimeError("coverage tools missing: " + ", ".join(missing))
    assert gxx and gcov and clang and llvm_cov
    with tempfile.TemporaryDirectory(prefix="fc-cov-smoke-") as tmp_name:
        tmp = Path(tmp_name)
        source = tmp / "tiny.cpp"
        source.write_text(
            "int branch(int value) {\n"
            "  if (value > 0)\n"
            "    return 1;\n"
            "  return 0;\n"
            "}\n"
            "int main() {\n"
            "  return branch(1) == 1 && branch(-1) == 0 ? 0 : 1;\n"
            "}\n",
            encoding="utf-8",
        )
        _run([gxx, "--coverage", "-fprofile-update=atomic", "-c", "tiny.cpp", "-o", "tiny.o"], cwd=tmp)
        _run([gxx, "--coverage", "tiny.o", "-o", "tiny-gcc"], cwd=tmp)
        _run(["./tiny-gcc"], cwd=tmp)
        _run([gcov, "--json-format", "-b", "-p", "tiny.gcda"], cwd=tmp)
        gcov_files = list(tmp.glob("*.gcov.json*"))
        if not gcov_files:
            raise RuntimeError("gcov did not write JSON")
        gcov_map = load_gcov_json(load_json_path(gcov_files[0]))
        if not any(line.branches and all(count > 0 for count in line.branches) for lines in gcov_map.values() for line in lines.values()):
            raise RuntimeError("gcov smoke program did not record both branches")

        llvm_bin = tmp / "tiny-llvm"
        profile = tmp / "tiny.profraw"
        _run([clang, "-fprofile-instr-generate", "-fcoverage-mapping", "tiny.cpp", "-o", "tiny-llvm"], cwd=tmp)
        _run(["./tiny-llvm"], cwd=tmp, env={**os.environ, "LLVM_PROFILE_FILE": str(profile)})
        profdata = tmp / "tiny.profdata"
        profdata_tool = _which(("llvm-profdata", "llvm-profdata-18"))
        if profdata_tool:
            _run([profdata_tool, "merge", "--sparse", str(profile), "-o", str(profdata)])
        else:
            _run([llvm_cov, "profdata", "merge", "--sparse", str(profile), "-o", str(profdata)])
        export = _run([llvm_cov, "export", "-instr-profile", str(profdata), str(llvm_bin)])
        llvm_map = load_llvm_cov_json(json.loads(export.stdout))
        if not llvm_map:
            raise RuntimeError("llvm-cov export produced no files")

        python_source = tmp / "tiny.py"
        python_source.write_text(
            "def branch(value):\n"
            "    if value:\n"
            "        return 1\n"
            "    return 0\n"
            "branch(True)\n"
            "branch(False)\n",
            encoding="utf-8",
        )
        _run([sys.executable, "-m", "coverage", "run", "--branch", str(python_source)], cwd=tmp)
        _run([sys.executable, "-m", "coverage", "json", "-o", str(tmp / "coverage.json")], cwd=tmp)
        py_map = load_coverage_py_json(load_json_path(tmp / "coverage.json"))
        if not any(line.count > 0 and line.branches for lines in py_map.values() for line in lines.values()):
            raise RuntimeError("coverage.py smoke program did not record branches")
    print("coverage tools: gcov, llvm-cov, coverage.py OK")


def _python_package_root(name: str) -> Path:
    path = Path(name)
    parts = path.parts
    if len(parts) >= 3 and parts[0] == "src" and parts[1] == "Mod":
        return Path(*parts[:3])
    return path.parent


def _defines_tests(path: Path) -> bool:
    """Tell a pytest module from a product file such as CAM's test_post.py.

    A file that cannot be parsed counts as a test, so pytest reports the error.
    """
    try:
        tree = ast.parse(path.read_bytes())
    except (OSError, SyntaxError, ValueError):
        return True
    return any(
        isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef)) and node.name.startswith("test")
        for node in ast.walk(tree)
    )


def _module_files(base: Path, module: str, names: list[str]) -> list[Path]:
    """The files that ``from <module> import <names>`` may load below ``base``.

    Python runs every package on the way, so a.b.c also loads a/__init__.py and
    a/b/__init__.py. A name may be a submodule (``from . import support``).
    """
    parts = [part for part in module.split(".") if part]
    candidates = [base / "__init__.py"] if not parts else []
    for end in range(1, len(parts) + 1):
        package = base.joinpath(*parts[:end])
        candidates += [package.with_suffix(".py"), package / "__init__.py"]
    package = base.joinpath(*parts)
    for name in names:
        candidates += [package / f"{name}.py", package / name / "__init__.py"]
    return candidates


def _needs_freecad(repo_root: Path, name: str, seen: set[str] | None = None) -> bool:
    """Tell whether loading a module under src/ needs FreeCAD's own interpreter.

    FreeCAD's module suites import FreeCAD at the top, or a module of their own
    package that does. Plain Python cannot load them. ``FreeCAD -t`` runs them in
    the unit, integration and e2e steps. An import inside ``try`` or a function
    does not stop pytest, so it does not count.

    FreeCAD puts src/Mod/<X> on sys.path, and pytest's rootdir logic does the
    same for a test package inside it. ``from drafttests import auxiliary`` in
    src/Mod/Draft/drafttests/ is therefore followed into src/Mod/Draft, and an
    absolute import of a module next to the file is followed too.
    """
    seen = set() if seen is None else seen
    if name in seen or not name.startswith(_FREECAD_PREFIXES):
        return False
    seen.add(name)
    path = repo_root / name
    try:
        tree = ast.parse(path.read_bytes())
    except (OSError, SyntaxError, ValueError):
        return False
    # Workbench entrypoints execute with FreeCAD, FreeCADGui and Workbench
    # injected by the application, so they need not import those names.
    parts = Path(name).parts
    if len(parts) == 4 and parts[:2] == ("src", "Mod") and parts[3] in {"Init.py", "InitGui.py"}:
        return True
    bases = (repo_root / _python_package_root(name), path.parent)
    for node in tree.body:
        if isinstance(node, ast.Import):
            modules = [alias.name for alias in node.names]
            candidates = [
                candidate for module in modules for base in bases for candidate in _module_files(base, module, [])
            ]
        elif isinstance(node, ast.ImportFrom) and node.level == 0:
            modules = [node.module or ""]
            names = [alias.name for alias in node.names]
            candidates = [
                candidate for base in bases for candidate in _module_files(base, node.module or "", names)
            ]
        elif isinstance(node, ast.ImportFrom):
            modules = []
            names = [alias.name for alias in node.names]
            candidates = _module_files(path.parents[node.level - 1], node.module or "", names)
        else:
            continue
        if any(module.split(".")[0] in {"FreeCAD", "FreeCADGui"} for module in modules):
            return True
        if any(
            _needs_freecad(repo_root, candidate.relative_to(repo_root).as_posix(), seen)
            for candidate in candidates
            if candidate.is_file()
        ):
            return True
    return False


def _mentions(path: Path, words: set[str]) -> bool:
    try:
        text = path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return False
    return any(word in text for word in words)


def _python_scored(changed: set[str]) -> set[str]:
    return {name for name in changed if Path(name).suffix.lower() in _PY_SUFFIXES and not is_test_file(name)}


def _python_test_files(repo_root: Path, changed: set[str]) -> list[str]:
    """The pytest files to run for the changed Python files.

    Only scored (product) files widen the search: the test_*.py files of their
    package and folder, and a test_<name>.py next to them. A changed test file
    runs itself. Next to it, only the tests that name a changed product file
    run as well, so a one-line test change does not run its whole folder.
    """
    python = {name for name in changed if Path(name).suffix.lower() in _PY_SUFFIXES}
    scored = _python_scored(changed)
    tests: set[str] = {name for name in python if Path(name).name.startswith("test_")}
    root_words = {Path(name).stem for name in scored if Path(name).parent == Path(".")}
    roots: set[Path] = set()
    for name in scored:
        path = Path(name)
        sibling = path.with_name("test_" + path.name)
        if (repo_root / sibling).is_file():
            tests.add(sibling.as_posix())
        roots.add(_python_package_root(name))
        roots.add(path.parent)
    for root in roots:
        directory = repo_root / root
        if not directory.is_dir():
            continue
        for parent, directories, filenames in os.walk(directory):
            directories[:] = [name for name in directories if name not in {
                ".git", ".pixi", ".venv", "build", "__pycache__", "3rdParty",
            }]
            for filename in filenames:
                if not filename.startswith("test_") or not filename.endswith(".py"):
                    continue
                candidate = Path(parent) / filename
                # A root-level entrypoint is not a package containing the
                # whole checkout. Select its callers, rather than every test
                # in submodules and unrelated application modules.
                if root == Path(".") and not _mentions(candidate, root_words):
                    continue
                tests.add(candidate.relative_to(repo_root).as_posix())
    words = {Path(name).stem for name in scored} | {Path(name).stem.replace("-", "_") for name in scored}
    neighbours = {(repo_root / name).parent for name in python - scored} if words else set()
    for directory in sorted(neighbours):
        if not directory.is_dir():
            continue
        for candidate in directory.glob("test_*.py"):
            if _mentions(candidate, words):
                tests.add(candidate.relative_to(repo_root).as_posix())
    tests = {name for name in tests if _defines_tests(repo_root / name)}
    left_out = {name for name in tests if _needs_freecad(repo_root, name)}
    for name in sorted(left_out):
        print(f"left to FreeCAD's own test runner: {name}")
    return sorted(tests - left_out)


def gtest_cases_ran(output: str) -> int:
    """Return how many tests gtest says ran, or zero when the summary is absent."""
    found = [int(count) for count in re.findall(r"\[==========\]\s+(\d+)\s+tests?\s+from\b", output)]
    if not found:
        return 0
    return found[-1]


def pytest_cases_ran(output: str) -> int:
    """Return pytest's passed+failed+error count, or zero when no summary exists."""
    match = re.search(
        r"(?:(\d+)\s+failed,\s+)?(\d+)\s+passed",
        output,
    )
    if match:
        failed = int(match.group(1) or 0)
        return failed + int(match.group(2))
    collected = re.findall(r"collected\s+(\d+)\s+items?", output)
    if collected:
        return int(collected[-1])
    return 0


def coverage_startup_script() -> str:
    """Start coverage in spawned Python scripts, but not in ``python -c`` fixtures.

    The GUI watchdog test uses a 0.2s module timeout. Importing coverage from
    sitecustomize before that inline script runs gets the process killed before
    it can record the child pid.
    """
    return (
        "import sys\n"
        "if sys.argv[:1] != ['-c']:\n"
        "    import coverage\n"
        "    coverage.process_startup()\n"
    )


# pytest's exit status when a file holds no test it can collect.
_PYTEST_NO_TESTS = 5


def run_pytest_files(
    repo_root: Path,
    tests: list[str],
    prefix: list[str],
    env: dict[str, str] | None,
    jobs: int,
) -> int:
    """Run each test file in its own pytest process, ``jobs`` at a time.

    pytest-xdist cannot be used: its workers start as ``python -c``, which the
    coverage start-up script leaves alone. Every failing file is reported, not
    only the first. Returns the number of cases that ran.
    """

    def run_one(name: str) -> tuple[str, int, int, str, float]:
        started = time.monotonic()
        proc = subprocess.run(
            [*prefix, "-m", "pytest", "-q", "-p", "no:cacheprovider", name],
            cwd=repo_root,
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            errors="replace",
            check=False,
        )
        return name, proc.returncode, pytest_cases_ran(proc.stdout), proc.stdout, time.monotonic() - started

    executed = 0
    failures: list[str] = []
    with ThreadPoolExecutor(max_workers=max(1, jobs)) as pool:
        for future in as_completed([pool.submit(run_one, name) for name in tests]):
            name, status, cases, output, seconds = future.result()
            print(f"python tests: {name}: {cases} cases, {seconds:.0f}s", flush=True)
            if status == _PYTEST_NO_TESTS:
                continue
            executed += cases
            if status != 0:
                failures.append(f"{name} (exit {status}):\n{output[-4000:]}")
    if failures:
        raise RuntimeError(f"python tests failed in {len(failures)} file(s):\n" + "\n".join(sorted(failures)))
    if tests and executed <= 0:
        raise RuntimeError("python coverage tests executed zero cases")
    return executed


def run_python_coverage(
    repo_root: Path,
    changed: set[str],
    output: Path,
    jobs: int = 4,
) -> dict[str, dict[int, LineCov]]:
    tests = _python_test_files(repo_root, changed)
    if not tests:
        return {}
    scored = _python_scored(changed)
    if not scored:
        # Only test files changed. Nothing is scored, so the tests run
        # without coverage, which is several times faster.
        print(f"python tests: only test files changed; {len(tests)} file(s) run without coverage", flush=True)
        run_pytest_files(repo_root, tests, [sys.executable], None, jobs)
        return {}
    # Child test runners can change directory; their coverage startup must
    # still measure these same sources.
    sources = sorted({str(repo_root / Path(name).parent) for name in scored})
    output.parent.mkdir(parents=True, exist_ok=True)
    data_file = output.with_suffix(".coverage")
    rc_path = output.with_suffix(".coveragerc")
    rc_path.write_text(
        "[run]\n"
        "branch = True\n"
        "parallel = True\n"
        f"data_file = {data_file}\n"
        "source =\n" + "".join(f"    {source}\n" for source in sources),
        encoding="utf-8",
    )
    startup = output.parent / "sitecustomize.py"
    startup.write_text(coverage_startup_script(), encoding="utf-8")
    env = dict(os.environ)
    env["COVERAGE_PROCESS_START"] = str(rc_path)
    env["PYTHONPATH"] = str(output.parent) + os.pathsep + env.get("PYTHONPATH", "")
    print(f"python coverage: {len(tests)} test file(s), {min(max(1, jobs), len(tests))} at a time", flush=True)
    run_pytest_files(
        repo_root, tests, [sys.executable, "-m", "coverage", "run", f"--rcfile={rc_path}"], env, jobs,
    )
    _run([sys.executable, "-m", "coverage", "combine", f"--rcfile={rc_path}"], cwd=repo_root, env=env)
    _run([
        sys.executable, "-m", "coverage", "json", f"--rcfile={rc_path}", "-o", str(output),
    ], cwd=repo_root, env=env)
    return load_coverage_py_json(load_json_path(output), repo_root, changed)


def _edges_for_sources(
    edges: dict[str, NinjaEdge],
    repo_root: Path,
    wanted: set[str],
) -> dict[str, NinjaEdge]:
    selected: dict[str, NinjaEdge] = {}
    for edge in edges.values():
        if not edge.explicit:
            continue
        source = edge.explicit[0]
        if not source.endswith(_CPP_SUFFIXES):
            continue
        matched = _match_source(source, repo_root, wanted)
        if matched is not None:
            selected[edge.output] = edge
    return selected


def _link_edges_for_objects(
    edges: dict[str, NinjaEdge],
    rules: dict[str, str],
    objects: set[str],
) -> list[NinjaEdge]:
    found: list[NinjaEdge] = []
    for edge in edges.values():
        if edge.output.endswith(".o"):
            continue
        if not any(item in objects for item in edge.explicit):
            continue
        command = rules.get(edge.rule, "")
        if "-shared" not in command and "-o $TARGET_FILE" not in command:
            continue
        found.append(edge)
    return found


def _test_binaries(build_dir: Path, linked_outputs: list[str]) -> list[Path]:
    names: set[str] = set()
    for output in linked_outputs:
        base = Path(output).name
        if base.startswith("libFreeCAD") and base.endswith(".so"):
            module = base[len("libFreeCAD") : -len(".so")]
            names.add(f"tests/{module}_tests_run")
        elif base.endswith(".so"):
            names.add(f"tests/{Path(base).stem}_tests_run")
        elif output.startswith("tests/") and base.endswith(("_tests_run", "_Tests_run")):
            names.add(output)
    binaries = []
    for name in sorted(names):
        path = build_dir / name
        if path.is_file():
            binaries.append(path)
    return binaries


def binaries_to_run(build_dir: Path, lib_dir: Path, linked_outputs: list[str]) -> list[Path]:
    originals = _test_binaries(build_dir, linked_outputs)
    if originals:
        return originals
    return [
        binary for binary in sorted(lib_dir.iterdir())
        if binary.is_file() and binary.name.endswith(("_tests_run", "_Tests_run")) and os.access(binary, os.X_OK)
    ]


def helper_consumers(edges: dict[str, NinjaEdge], linked_outputs: list[str]) -> dict[str, list[NinjaEdge]]:
    helpers = [output for output in linked_outputs if output.startswith("tests/")
               and Path(output).suffix != ".so"
               and not Path(output).name.endswith(("_tests_run", "_Tests_run"))]
    consumers = {}
    for helper in helpers:
        consumers[helper] = [edge for edge in edges.values()
            if edge.output.startswith("tests/") and edge.rule != "phony"
            and Path(edge.output).name.endswith(("_tests_run", "_Tests_run"))
            and helper in edge.explicit + edge.implicit + edge.order_only]
        if not consumers[helper]:
            raise RuntimeError(f"no test runner consumes helper {helper}")
    return consumers


def rewrite_worker_macro(args: list[str], helper: str, tree: Path) -> list[str]:
    prefix = '-DGEOMETRY_PROCESS_TEST_WORKER_PATH='
    return [prefix + '"' + str(tree / helper) + '"' if arg.startswith(prefix) else arg
            for arg in args]


def relevant_test_binaries(
    build_dir: Path,
    edges: dict[str, NinjaEdge],
    linked_outputs: list[str],
    objects: set[str],
) -> list[Path]:
    """Every application test binary that links an instrumented object or library.

    The module-name mapping (``libFreeCADApp.so`` → ``App_tests_run``) is the
    minimum. A second test executable that links the same object is also run,
    so coverage is not taken from a single path.
    """
    chosen = _test_binaries(build_dir, linked_outputs)
    for helper, consumers in helper_consumers(edges, linked_outputs).items():
        for edge in consumers:
            path = build_dir / edge.output
            if not path.is_file():
                raise RuntimeError(f"test runner {edge.output} for helper {helper} is unavailable")
            if path not in chosen:
                chosen.append(path)
    seen = {path.resolve() for path in chosen}
    linked_names = {Path(item).name for item in linked_outputs}
    for edge in edges.values():
        if (not edge.output.startswith("tests/") or edge.rule == "phony" or
                not Path(edge.output).name.endswith(("_tests_run", "_Tests_run"))):
            continue
        inputs = edge.explicit + edge.implicit
        if not (set(inputs) & objects or any(Path(item).name in linked_names for item in inputs)):
            continue
        path = build_dir / edge.output
        if not path.is_file():
            continue
        resolved = path.resolve()
        if resolved in seen:
            continue
        chosen.append(path)
        seen.add(resolved)
    return chosen


def run_native_test(binary: Path, build_dir: Path, env: dict[str, str]) -> int:
    """Run the test framework selected by tests/CMakeLists.txt in its own environment."""
    # QCoreApplication can resolve a bare argv[0] through PATH when a test
    # starts an isolated copy of itself. Prefer the instrumented runner.
    env = {**env, "PATH": str(binary.parent) + os.pathsep + env.get("PATH", os.defpath)}
    qt_test = binary.name.endswith("_Tests_run")
    command = [str(binary)]
    if qt_test:
        env["QT_QPA_PLATFORM"] = "offscreen"
    else:
        command.append("--gtest_brief=1")
    cwd = Path("/tmp") if binary.name == "App_tests_run" else build_dir
    proc = _run(command, cwd=cwd, env=env)
    output = proc.stdout + proc.stderr
    require_clean(output)
    if qt_test:
        # QtTest includes initTestCase and cleanupTestCase in the pass count.
        # A suite with just those two callbacks has executed no test cases.
        totals = re.search(r"^Totals:\s+(\d+) passed, 0 failed,", output, re.MULTILINE)
        return max(0, int(totals[1]) - 2) if totals else 0
    return gtest_cases_ran(output)


def require_cpp_execution(gcda_files, executed_tests):
    """Fail closed when an instrumented binary did not actually run."""
    if executed_tests <= 0:
        raise RuntimeError("instrumented tests executed zero cases")
    if not gcda_files:
        raise RuntimeError(
            "instrumented objects produced no .gcda files; the test process did not execute them"
        )


# A hung suite must not hold the step until the pipeline ends.
_SUITE_TIMEOUT = 1800

_REDIRECT_SOURCE = r"""
// Python imports a module by its path in the build tree (Mod/Part/Part.so),
// which LD_LIBRARY_PATH does not affect. Without this shim the test process
// holds the instrumented and the normal copy of one library: the code that
// runs in the normal copy is not measured, and shared statics are freed twice.
#include <cstdlib>
#include <cstring>
#include <climits>
#include <string>
#include <dlfcn.h>
#include <unistd.h>

#ifdef FC_DIFFCOV_GCOV_DUMP
extern "C" void __gcov_dump();

// Native Assembly GUI runners skip Qt teardown with _Exit.
extern "C" void fcSaveNativeTestCoverage()
{
    __gcov_dump();
}
#endif

extern "C" void* dlopen(const char* name, int flags) noexcept
{
    using Open = void* (*)(const char*, int);
    static const Open next = reinterpret_cast<Open>(dlsym(RTLD_NEXT, "dlopen"));
    const char* tree = std::getenv("FC_DIFFCOV_BUILD_DIR");
    const char* libs = std::getenv("FC_DIFFCOV_LIB_DIR");
    char real[PATH_MAX];
    if (name && tree && libs && std::strchr(name, '/') && realpath(name, real)) {
        const std::size_t size = std::strlen(tree);
        if (std::strncmp(real, tree, size) == 0 && real[size] == '/') {
            const std::string copy = std::string(libs) + std::strrchr(real, '/');
            if (access(copy.c_str(), R_OK) == 0) {
                return next(copy.c_str(), flags);
            }
        }
    }
    return next(name, flags);
}
"""


def build_library_redirect(private: Path) -> Path:
    """Compile the shim that sends dlopen() of a relinked library to its instrumented copy."""
    gcc = _which(("g++",))
    compiler = gcc or _which(("c++", "clang++"))
    if compiler is None:
        raise RuntimeError("no C++ compiler found for the library redirect")
    source = private / "redirect.cpp"
    source.write_text(_REDIRECT_SOURCE, encoding="utf-8")
    shim = private / "redirect.so"
    native_coverage = ["-DFC_DIFFCOV_GCOV_DUMP", "-lgcov"] if gcc else []
    _run([compiler, "-std=c++17", "-D_GNU_SOURCE", "-O1", "-fPIC", "-shared",
          "-o", str(shim), str(source), "-ldl", *native_coverage], cwd=private)
    return shim


def coverage_run_environment(build_dir: Path, lib_dir: Path, shim: Path) -> dict[str, str]:
    """Environment in which a test binary only ever loads the instrumented libraries."""
    env = dict(os.environ)
    env["LD_LIBRARY_PATH"] = str(lib_dir) + os.pathsep + env.get("LD_LIBRARY_PATH", "")
    env["LD_PRELOAD"] = " ".join(filter(None, (str(shim), env.get("LD_PRELOAD", ""))))
    env["FC_DIFFCOV_BUILD_DIR"] = str(build_dir.resolve())
    env["FC_DIFFCOV_LIB_DIR"] = str(lib_dir.resolve())
    return env


def run_tree(build_dir: Path, lib_dir: Path, private: Path, linked_outputs: list[str]) -> Path:
    """The build tree as the tests see it: every relinked program is its instrumented copy.

    A program finds its home directory, and with it the test data, through
    /proc/self/exe. So the copies must lie at the same place in a build tree;
    all other entries are links to the real one.
    """
    programs = {output for output in linked_outputs if Path(output).suffix != ".so"}
    directories = {str(parent) for output in programs for parent in Path(output).parents}
    tree = private / "tree"
    for directory in sorted(directories | {"."}):
        (tree / directory).mkdir()
        source = build_dir / directory
        for entry in sorted(source.iterdir()) if source.is_dir() else ():
            name = str(Path(directory) / entry.name)
            if name not in programs and name not in directories:
                (tree / name).symlink_to(entry.resolve())
    for output in programs:
        os.link(lib_dir / Path(output).name, tree / output)
    return tree


def registered_suites(init: Path) -> list[str]:
    """The test suites that a module's Init.py or InitGui.py adds to FreeCAD.__unit_test__."""
    if not init.is_file():
        return []
    return [
        name
        for node in ast.walk(ast.parse(init.read_text(encoding="utf-8")))
        if isinstance(node, ast.AugAssign)
        and isinstance(node.target, ast.Attribute)
        and node.target.attr == "__unit_test__"
        for name in ast.literal_eval(node.value)
    ]


def functional_suites(
    tree: Path, linked_outputs: list[str], changed: set[str] | None = None,
) -> list[tuple[str, bool]]:
    """(suite, needs a GUI) for instrumented core and module libraries.

    Run selected core document workflows and registered module suites alongside
    the native tests.
    """
    suites: list[tuple[str, bool]] = []
    if "lib/libFreeCADApp.so" in linked_outputs:
        history_changed = bool(changed and changed & {
            "src/App/Document.cpp", "src/App/Document.h",
            "src/App/Transactions.cpp", "src/App/Transactions.h",
        })
        registered = registered_suites(tree / "Mod" / "Test" / "Init.py")
        if "TestDocument" in registered:
            document_cases = (
                "DocumentBasicCases",
                "DocumentGroupCases",
                "DocumentExpressionCases",
            )
            if history_changed:
                document_cases += ("UndoRedoCases",)
            suites.extend((f"TestDocument.{case}", False) for case in document_cases)
        if history_changed and (tree / "bin" / "FreeCAD").is_file():
            if "TestGuiDocument" not in registered_suites(tree / "Mod" / "Test" / "InitGui.py"):
                raise RuntimeError("transaction GUI coverage suite is not registered: TestGuiDocument")
            replay_cases = (
                "testNonStructuralCompatibilityUndoKeepsViewProvider",
                "testStructuralCompatibilityRemovalUndoKeepsOneViewProvider",
                "testFailedStructuralCompatibilityRemovalKeepsViewProvider",
            )
            suites.extend((f"TestGuiDocument.TestGuiDocument.{case}", True) for case in replay_cases)
    property_editor = "src/Gui/propertyeditor/PropertyEditor.cpp"
    property_use_sources = {"src/App/DocumentObject.cpp", "src/App/DocumentObject.h", property_editor}
    if "lib/libFreeCADGui.so" in linked_outputs and changed and changed & property_use_sources:
        core_suite = "TestCoreGuiPropertyUses"
        test_module = tree / "Mod" / "Test"
        if core_suite in registered_suites(test_module / "InitGui.py"):
            suites.append((core_suite, True))
        elif (test_module / f"{core_suite}.py").is_file():
            raise RuntimeError(f"core GUI coverage suite is not registered: {core_suite}")
    view_proxy_sources = {"src/App/PropertyPythonObject.h", "src/Gui/ViewProviderFeaturePython.cpp"}
    if "lib/libFreeCADGui.so" in linked_outputs and changed and changed & view_proxy_sources:
        core_suite = "TestViewProxyPersistenceGui"
        test_module = tree / "Mod" / "Test"
        if core_suite in registered_suites(test_module / "InitGui.py"):
            suites.append((core_suite, True))
        elif (test_module / f"{core_suite}.py").is_file():
            raise RuntimeError(f"core GUI coverage suite is not registered: {core_suite}")
    for output in sorted(linked_outputs):
        library = Path(output)
        if library.parts[0] != "Mod" or library.suffix != ".so":
            continue
        module, stem = library.parts[1], library.stem
        gui = stem.endswith("Gui")
        init = tree / "Mod" / module / ("InitGui.py" if gui else "Init.py")
        suites += [(name, gui) for name in registered_suites(init)]
    return list(dict.fromkeys(suites))


def unittest_cases_ran(output: str) -> int:
    """How many tests of a unittest run were executed and not skipped."""
    ran = re.findall(r"^Ran (\d+) tests? in ", output, re.MULTILINE)
    skipped = re.findall(r"^OK \(.*?\bskipped=(\d+)", output, re.MULTILINE)
    return int(ran[-1]) - int(skipped[-1] if skipped else 0) if ran else 0


def private_home(env: dict[str, str], home: Path) -> dict[str, str]:
    """``env`` with a home, temp, config and data directory of its own.

    Test programs run side by side; FreeCAD's user.cfg, its lock files and
    temporary documents must not be shared between them.
    """
    env = dict(env)
    for variable, directory in (
        ("HOME", "home"), ("FREECAD_USER_HOME", "home"), ("TMPDIR", "tmp"),
        ("XDG_CONFIG_HOME", "config"), ("XDG_DATA_HOME", "data"), ("FREECAD_USER_DATA", "data"),
    ):
        path = home / directory
        path.mkdir(parents=True, exist_ok=True)
        env[variable] = str(path)
    return env


def run_suite(
    tree: Path, name: str, gui: bool, env: dict[str, str], home: Path, display: int | None = None,
    program: Path | None = None,
) -> int:
    """Run one suite inside FreeCAD with a home directory of its own.

    GUI suites that run side by side get different first display numbers, so
    two ``xvfb-run -a`` do not pick the same free display at the same moment.
    """
    env = private_home(env, home)
    command = ["timeout", "-k", "30", str(_SUITE_TIMEOUT)]
    if gui:
        env.pop("DISPLAY", None)
        env.setdefault("LIBGL_ALWAYS_SOFTWARE", "1")
        env["QT_QPA_PLATFORM"] = "xcb"
        server = ["-n", str(display)] if display is not None else []
        command = ["xvfb-run", "-a", *server, "-s", "-screen 0 1024x768x24", *command]
    if program is None:
        program = tree / "bin" / ("FreeCAD" if gui else "FreeCADCmd")
    proc = _run([*command, str(program), "-t", name], cwd=tree, env=env, merge_output=True)
    output = proc.stdout + "\n" + (proc.stderr or "")
    require_clean(output)
    summaries = list(re.finditer(r"^Ran \d+ tests? in [^\n]*s\s*$", output, re.MULTILINE))
    tail = output[summaries[-1].end():].lstrip().splitlines() if summaries else []
    if not tail or not re.fullmatch(r"OK(?: \([^\n]*\))?", tail[0]):
        raise RuntimeError(f"{name} has no successful final unittest summary\n{output[-4000:]}")
    return unittest_cases_ran(output)


def _freecad_python_names(repo_root: Path, changed: set[str]) -> set[str]:
    return {name for name in _python_scored(changed)
            if name.startswith("src/") and _needs_freecad(repo_root, name)}


def freecad_python_targets(
    repo_root: Path, build_dir: Path, changed: set[str],
) -> tuple[dict[Path, str], list[str]]:
    """Content-verified build copies and GUI suites for scored embedded Python."""
    copies: dict[Path, str] = {}
    suites: set[str] = set()
    for name in sorted(_freecad_python_names(repo_root, changed)):
        source = Path(name)
        if name == "src/App/FreeCADInit.py":
            registered = registered_suites(build_dir / "Mod" / "Test" / "Init.py")
            if "TestFreeCADInit" not in registered:
                raise RuntimeError(f"no TestFreeCADInit suite registered for {name}")
            registered = ["TestFreeCADInit"]
            built = build_dir / source
        elif name == "src/Mod/Mesh/App/MeshTestsApp.py":
            # MeshScripts flattens this resource, and its suite is registered
            # by Init.py rather than the workbench's GUI suite in InitGui.py.
            registered = registered_suites(build_dir / "Mod" / "Mesh" / "Init.py")
            if "MeshTestsApp" not in registered:
                raise RuntimeError(f"no MeshTestsApp suite registered for {name}")
            registered = ["MeshTestsApp"]
            built = build_dir / "Mod" / "Mesh" / "MeshTestsApp.py"
        else:
            if source.parts[:2] != ("src", "Mod") or len(source.parts) < 4:
                raise RuntimeError(f"no module GUI suite for embedded Python: {name}")
            module = source.parts[2]
            registered = registered_suites(build_dir / "Mod" / module / "InitGui.py")
            if not registered:
                raise RuntimeError(f"no GUI test suite registered for {name}")
            built = build_dir.joinpath(*source.parts[1:])
        if not built.is_file() or built.read_bytes() != (repo_root / source).read_bytes():
            raise RuntimeError(f"build copy does not match {name}: {built}")
        copies[built.resolve()] = name
        suites.update(registered)
    return copies, sorted(suites)


def load_freecad_python_coverage(
    payload: dict, repo_root: Path, copies: dict[Path, str],
) -> dict[str, dict[int, LineCov]]:
    """Remap only content-verified build files; leave missing data missing."""
    if payload.get("meta", {}).get("branch_coverage") is not True:
        raise RuntimeError("embedded Python result has no branch coverage")
    files = {}
    for name, entry in payload.get("files", {}).items():
        path = (repo_root / name).resolve()
        source = copies.get(path)
        if source is None:
            continue
        if path.read_bytes() != (repo_root / source).read_bytes():
            raise RuntimeError(f"measured build copy does not match {source}: {path}")
        files[source] = entry
    return load_coverage_py_json({"files": files}, repo_root, set(copies.values()))


def freecad_coverage_startup_script() -> str:
    """FreeCAD's CLI sys.exit reaches C exit(), bypassing Python atexit.

    Save before that shortcut without stopping tracing: a test can catch an
    expected SystemExit and continue running more code afterward.
    """
    return coverage_startup_script() + (
        "import coverage as _fc_diffcov_coverage\n"
        "_fc_diffcov_exit = sys.exit\n"
        "def _fc_diffcov_save_and_exit(*args):\n"
        "    current = _fc_diffcov_coverage.Coverage.current()\n"
        "    if current is not None:\n"
        "        current.save()\n"
        "    _fc_diffcov_exit(*args)\n"
        "sys.exit = _fc_diffcov_save_and_exit\n"
    )


def _link_runtime_file(source: str | Path, destination: str | Path) -> str:
    """Keep the staged executable and libraries at their actual fixture paths."""
    try:
        os.link(Path(source).resolve(), destination)
    except OSError:
        shutil.copy2(source, destination)
    return str(destination)


def stage_multiconfig_runtime(build_dir: Path, stage: Path) -> Path:
    """Stage a marked Linux runtime using the already built executable and modules."""
    config = stage / "Release"
    config_bin = config / "bin"
    config_bin.mkdir(parents=True)
    executable = config_bin / "FreeCADCmd"
    _link_runtime_file(build_dir / "bin" / executable.name, executable)
    (config_bin / ".freecad-build-tree").touch()
    shutil.copytree(build_dir / "lib", config / "lib", copy_function=_link_runtime_file)
    for name in ("data", "doc", "Ext", "Tools"):
        source = build_dir / name
        if source.is_dir():
            (stage / name).symlink_to(source.resolve(), target_is_directory=True)

    shared_mod = stage / "Mod"
    shutil.copytree(build_dir / "Mod", shared_mod, copy_function=_link_runtime_file)
    config_mod = config / "Mod"
    config_mod.mkdir()
    # Bundled Pivy is a package, while ordinary workbench scripts stay shared.
    pivy = shared_mod / "pivy"
    if pivy.is_dir():
        pivy.rename(config_mod / pivy.name)
    for path in sorted(shared_mod.rglob("*.so*")):
        if path.is_file() and (path.name.endswith(".so") or ".so." in path.name):
            destination = config_mod / path.relative_to(shared_mod)
            destination.parent.mkdir(parents=True, exist_ok=True)
            path.rename(destination)
    return executable


def run_freecad_python_coverage(
    repo_root: Path, build_dir: Path, changed: set[str], output: Path,
) -> dict[str, dict[int, LineCov]]:
    """Collect branch coverage inside the modules' own FreeCAD GUI runs."""
    copies, suites = freecad_python_targets(repo_root, build_dir, changed)
    if not copies:
        return {}
    output.parent.mkdir(parents=True, exist_ok=True)
    private = Path(tempfile.mkdtemp(prefix="gui-", dir=output.parent))
    rc_path = private / "coveragerc"
    rc_path.write_text(
        "[run]\nbranch = True\nparallel = True\n"
        f"data_file = {private / '.coverage'}\n"
        "include =\n" + "".join(f"    {path}\n" for path in sorted(copies)),
        encoding="utf-8",
    )
    runs = [
        (suite, True, None, suite, None) for suite in suites
    ]
    if (
        "src/App/FreeCADInit.py" in copies.values()
        and (repo_root / _MULTICONFIG_FEATURE_TEST).is_file()
    ):
        executable = stage_multiconfig_runtime(build_dir, private / "multiconfig")
        runs.append((
            "TestFreeCADInit", False, executable, "TestFreeCADInit-multiconfig", "Release",
        ))
    for suite, gui, executable, run_name, expected_config in runs:
        home = private / run_name
        env = private_home(dict(os.environ), home)
        if expected_config is not None:
            env["FREECAD_TEST_BUILD_TREE_CONFIG"] = expected_config
        env["COVERAGE_PROCESS_START"] = str(rc_path)
        # Interpreter.cpp uses PyConfig_InitIsolatedConfig: PYTHONPATH is
        # ignored, but user_site_directory=1 enables this private user site.
        version = f"python{sys.version_info.major}.{sys.version_info.minor}"
        site = Path(env["HOME"]) / ".local" / "lib" / version / "site-packages"
        site.mkdir(parents=True)
        # Ubuntu already has sitecustomize.py in the stdlib, ahead of the
        # user site. usercustomize runs afterward from this private directory.
        (site / "usercustomize.py").write_text(freecad_coverage_startup_script(), encoding="utf-8")
        print(f"embedded Python coverage: {run_name}", flush=True)
        if run_suite(build_dir, suite, gui, env, home, program=executable) <= 0:
            raise RuntimeError(f"{suite} executed zero tests for embedded Python coverage")
    # Combine the raw arcs before JSON conversion, so different GUI suites
    # covering opposite branch destinations contribute their union.
    for command in (
        ["combine", f"--rcfile={rc_path}"],
        ["json", f"--rcfile={rc_path}", "-o", str(output)],
    ):
        _run([sys.executable, "-m", "coverage", *command], cwd=repo_root)
    return load_freecad_python_coverage(load_json_path(output), repo_root, copies)


# Test programs that run at once in the coverage step. The step shares the
# machine with the other test steps of the pipeline.
_CPP_RUN_JOBS = 3


def collect_gcov_coverage(
    gcda_files: list[Path], repo_root: Path, known: set[str],
) -> dict[str, dict[int, LineCov]]:
    """Run gcov on collected counter files and merge their JSON line maps."""
    gcov = _which(("gcov",))
    if gcov is None:
        raise RuntimeError("gcov is required to collect native coverage")
    coverage: dict[str, dict[int, LineCov]] = {}
    for gcda in gcda_files:
        _run([gcov, "--json-format", "-b", "-p", gcda.name], cwd=gcda.parent)
        for produced in gcda.parent.glob("*.gcov.json*"):
            coverage = merge_coverage(
                coverage,
                load_gcov_json(load_json_path(produced), repo_root, known),
            )
            produced.unlink(missing_ok=True)
    return coverage


def _multiconfig_fixture_sources(changed: set[str]) -> set[str]:
    return {
        name for name in changed
        if name.startswith(_MULTICONFIG_FIXTURE_PREFIX)
        and Path(name).suffix.lower() in _CPP_SUFFIXES + _HEADER_SUFFIXES
    }


def run_multiconfig_fixture_coverage(
    repo_root: Path, changed: set[str],
) -> dict[str, dict[int, LineCov]]:
    """Measure the isolated CMake graph fixture through its normal probe."""
    sources = _multiconfig_fixture_sources(changed)
    if not sources:
        return {}
    fixture = repo_root / "tests" / "multiconfig" / "fixture"
    cmake_lists = fixture / "CMakeLists.txt"
    if not cmake_lists.is_file():
        raise RuntimeError(f"changed fixture source has no CMake fixture: {cmake_lists}")
    cmake = _which(("cmake",))
    gcc = _which(("gcc",))
    gcov = _which(("gcov",))
    missing = [
        name for name, found in (("cmake", cmake), ("gcc", gcc), ("gcov", gcov))
        if found is None
    ]
    if missing:
        raise RuntimeError("isolated fixture coverage needs " + ", ".join(missing))
    with tempfile.TemporaryDirectory(prefix="fc-multiconfig-fixture-") as tmp_name:
        build = Path(tmp_name)
        _run([
            cmake, "-S", str(fixture), "-B", str(build),
            f"-DCMAKE_C_COMPILER={gcc}", "-DCMAKE_BUILD_TYPE=Debug",
            f"-DFREECAD_SOURCE_DIR={repo_root.resolve()}",
            "-DCMAKE_C_FLAGS=--coverage -fprofile-update=atomic",
            "-DCMAKE_EXE_LINKER_FLAGS=--coverage",
        ], cwd=repo_root)
        _run([cmake, "--build", str(build), "--target", "probe"], cwd=repo_root)
        probe = build / "bin" / "FreeCADCmd"
        if not probe.is_file():
            raise RuntimeError(f"isolated fixture probe is missing: {probe}")
        print("isolated multiconfig fixture coverage: running probe", flush=True)
        _run([str(probe)], cwd=build)
        gcda_files = sorted(build.rglob("*.gcda"))
        # The probe has no gtest summary; a successful run is one execution.
        require_cpp_execution(gcda_files, 1)
        coverage = collect_gcov_coverage(gcda_files, repo_root, sources)
    missing_sources = sorted(sources - set(coverage))
    if missing_sources:
        raise RuntimeError(
            "isolated fixture coverage is missing: " + ", ".join(missing_sources)
        )
    if not any(line.count > 0 for name in sources for line in coverage[name].values()):
        raise RuntimeError("isolated fixture probe executed zero measured lines")
    return {name: coverage[name] for name in sorted(sources)}


def run_cpp_coverage(
    repo_root: Path,
    build_dir: Path,
    changed: set[str],
    jobs: int,
) -> dict[str, dict[int, LineCov]]:
    rules, edges = load_ninja_build(build_dir)
    wanted = instrumentation_targets(changed)
    compile_edges = _edges_for_sources(edges, repo_root, wanted)
    direct = {name for name in changed if Path(name).suffix.lower() in _CPP_SUFFIXES}
    compiled_names = set()
    for edge in compile_edges.values():
        matched = _match_source(edge.explicit[0], repo_root, direct | wanted)
        if matched:
            compiled_names.add(matched)
    missing = sorted(direct - compiled_names)
    if missing:
        raise RuntimeError("changed C/C++ sources are not in the build: " + ", ".join(missing))
    if not compile_edges:
        return {}
    private = Path(tempfile.mkdtemp(prefix="fc-diffcov-"))

    # App's test binary embeds an absolute path to this worker. Recompile
    # only source files that use that definition, and relink their runners,
    # so the process backend executes the private instrumented copy.
    initial_links = _link_edges_for_objects(edges, rules, set(compile_edges))
    consumers = helper_consumers(edges, [edge.output for edge in initial_links])
    worker_rewrites: dict[str, str] = {}
    for helper, runners in consumers.items():
        for runner in runners:
            if not (build_dir / runner.output).is_file():
                raise RuntimeError(f"test runner {runner.output} for helper {helper} is unavailable")
        if Path(helper).name != "GeometryProcessTestWorker":
            continue
        for runner in runners:
            for obj in runner.explicit:
                edge = edges.get(obj)
                if edge is None or not edge.explicit:
                    continue
                source = build_dir / edge.explicit[0]
                if (source.is_file() and "GEOMETRY_PROCESS_TEST_WORKER_PATH" in
                        source.read_text(encoding="utf-8", errors="replace") and
                        "-DGEOMETRY_PROCESS_TEST_WORKER_PATH=" in edge.variables.get("DEFINES", "")):
                    compile_edges[obj] = edge
                    worker_rewrites[obj] = helper
        if helper not in worker_rewrites.values():
            raise RuntimeError(f"cannot redirect embedded worker path for {helper}")

    def compile_one(edge: NinjaEdge) -> tuple[str, str]:
        command = coverage_link_command(edge, rules, {}, edge.output)
        output = private / "obj" / edge.output
        output.parent.mkdir(parents=True, exist_ok=True)
        argv = compile_with_coverage(command, output)
        if edge.output in worker_rewrites:
            argv = rewrite_worker_macro(argv, worker_rewrites[edge.output], private / "tree")
        try:
            _run(argv, cwd=build_dir)
        except RuntimeError:
            if "-fprofile-update=atomic" not in argv:
                raise
            argv = [arg for arg in argv if arg != "-fprofile-update=atomic"]
            _run(argv, cwd=build_dir)
        return edge.output, str(output)

    workers = max(1, jobs)
    object_map: dict[str, str] = {}
    with ThreadPoolExecutor(max_workers=workers) as pool:
        futures = [pool.submit(compile_one, edge) for edge in compile_edges.values()]
        for future in as_completed(futures):
            key, value = future.result()
            object_map[key] = value

    link_edges = _link_edges_for_objects(edges, rules, set(object_map))
    lib_dir = private / "lib"
    lib_dir.mkdir()
    linked_outputs: list[str] = []
    for edge in link_edges:
        destination = lib_dir / Path(edge.output).name
        command = with_coverage_link(coverage_link_command(edge, rules, object_map, str(destination)))
        script = private / f"link-{len(linked_outputs)}.sh"
        script.write_text(command, encoding="utf-8")
        _run(["sh", str(script)], cwd=build_dir)
        linked_outputs.append(edge.output)
    env = coverage_run_environment(build_dir, lib_dir, build_library_redirect(private))
    tree = run_tree(build_dir, lib_dir, private, linked_outputs)
    binaries = relevant_test_binaries(tree, edges, linked_outputs, set(object_map))
    suites = functional_suites(tree, linked_outputs, changed)
    if not binaries and not suites:
        binaries = binaries_to_run(tree, lib_dir, linked_outputs)
    def run_binary(binary: Path) -> int:
        return run_native_test(binary, build_dir, private_home(env, private / "home" / binary.name))

    # gcov merges the counters of processes that share an object file under a
    # file lock, so the programs can run at the same time.
    runs = [(binary.name, lambda binary=binary: run_binary(binary)) for binary in binaries]
    runs += [
        (name, lambda name=name, gui=gui, index=index: run_suite(
            tree, name, gui, env, private / "home" / name, display=100 + 10 * index,
        ))
        for index, (name, gui) in enumerate(suites)
    ]

    def timed(name: str, run) -> tuple[str, int, float]:
        print(f"== coverage run {name} ==", flush=True)
        started = time.monotonic()
        return name, run(), time.monotonic() - started

    executed_tests = 0
    errors: list[str] = []
    with ThreadPoolExecutor(max_workers=max(1, min(jobs, _CPP_RUN_JOBS))) as pool:
        for future in as_completed([pool.submit(timed, name, run) for name, run in runs]):
            try:
                name, ran, seconds = future.result()
            except RuntimeError as error:
                errors.append(str(error))
                continue
            print(f"== coverage done {name}: {ran} tests, {seconds:.0f}s ==", flush=True)
            if ran <= 0:
                errors.append(f"{name} executed zero tests")
            executed_tests += ran
    if errors:
        raise RuntimeError("\n".join(sorted(errors)))
    gcda_files = list((private / "obj").rglob("*.gcda"))
    require_cpp_execution(gcda_files, executed_tests)
    print(f"diff-line coverage: executed {executed_tests} c++ test cases", flush=True)
    return collect_gcov_coverage(gcda_files, repo_root, changed)


# Python coverage works here, inside the checkout: build/ may be a build slot
# that other pipelines share. Git ignores the folder.
PYTHON_SCRATCH = Path(".ci-diff-coverage")


def _git_head(repo_root: Path) -> str:
    proc = subprocess.run(
        ["git", "-C", str(repo_root), "rev-parse", "HEAD"],
        stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True, check=False,
    )
    return proc.stdout.strip() if proc.returncode == 0 else ""


def _python_fingerprint(repo_root: Path, changed: dict[str, set[int]]) -> dict:
    return {
        "head": _git_head(repo_root),
        "changed": {name: sorted(lines) for name, lines in sorted(changed.items())},
    }


def save_python_coverage(
    path: Path, repo_root: Path, changed: dict[str, set[int]], coverage: dict[str, dict[int, LineCov]],
) -> None:
    """Hand the Python result to the step that gives the verdict after the build."""
    payload = _python_fingerprint(repo_root, changed)
    payload["files"] = {
        name: {str(number): [line.count, list(line.branches)] for number, line in sorted(lines.items())}
        for name, lines in sorted(coverage.items())
    }
    path.parent.mkdir(parents=True, exist_ok=True)
    partial = path.with_name(path.name + ".partial")
    partial.write_text(json.dumps(payload), encoding="utf-8")
    partial.replace(path)


def load_python_coverage(
    path: Path, repo_root: Path, changed: dict[str, set[int]],
) -> dict[str, dict[int, LineCov]] | None:
    """The saved Python result, or None when it is missing or was made for another diff."""
    try:
        payload = json.loads(path.read_text(encoding="utf-8"))
        files = {
            name: {int(number): LineCov(int(count), [int(taken) for taken in branches])
                   for number, (count, branches) in lines.items()}
            for name, lines in payload["files"].items()
        }
    except (OSError, ValueError, KeyError, TypeError, AttributeError) as error:
        print(f"python coverage: no usable result in {path} ({type(error).__name__}); measuring here", flush=True)
        return None
    expected = _python_fingerprint(repo_root, changed)
    if {key: payload.get(key) for key in expected} != expected:
        print(f"python coverage: {path} was made for another commit or diff; measuring here", flush=True)
        return None
    print(f"python coverage: from {path}", flush=True)
    return files


def enforce(
    repo_root: Path,
    build_dir: Path,
    percent: int,
    jobs: int,
    python_json: Path | None = None,
    python_only: bool = False,
) -> int:
    """Run the gate. With ``python_only``, measure the Python lines and save them to ``python_json``.

    The verdict run loads a matching ``python_json`` instead of running the
    Python tests again, and measures them itself when it does not match.
    """
    base = detect_git_base(repo_root)
    print(f"== diff-line coverage against {base} ==", flush=True)
    changed = measured_sources(parse_added_lines(git_diff(repo_root, base)))
    py_changed = {name: lines for name, lines in changed.items() if Path(name).suffix.lower() in _PY_SUFFIXES}
    scratch = repo_root / PYTHON_SCRATCH / "coverage.json"
    if python_only:
        if python_json is None:
            raise ValueError("measuring only Python needs a file to save the result to")
        coverage = run_python_coverage(repo_root, set(py_changed), scratch, jobs) if py_changed else {}
        save_python_coverage(python_json, repo_root, py_changed, coverage)
        print(
            f"python coverage: {len(py_changed)} changed file(s), {len(coverage)} measured; "
            "freecad-diff-coverage gives the verdict",
            flush=True,
        )
        return 0
    if not changed:
        print("diff-line coverage: no changed C/C++ or Python lines")
        print("PASS")
        return 0
    py_names = set(py_changed)
    cpp_names = {name for name in changed if Path(name).suffix.lower() in _CPP_SUFFIXES + _HEADER_SUFFIXES}
    maps = []
    if py_names:
        saved = load_python_coverage(python_json, repo_root, py_changed) if python_json else None
        plain = saved if saved is not None else run_python_coverage(repo_root, py_names, scratch, jobs)
        embedded = _freecad_python_names(repo_root, py_names)
        # These files must be measured inside FreeCAD. Host mocks cannot
        # substitute for absent GUI data, or merge branch slots without their
        # destination identities. The GUI suites combine their raw arcs above.
        maps.append({name: lines for name, lines in plain.items() if name not in embedded})
        maps.append(run_freecad_python_coverage(
            repo_root, build_dir, py_names, repo_root / PYTHON_SCRATCH / "gui" / "coverage.json",
        ))
    if cpp_names:
        fixture_names = _multiconfig_fixture_sources(cpp_names)
        if fixture_names:
            maps.append(run_multiconfig_fixture_coverage(repo_root, fixture_names))
        native_names = cpp_names - fixture_names
        if native_names:
            maps.append(run_cpp_coverage(repo_root, build_dir, native_names, jobs))
    result = evaluate_gate(changed, merge_coverage(*maps), _read_sources(repo_root, changed), percent)
    print(format_gate(result, percent))
    return 0 if result.ok else 1


def evaluate_files(diff_file: Path, coverage_files: list[Path], kind: str, percent: int) -> int:
    changed = measured_sources(parse_added_lines(diff_file.read_text(encoding="utf-8")))
    loader = {"gcov": load_gcov_json, "llvm": load_llvm_cov_json, "py": load_coverage_py_json}[kind]
    coverage: dict[str, dict[int, LineCov]] = {}
    known = set(changed)
    for path in coverage_files:
        coverage = merge_coverage(coverage, loader(load_json_path(path), None, known))
    result = evaluate_gate(changed, coverage, {}, percent)
    print(format_gate(result, percent))
    return 0 if result.ok else 1


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Require 85% coverage on PR-modified lines and branches.")
    parser.add_argument("--smoke-tools", action="store_true")
    parser.add_argument("--enforce", action="store_true")
    parser.add_argument("--build-dir", default="build/debug")
    parser.add_argument("--threshold", type=int, default=THRESHOLD_PERCENT)
    parser.add_argument("--jobs", type=int, default=4)
    parser.add_argument("--diff-file")
    parser.add_argument("--gcov-json", action="append", default=[])
    parser.add_argument("--llvm-json", action="append", default=[])
    parser.add_argument("--coverage-json", action="append", default=[])
    parser.add_argument("--python-only", action="store_true",
                        help="with --enforce: measure the Python lines only and save them to --python-json")
    parser.add_argument("--python-json",
                        help="with --enforce: Python result to save (--python-only) or to load when it matches")
    args = parser.parse_args(argv)
    if args.smoke_tools:
        smoke_tools()
        return 0
    if args.diff_file:
        status = 0
        if args.gcov_json:
            status = max(status, evaluate_files(Path(args.diff_file), [Path(p) for p in args.gcov_json], "gcov", args.threshold))
        if args.llvm_json:
            status = max(status, evaluate_files(Path(args.diff_file), [Path(p) for p in args.llvm_json], "llvm", args.threshold))
        if args.coverage_json:
            status = max(status, evaluate_files(Path(args.diff_file), [Path(p) for p in args.coverage_json], "py", args.threshold))
        if not args.gcov_json and not args.llvm_json and not args.coverage_json:
            raise SystemExit("--diff-file requires gcov, llvm, or coverage JSON")
        return status
    if args.enforce:
        repo_root = Path(__file__).resolve().parents[2]
        python_json = repo_root / args.python_json if args.python_json else None
        return enforce(
            repo_root, repo_root / args.build_dir, args.threshold, args.jobs,
            python_json=python_json, python_only=args.python_only,
        )
    parser.error("choose --smoke-tools, --enforce, or --diff-file")
    return 2


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (RuntimeError, ValueError, OSError, json.JSONDecodeError, subprocess.SubprocessError) as error:
        print(f"diff-line coverage: {error}", file=sys.stderr)
        sys.exit(1)

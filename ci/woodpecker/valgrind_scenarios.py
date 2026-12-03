#!/usr/bin/env python3
"""Choose the Memcheck scenarios for a change from valgrind/scenarios.txt.

Each line printed for the runner is `name<TAB>kind<TAB>tests`. The reason for
every choice goes to stderr. When the changed files cannot be determined, all
scenarios run.
"""

from __future__ import annotations

import argparse
import fnmatch
import re
import subprocess
import sys
from pathlib import Path
from typing import NamedTuple

KINDS = ("cmd", "gui", "mcp")
# The name is part of the report file names, which use dots as separators.
_NAME = re.compile(r"[A-Za-z0-9][A-Za-z0-9_-]*")
# A change to the gate itself must prove every scenario.
GATE_PATHS = (
    "ci/woodpecker/*valgrind*",
    ".woodpecker/ci-valgrind-*.yml",
)


class ManifestError(ValueError):
    pass


class Scenario(NamedTuple):
    name: str
    kind: str
    tests: str
    paths: tuple[str, ...]
    reason: str


def load_scenarios(manifest: Path) -> list[Scenario]:
    scenarios: list[Scenario] = []
    for number, raw in enumerate(manifest.read_text(encoding="utf-8").splitlines(), 1):
        line = raw.split("#", 1)[0]
        if not line.strip():
            continue
        parts = [part.strip() for part in line.split("\t")]
        if len(parts) != 5 or not all(parts):
            raise ManifestError(f"{manifest}:{number} must be name, kind, tests, paths, and reason")
        name, kind, tests, paths, reason = parts
        if not _NAME.fullmatch(name):
            raise ManifestError(f"{manifest}:{number}: name {name!r} must be letters, digits, '_' or '-'")
        if kind not in KINDS:
            raise ManifestError(f"{manifest}:{number}: kind {kind!r} must be one of {', '.join(KINDS)}")
        if name in (known.name for known in scenarios):
            raise ManifestError(f"{manifest}:{number}: name {name!r} is used twice")
        if kind == "mcp" and any(known.kind == "mcp" for known in scenarios):
            # Each one installs its own copy of the package in the same place.
            raise ManifestError(f"{manifest}:{number}: only one mcp scenario can run at a time")
        scenarios.append(Scenario(name, kind, tests, tuple(paths.split()), reason))
    if not scenarios:
        raise ManifestError(f"{manifest} lists no scenario")
    return scenarios


def _git(repo: Path, *args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(["git", "-C", str(repo), *args], capture_output=True, text=True, check=False)


def changed_files(repo: Path, target: str) -> list[str] | None:
    """The files that differ from the merge base with TARGET, or None if unknown."""
    if not target:
        return None
    _git(repo, "fetch", "--quiet", "--depth=200", "origin", f"+refs/heads/{target}:refs/remotes/origin/{target}")
    # Both names of a renamed file count.
    diff = _git(repo, "diff", "-z", "--name-only", "--no-renames", f"origin/{target}...HEAD")
    if diff.returncode != 0:
        print(f"no diff against origin/{target}: {diff.stderr.strip()}", file=sys.stderr)
        return None
    return [path for path in diff.stdout.split("\0") if path]


def _first_match(patterns: tuple[str, ...], files: list[str]) -> str | None:
    for path in files:
        if any(fnmatch.fnmatchcase(path, pattern) for pattern in patterns):
            return path
    return None


def choose(scenarios: list[Scenario], changed: list[str] | None) -> list[tuple[Scenario, str]]:
    """The scenarios to run, each with the reason it was chosen."""
    if changed is None:
        return [(scenario, "changed files unknown") for scenario in scenarios]
    gate = _first_match(GATE_PATHS, changed)
    if gate:
        return [(scenario, f"gate changed: {gate}") for scenario in scenarios]
    chosen = []
    for scenario in scenarios:
        if scenario.paths == ("*",):
            chosen.append((scenario, "always"))
            continue
        match = _first_match(scenario.paths, changed)
        if match:
            chosen.append((scenario, f"changed: {match}"))
    return chosen


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--manifest", type=Path, required=True)
    parser.add_argument("--repo", type=Path, required=True)
    parser.add_argument("--target", default="", help="target branch of the pull request; empty runs everything")
    args = parser.parse_args(argv)
    try:
        scenarios = load_scenarios(args.manifest)
    except ManifestError as exc:
        print(f"FATAL: {exc}", file=sys.stderr)
        return 1
    chosen = choose(scenarios, changed_files(args.repo, args.target))
    for scenario, why in chosen:
        print(f"{scenario.name}\t{scenario.kind}\t{scenario.tests}")
        print(f"scenario {scenario.name}: {why}", file=sys.stderr)
    skipped = [scenario.name for scenario in scenarios if scenario not in [found for found, _ in chosen]]
    print(f"scenarios: {len(chosen)} of {len(scenarios)}; not needed: {' '.join(skipped) or 'none'}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())

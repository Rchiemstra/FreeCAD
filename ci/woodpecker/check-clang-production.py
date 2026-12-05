#!/usr/bin/env python3
"""Compile FreeCAD production translation units with Clang (-fsyntax-only), without producing objects.

Always checks the baseline anchor TU (default: src/App/DocumentPyImp.cpp).
When ``--changed-since`` or ``--auto-changed`` is provided, also discovers
PR-modified C++ translation units (and peer TUs for modified headers) present
in ``compile_commands.json`` and compiles them in parallel with Clang.
"""

from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys

_CPP_SOURCE_SUFFIXES = frozenset({".cpp", ".cc", ".cxx"})
_HEADER_SUFFIXES = frozenset({".h", ".hpp", ".hxx"})


def clang_command(entry, compiler, source):
    """Translate one CMake compile command without interpreting it in a shell."""
    args = entry.get("arguments")
    if args is None:
        args = shlex.split(entry["command"])
    if not isinstance(args, list) or not all(isinstance(arg, str) for arg in args):
        raise ValueError("compile command arguments must be a string list")
    args = list(args)
    if args and Path(args[0]).name == "ccache":
        args.pop(0)
    if not args or Path(args[0]).name not in ("g++", "c++"):
        raise ValueError("expected the configured GCC C++ compiler in compile_commands.json")
    # Clang expands bare @response tokens before interpreting option operands.
    if any(arg.startswith("@") for arg in args[1:]):
        raise ValueError("unsupported response-file argument")
    # CMake/Ninja emits ... -o OBJECT -c SOURCE. Do not infer the source from
    # another operand such as -I or -o: only the final -c input counts.
    if len(args) < 5 or args[-4] != "-o" or args[-2] != "-c":
        raise ValueError("expected CMake compile suffix: -o OBJECT -c SOURCE")
    output, actual_input = args[-3], args[-1]
    if not output or output.startswith("-") or not actual_input or actual_input.startswith("-"):
        raise ValueError("invalid output or source in CMake compile suffix")
    directory = Path(entry["directory"])
    if (directory / actual_input).resolve() != source:
        raise ValueError("CMake -c input is not the selected production source")
    if (directory / output).resolve() == source:
        raise ValueError("CMake output must differ from the source")

    # Permit only the GCC Debug CMake flags needed by FreeCAD translation units.
    # Unknown options are errors: alternate driver actions, forwarded options,
    # response files and dependency-output flags must not turn this into a
    # successful preprocessing/driver-only run or create side effects.
    prefix = args[1:-4]
    separate_operands = {"-D", "-U", "-I", "-isystem", "-iquote", "-idirafter"}
    exact_flags = {
        "-fPIC", "-fpic", "-fPIE", "-fpie", "-pthread", "-pipe",
        "-fopenmp", "-fdiagnostics-color", "-fno-diagnostics-color",
    }
    # GCC-only flags that Clang rejects; safe to drop for syntax-only parity.
    gcc_only_drop = {"-fext-numeric-literals"}
    patterns = (
        r"-D.+", r"-U.+", r"-I.+", r"-isystem.+", r"-iquote.+", r"-idirafter.+",
        r"-W[A-Za-z0-9][A-Za-z0-9_=-]*",
        r"-g(?:[0-3]|gdb[0-3]?)?", r"-O(?:[0-3sgz]|fast)?",
        r"-std=(?:c\+\+|gnu\+\+)(?:[0-9]{2}|2[abcz])",
        r"-fdiagnostics-color=(?:auto|always|never)",
    )
    translated: list[str] = []
    i = 0
    while i < len(prefix):
        arg = prefix[i]
        if arg in separate_operands:
            if i + 1 >= len(prefix) or not prefix[i + 1] or prefix[i + 1].startswith("-"):
                raise ValueError(f"unsupported or missing compiler option operand: {arg}")
            translated.extend((arg, prefix[i + 1]))
            i += 2
            continue
        if arg in gcc_only_drop:
            i += 1
            continue
        if arg not in exact_flags and not any(re.fullmatch(pattern, arg) for pattern in patterns):
            raise ValueError(f"unsupported compiler option: {arg}")
        translated.append(arg)
        i += 1
    return [compiler, *translated, actual_input, "-fsyntax-only"]


def _index_entries(entries: list[dict]) -> dict[Path, list[dict]]:
    by_path: dict[Path, list[dict]] = {}
    for entry in entries:
        directory = Path(entry["directory"])
        candidate = Path(entry["file"])
        if not candidate.is_absolute():
            candidate = directory / candidate
        try:
            resolved = candidate.resolve()
        except OSError:
            continue
        by_path.setdefault(resolved, []).append(entry)
    return by_path


def _detect_git_base(repo_root: Path) -> str | None:
    target = os.environ.get("CI_COMMIT_TARGET_BRANCH", "").strip()
    if target:
        for ref in (f"origin/{target}", target):
            res = subprocess.run(
                ["git", "-C", str(repo_root), "rev-parse", "--verify", "--quiet", ref],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                check=False,
            )
            if res.returncode == 0:
                return ref
    res = subprocess.run(
        ["git", "-C", str(repo_root), "rev-parse", "--verify", "--quiet", "HEAD~1"],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        check=False,
    )
    return "HEAD~1" if res.returncode == 0 else None


def discover_changed_sources(
    repo_root: Path,
    base_ref: str,
    indexed_entries: dict[Path, list[dict]],
    *,
    max_changed: int = 40,
) -> list[Path]:
    """Return compiled C++ TUs affected by git diff ``base_ref...HEAD``."""
    proc = subprocess.run(
        ["git", "-C", str(repo_root), "diff", "--name-only", "--diff-filter=d", f"{base_ref}...HEAD"],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        check=False,
    )
    if proc.returncode != 0:
        return []
    direct: list[Path] = []
    header_dirs: list[Path] = []
    seen: set[Path] = set()
    for rel in proc.stdout.splitlines():
        rel = rel.strip()
        if not rel:
            continue
        path = (repo_root / rel).resolve()
        if path.suffix.lower() in _CPP_SOURCE_SUFFIXES:
            if path in indexed_entries and len(indexed_entries[path]) == 1 and path not in seen:
                seen.add(path)
                direct.append(path)
        elif path.suffix.lower() in _HEADER_SUFFIXES:
            header_dirs.append(path.parent)

    # For modified headers, pick peer .cpp TUs in the same directory so header
    # incompatibilities under Clang are caught even without a .cpp edit.
    peer_candidates: list[Path] = []
    if header_dirs:
        header_dir_set = set(header_dirs)
        for tu_path, tu_entries in sorted(indexed_entries.items()):
            if tu_path in seen or len(tu_entries) != 1:
                continue
            if tu_path.suffix.lower() not in _CPP_SOURCE_SUFFIXES:
                continue
            if tu_path.parent in header_dir_set:
                seen.add(tu_path)
                peer_candidates.append(tu_path)

    selected = [*direct, *peer_candidates]
    return selected[:max_changed]


def _run_one(entry: dict, compiler: str, source: Path) -> tuple[Path, int, str]:
    command = clang_command(entry, compiler, source)
    header = f"Clang production syntax check: {shlex.join(command)}\n"
    proc = subprocess.run(
        command,
        cwd=entry["directory"],
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        errors="replace",
        check=False,
    )
    return source, proc.returncode, header + (proc.stdout or "")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--database", default="build/debug/compile_commands.json")
    parser.add_argument("--source", default="src/App/DocumentPyImp.cpp")
    parser.add_argument("--extra-source", action="append", default=[])
    parser.add_argument("--compiler", default="clang++")
    parser.add_argument(
        "--changed-since",
        default=None,
        help="Git base ref to discover additional changed C++ TUs",
    )
    parser.add_argument(
        "--auto-changed",
        action="store_true",
        help="Auto-detect git diff base (CI_COMMIT_TARGET_BRANCH or HEAD~1) and also check changed C++ TUs",
    )
    parser.add_argument("--max-changed", type=int, default=40)
    parser.add_argument("--jobs", type=int, default=1)
    parser.add_argument("--repo-root", default=".")
    options = parser.parse_args(argv)
    try:
        if options.jobs < 1:
            raise ValueError(f"--jobs must be >= 1, got {options.jobs}")
        compiler = shutil.which(options.compiler)
        if not compiler:
            raise ValueError(f"required Clang compiler not found: {options.compiler}")
        # which() can return ./clang++; the compile runs in another directory.
        # Keep the basename/symlink so Clang selects the intended driver mode.
        compiler = str(Path(compiler).absolute())
        anchor = Path(options.source).resolve(strict=True)
        entries = json.loads(Path(options.database).read_text(encoding="utf-8"))
        if not isinstance(entries, list):
            raise ValueError("compilation database is not a list")
        indexed = _index_entries(entries)

        targets: list[Path] = [anchor]
        seen = {anchor}
        for raw in options.extra_source:
            resolved = Path(raw).resolve(strict=True)
            if resolved not in seen:
                seen.add(resolved)
                targets.append(resolved)

        base_ref = options.changed_since
        if base_ref is None and options.auto_changed:
            base_ref = _detect_git_base(Path(options.repo_root).resolve())
        if base_ref:
            changed = discover_changed_sources(
                Path(options.repo_root).resolve(),
                base_ref,
                indexed,
                max_changed=options.max_changed,
            )
            for path in changed:
                if path not in seen:
                    seen.add(path)
                    targets.append(path)

        plan: list[tuple[dict, Path]] = []
        for source in targets:
            matches = indexed.get(source, [])
            if len(matches) != 1:
                raise ValueError(
                    f"expected one production compile command for {source}, found {len(matches)}"
                )
            # Validate every command up front so malformed entries fail closed
            # before running any compiler subprocess.
            clang_command(matches[0], compiler, source)
            plan.append((matches[0], source))

        if len(plan) == 1:
            entry, source = plan[0]
            command = clang_command(entry, compiler, source)
            print("Clang production syntax check:", shlex.join(command), flush=True)
            return subprocess.run(command, cwd=entry["directory"], check=False).returncode

        workers = min(options.jobs, len(plan))
        print(
            f"Clang production syntax check: {len(plan)} translation unit(s) (jobs={workers})",
            flush=True,
        )
        first_failure = 0
        if workers == 1:
            results = [_run_one(entry, compiler, source) for entry, source in plan]
        else:
            results = []
            with ThreadPoolExecutor(max_workers=workers) as pool:
                futs = {
                    pool.submit(_run_one, entry, compiler, source): source
                    for entry, source in plan
                }
                for fut in as_completed(futs):
                    results.append(fut.result())
            order = {src: idx for idx, (_, src) in enumerate(plan)}
            results.sort(key=lambda item: order[item[0]])

        for source, rc, output in results:
            sys.stdout.write(output)
            sys.stdout.flush()
            if rc != 0 and first_failure == 0:
                first_failure = rc
        if first_failure == 0:
            print(f"Clang production syntax check: OK ({len(plan)} TUs)", flush=True)
        return first_failure
    except (OSError, ValueError, KeyError, TypeError, json.JSONDecodeError) as exc:
        print(f"Clang production syntax check failed: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())

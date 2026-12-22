#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""
run_gui_tests.py

Discover GUI test suites by comparing registered test units from `FreeCAD -t` against
`FreeCADCmd -t`, and run each GUI test module using the specified FreeCAD executable.

Usage:
    run_gui_tests.py [FREECAD_EXEC]

If FREECAD_EXEC is omitted the script falls back to 'FreeCAD' on PATH.
If FREECAD_EXEC is a directory containing bin/FreeCAD, that binary is used.
If FREECAD_EXEC is an executable path, it is used directly.

This script returns 0 if all GUI modules run successfully. Otherwise it returns the last non-zero
exit code.

Output is streamed live. Two limits bound each module:

* FREECAD_GUI_TEST_MODULE_TIMEOUT is the wall-clock budget for the whole module (default 900
  seconds). It has to cover the slowest run on a loaded machine.
* FREECAD_GUI_TEST_STALL_TIMEOUT is the longest time without any output (default: the module
  budget). unittest prints a line per test, so this finds a hung test long before a budget that is
  wide enough for a slow module would.

Reaching either limit collects bounded gdb diagnostics, kills the process group, and fails the
module with exit code 124.
"""

from __future__ import annotations
import re
import codecs
import math
import selectors
import signal
import struct
import sys
import subprocess
import os
import shutil
import tempfile
import time
import zlib
from collections import Counter, defaultdict
from collections.abc import Callable, Sequence
from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path
import threading

# Required GUI suites. Extra registered GUI suites are allowed; a missing
# required suite is a discovery failure, not a skip.
EXPECTED_GUI_SUITES: tuple[str, ...] = (
    "GuiDocument",
    "TestSpreadsheetWindowGui",
    "TestSketcherGui",
    "TestPartDesignGui",
    "TestPartGui",
    "MeshTestsGui",
    "TestDraftGui",
    "TestArchGui",
    "TestTechDrawGui",
    "TestImportGui",
    "TestOpenSCADGui",
    "TestMaterialsGui",
    "TestCAMGui",
    "TestAssemblyGui",
)

# These InitGui suites were previously absent from both CI test runners.
# Each must execute at least one non-skipped test.
NEWLY_REQUIRED_GUI_SUITES: tuple[str, ...] = (
    "Workbench",
    "Menu",
    "TestGraphicsViewWrapping",
    "TestMDIView",
    "TestRubberbandSelection",
    "TestSelectionVisual",
    "TestCornerAxisCrossVisual",
    "TestCoinNodeSnapshots",
    "TestViewProviderLink",
    "TestPartPreview",
    "TestStartGui",
)

# Diagnostic class units. Never a substitute for the aggregate TestSketcherGui.
SKETCHER_GUI_CLASS_UNITS: tuple[str, ...] = (
    "SketcherTests.TestConstraintPreselectionGui.SketcherGuiTestCases",
    "SketcherTests.TestDistanceLabelExtensionGui.TestDistanceLabelExtensionGui",
    "SketcherTests.TestConstraintCommandsGui.TestConstraintCommandsGui",
    "SketcherTests.TestOnViewParameterGui.TestOnViewParameterGui",
    "SketcherTests.TestPlacementUpdate.TestSketchPlacementUpdate",
    "SketcherTests.TestExternalFacePreselection.TestExternalFacePreselection",
    "SketcherTests.TestSketcherOffsetGui.TestSketcherOffsetGui",
)

_RAN_TESTS = re.compile(r"^Ran (\d+) tests?\b", re.MULTILINE)
# unittest's final status line: "OK", "OK (skipped=2)", "FAILED (failures=1, errors=2)".
# Anchored to the whole line so diagnostics like "FAILED to load ..." never match.
_OUTCOME = re.compile(r"^(OK|FAILED|NO TESTS RAN)(?:\s*\(([^)]*)\))?\s*$")

_LISTING_HEADER = "Registered test units:"
_LISTING_FOOTER = "Please choose one or use 0 for all"
_UNITTEST_RULE = re.compile(r"^-{10,}$")
_TEST_UNIT_NAME = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*(?:\.[A-Za-z_][A-Za-z0-9_]*)*$")

RunCommand = Callable[[list[str]], tuple[int, str]]


def find_executable(arg: str | None) -> str:
    """Return the FreeCAD executable path to use.

    If `arg` is None or empty, returns the plain name 'FreeCAD' which will be looked up on PATH. If
    `arg` is a directory and contains `bin/FreeCAD` that binary will be returned. If `arg` is a file
    path it is returned as-is. Otherwise the original argument is returned.

    Common use cases: use the FreeCAD binary from a build directory or an installed FreeCAD prefix.
    """
    if not arg:
        return "FreeCAD"
    p = Path(arg)
    if p.is_dir():
        candidate = p / "bin" / "FreeCAD"
        if candidate.exists():
            return str(candidate)
    if p.is_file():
        return str(p)
    # fallback: return as-is (may be on PATH)
    return arg


def resolve_gui_executable(freecad_exec: str) -> str | None:
    """Resolve the actual executable once, including PATH and symlinks."""
    has_dir = os.sep in freecad_exec or (os.altsep is not None and os.altsep in freecad_exec)
    located = freecad_exec if has_dir else shutil.which(freecad_exec)
    if not located:
        return None
    try:
        path = Path(located).resolve(strict=True)
    except (OSError, RuntimeError):
        return None
    if not path.is_file() or not os.access(str(path), os.X_OK):
        return None
    return str(path)


def find_console_executable(freecad_exec: str) -> str | None:
    """Return the resolved console target only if it shares the GUI's build directory."""
    resolved = resolve_gui_executable(freecad_exec)
    if not resolved:
        return None
    path = Path(resolved)
    name = path.name
    if name.startswith("FreeCADCmd"):
        return str(path)
    cmd_name = name.replace("FreeCAD", "FreeCADCmd", 1) if name.startswith("FreeCAD") else (
        "FreeCADCmd.exe" if name.lower().endswith(".exe") else "FreeCADCmd"
    )
    sibling = path.with_name(cmd_name)
    target = resolve_gui_executable(str(sibling))
    if target and Path(target).parent == path.parent:
        return target
    return None


def validate_executable(path: str) -> tuple[bool, str]:
    """Return (ok, message). Checks if the executable exists or is likely on PATH.

    This is best effort: if a bare name is given (e.g. 'FreeCAD') we can't stat it here, so we
    accept it but warn. If the path points to a file, we check executability. Also warn if the name
    looks like the CLI-only 'FreeCADCmd'.
    """
    p = Path(path)
    if p.is_file():
        if not os.access(str(p), os.X_OK):
            return False, f"File exists but is not executable: {path}"
        if p.name.endswith("FreeCADCmd"):
            return (
                True,
                (
                    "Warning: executable looks like 'FreeCADCmd' (CLI); GUI tests require the GUI "
                    "binary 'FreeCAD'."
                ),
            )
        return True, ""
    # Bare name or non-existent path: accept but warn
    if p.name.endswith("FreeCADCmd"):
        return (
            True,
            (
                "Warning: executable name looks like 'FreeCADCmd' (CLI); GUI tests require the GUI "
                "binary 'FreeCAD'."
            ),
        )
    return True, ""


_SHELL_FATAL_SIGNALS = {
    6: "SIGABRT", 7: "SIGBUS", 8: "SIGFPE", 9: "SIGKILL", 11: "SIGSEGV", 15: "SIGTERM"
}


def _format_rc(rc: int) -> str:
    """Describe a FreeCAD child exit, including Python's negative signal codes.

    A SIGSEGV child becomes ``returncode == -11``; ``sys.exit(-11)`` is 245.
    SIGABRT is ``-6``.
    """
    if rc < 0 or rc - 128 in _SHELL_FATAL_SIGNALS:
        number = -rc if rc < 0 else rc - 128
        name = _SHELL_FATAL_SIGNALS.get(number)
        return f"{rc} (killed by signal {number}{f' / {name}' if name else ''})"
    if rc == 245:
        return "245 (unsigned SIGSEGV / sys.exit(-11))"
    return str(rc)


def _died_from_signal(rc: int) -> bool:
    """Recognize direct signal exits and known shell-wrapped fatal signals."""
    return rc < 0 or rc == 245 or rc - 128 in _SHELL_FATAL_SIGNALS


def _ensure_headless_gl() -> None:
    os.environ.setdefault("QT_QPA_PLATFORM", "xcb")


def _log(message: str, *, error: bool = False) -> None:
    stream = sys.stderr if error else sys.stdout
    print(message, file=stream, flush=True)


def _with_crash_helper(cmd: list[str]) -> list[str]:
    """Prefix catchsegv when available so a GUI SIGSEGV prints a backtrace."""
    catchsegv = shutil.which("catchsegv")
    if catchsegv:
        return [catchsegv, *cmd]
    return cmd


def _line_buffered(cmd: list[str]) -> list[str]:
    """Force line-buffered FreeCAD stdout/stderr when piped (Docker CI)."""
    stdbuf = shutil.which("stdbuf")
    if stdbuf:
        return [stdbuf, "-oL", "-eL", *cmd]
    return cmd


# A separate launcher avoids preexec_fn (unsafe if the runner ever has threads).
# Linux preserves PR_SET_PTRACER across exec, allowing sibling gdb to attach
# under Yama without CAP_SYS_PTRACE. Seccomp can still deny it; see the fallback.
_PTRACE_LAUNCHER = """
import ctypes, os, sys
if sys.platform == 'linux':
    ctypes.CDLL(None).prctl(0x59616d61, ctypes.c_ulong(-1), 0, 0, 0)
try:
    os.execvp(sys.argv[1], sys.argv[1:])
except OSError as exc:
    print(str(exc), flush=True)
    sys.exit(127)
"""


def _allow_ptrace(cmd: list[str]) -> list[str]:
    """Let a sibling gdb attach to ``cmd``. The permission is lost when a process forks."""
    return [sys.executable, "-c", _PTRACE_LAUNCHER, *cmd]


def _seconds_setting(name: str, default: float) -> float:
    raw = os.environ.get(name)
    try:
        value = default if raw is None else float(raw)
    except ValueError as exc:
        raise ValueError(f"Invalid {name}: {exc}") from exc
    if not math.isfinite(value) or value <= 0:
        raise ValueError(f"Invalid {name}: must be finite and positive, got {raw!r}")
    return value


def _module_timeout() -> float:
    return _seconds_setting("FREECAD_GUI_TEST_MODULE_TIMEOUT", 900)


def _stall_timeout() -> float:
    return _seconds_setting("FREECAD_GUI_TEST_STALL_TIMEOUT", _module_timeout())


def _kill_process_group(proc: subprocess.Popen) -> None:
    # Do this even when the leader has exited: grandchildren may own the pipe.
    # gdb puts its inferior in another group in the same session. Kill those
    # groups too, before gdb, so even a stuck debugger cannot leave an orphan
    # holding our output pipe open.
    for entry in Path("/proc").glob("[0-9]*"):
        try:
            pid = int(entry.name)
            if os.getsid(pid) == proc.pid:
                group = os.getpgid(pid)
                if group != proc.pid:
                    os.killpg(group, signal.SIGKILL)
        except (ProcessLookupError, PermissionError):
            continue
    try:
        os.killpg(proc.pid, signal.SIGKILL)
    except ProcessLookupError:
        pass
    proc.wait()


def _gdb_capture(args: list[str], timeout: float, *, interrupt: bool = False) -> tuple[int, str]:
    """Bound gdb itself, including symbol loading and an optional inferior run."""
    with subprocess.Popen(
        args,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        errors="replace",
        start_new_session=True,
        env={**os.environ, "DEBUGINFOD_URLS": ""},
    ) as debugger:
        try:
            try:
                output, _ = debugger.communicate(timeout=timeout)
            except subprocess.TimeoutExpired:
                if not interrupt:
                    raise
                # Signal both gdb and its inferior, so `run` returns to the
                # subsequent `thread apply all bt`, even inside Docker.
                os.killpg(debugger.pid, signal.SIGINT)
                output, _ = debugger.communicate(timeout=60)
            return debugger.returncode, output
        except subprocess.TimeoutExpired:
            _kill_process_group(debugger)
            output, _ = debugger.communicate()
            return 124, output + "\ngdb diagnostic timed out.\n"
        finally:
            _kill_process_group(debugger)


def _gdb_commands() -> list[str]:
    return [
        "-ex",
        "set pagination off",
        "-ex",
        "set confirm off",
    ]


def _gdb_stacks() -> list[str]:
    return [
        "-ex",
        "thread apply all bt 30",
        "-ex",
        "thread 1",
        "-ex",
        "py-bt",  # Best effort: depends on installed Python gdb helpers.
    ]


def _timeout_backtrace(proc: subprocess.Popen, cmd: list[str], timeout: float) -> str:
    gdb = shutil.which("gdb")
    if not gdb:
        return "Cannot collect native backtraces: gdb is not installed.\n"
    # catchsegv can leave a shell as the group leader. Find the real FreeCAD
    # in that group rather than attaching to its wrapper.
    pid = proc.pid
    for entry in Path("/proc").glob("[0-9]*"):
        try:
            if (
                os.getpgid(int(entry.name)) == proc.pid
                and entry.joinpath("exe").resolve().name == "FreeCAD"
            ):
                pid = int(entry.name)
                break
        except (OSError, ValueError):
            continue
    _log(f"Collecting all-thread native backtraces with gdb (pid {pid}).")
    _, output = _gdb_capture(
        [gdb, "-batch", *_gdb_commands(), "-p", str(pid), *_gdb_stacks(), "-ex", "detach"],
        60,
    )
    if re.search(r"^#0\s", output, re.MULTILINE):
        return output
    _log(output)
    _log("gdb attach failed; killing the hung group and re-running once under gdb as parent.")
    _kill_process_group(proc)
    # Skip stdbuf/catchsegv: gdb must parent the actual executable, not a
    # shell wrapper that forks it (and may not be an ELF executable at all).
    native_cmd = cmd[-3:] if len(cmd) >= 3 and cmd[-2] == "-t" else cmd
    _, output = _gdb_capture(
        [gdb, "-batch", *_gdb_commands(), "-ex", "run", *_gdb_stacks(), "--args", *native_cmd],
        timeout,
        interrupt=True,
    )
    return output


def run_and_capture(
    cmd: list[str],
    *,
    stream: bool = True,
    env: dict[str, str] | None = None,
) -> tuple[int, str]:
    """Stream combined output live (unless ``stream=False``), retain it, and bound the entire process group.

    A silent child, a partial line, and a pipe held open by an orphan are all
    covered by the same two deadlines: one for the whole run and one for the
    time since the last output. Timeout is always exit code 124.
    """
    try:
        timeout = _module_timeout()
        stall_timeout = _stall_timeout()
    except ValueError as exc:
        output = f"{exc}\n"
        if stream:
            _log(output.rstrip())
        return 2, output
    started = last_output = time.monotonic()
    try:
        proc = subprocess.Popen(
            _allow_ptrace(cmd),
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            start_new_session=True,
            env=env,
        )
    except OSError as exc:
        output = f"Could not launch {cmd[0]}: {exc}\n"
        if stream:
            _log(output.rstrip())
        return 127, output
    chunks: list[str] = []
    decoder = codecs.getincrementaldecoder("utf-8")(errors="replace")
    try:
        with selectors.DefaultSelector() as selector:
            selector.register(proc.stdout, selectors.EVENT_READ)
            while selector.get_map() or proc.poll() is None:
                now = time.monotonic()
                elapsed = now - started
                silent = now - last_output
                remaining = min(timeout - elapsed, stall_timeout - silent)
                if remaining <= 0:
                    if elapsed >= timeout:
                        message = (
                            f"TIMEOUT: {cmd[-1]} after {timeout:g} s "
                            f"(last output {silent:.0f} s ago)\n"
                        )
                    else:
                        message = (
                            f"TIMEOUT: {cmd[-1]} printed nothing for {stall_timeout:g} s "
                            f"(running for {elapsed:.0f} s)\n"
                        )
                    if stream:
                        _log(message.rstrip())
                    chunks.append(message)
                    # A rerun needs no longer than this run took to get here.
                    trace = _timeout_backtrace(proc, cmd, elapsed)
                    if stream:
                        _log(trace.rstrip())
                    chunks.append(trace)
                    return 124, "".join(chunks)
                for key, _ in selector.select(min(remaining, 0.1)):
                    data = os.read(key.fd, 65536)
                    last_output = time.monotonic()
                    text = decoder.decode(data, final=not data)
                    chunks.append(text)
                    # Flush every read, including partial lines; readline()
                    # would block the watchdog on a child without a newline.
                    if stream:
                        sys.stdout.write(text)
                        sys.stdout.flush()
                    if not data:
                        selector.unregister(key.fileobj)
            return proc.wait(), "".join(chunks)
    finally:
        _kill_process_group(proc)
        proc.stdout.close()


def parse_registered_tests(output: str) -> list[str]:
    """Parse output from ``FreeCAD -t`` or ``FreeCADCmd -t`` into registered test unit names.

    Starts collecting after the literal ``Registered test units:`` header, stops at the
    ``TestApp.PrintAll()`` footer (``Please choose one or use 0 for all``) or unittest/shutdown
    trailer, and ignores blank lines and non-identifier diagnostic lines.
    """
    lines = output.splitlines()
    tests: list[str] = []
    started = False
    for ln in lines:
        if not started:
            if _LISTING_HEADER in ln:
                started = True
            continue
        s = ln.strip()
        if not s:
            continue
        if (
            s.startswith(_LISTING_FOOTER)
            or _UNITTEST_RULE.match(s)
            or _RAN_TESTS.match(s)
            or s == "System exit"
        ):
            break
        if not _TEST_UNIT_NAME.fullmatch(s):
            continue
        tests.append(s)
    return tests


def parse_completed_test_count(output: str) -> int | None:
    """Return the last unittest ``Ran N test(s)`` count, or None if missing."""
    matches = list(_RAN_TESTS.finditer(output))
    if not matches:
        return None
    return int(matches[-1].group(1))


def units_for_module(mod: str) -> list[str]:
    """Run the registered module first. Split Sketcher classes only as extras."""
    if mod == "TestSketcherGui":
        return [mod, *SKETCHER_GUI_CLASS_UNITS]
    return [mod]


def _parse_listing(
    listing_rc: int,
    listing_output: str,
    label: str,
) -> tuple[int, list[str], str]:
    if listing_rc != 0:
        return (
            1 if listing_rc < 0 else listing_rc,
            [],
            f"{label} failed with exit code {_format_rc(listing_rc)}.",
        )
    if _LISTING_HEADER not in listing_output:
        return 2, [], f"{label} output is missing '{_LISTING_HEADER}'."
    tests = parse_registered_tests(listing_output)
    if not tests:
        return 2, [], f"{label} listed no registered units."
    started = False
    complete = False
    for line in listing_output.splitlines():
        if not started:
            started = _LISTING_HEADER in line
            continue
        s = line.strip()
        if s == _LISTING_FOOTER:
            complete = True
            break
        if _UNITTEST_RULE.match(s) or _RAN_TESTS.match(s) or s == "System exit":
            break
    if not complete:
        return 2, [], f"{label} output is incomplete (missing '{_LISTING_FOOTER}' footer)."
    return 0, tests, ""


def discover_gui_suites(
    listing_rc: int,
    listing_output: str,
    console_listing_rc: int,
    console_listing_output: str,
    expected_suites: Sequence[str] = EXPECTED_GUI_SUITES,
) -> tuple[int, list[str], str]:
    """Return (exit_code, gui_suite_names, error). exit_code 0 means discovery is usable.

    Selects every suite added by GUI initialization (the multiset difference between
    ``FreeCAD -t`` and ``FreeCADCmd -t``) in registration order without duplicates, while also
    preserving any suite shared with the console registry whose name contains ``Gui`` or appears
    in ``expected_suites``.
    """
    gui_rc, gui_all, gui_err = _parse_listing(listing_rc, listing_output, "Test discovery")
    if gui_rc != 0:
        return gui_rc, [], gui_err

    console_rc, console_all, console_err = _parse_listing(
        console_listing_rc, console_listing_output, "Console test discovery"
    )
    if console_rc != 0:
        return console_rc, [], console_err

    expected_set = set(expected_suites)
    remaining_console = Counter(console_all)
    gui_tests: list[str] = []
    seen: set[str] = set()
    for name in gui_all:
        if remaining_console[name] > 0:
            remaining_console[name] -= 1
            if "Gui" not in name and name not in expected_set:
                continue
        if name in seen:
            continue
        seen.add(name)
        gui_tests.append(name)

    missing = [name for name in expected_suites if name not in gui_tests]
    if missing:
        return (
            3,
            gui_tests,
            "Expected GUI suites missing from discovery: " + ", ".join(missing) + ".",
        )
    if not gui_tests:
        return 3, [], "No GUI tests found in registered tests."
    return 0, gui_tests, ""


def parse_final_outcome(output: str) -> tuple[str | None, dict[str, int]]:
    """Return the unittest status that follows the last ``Ran N tests`` line.

    ``("OK", {"skipped": 2})`` for ``OK (skipped=2)``; ``(None, {})`` when the
    last summary has no status line after it (truncated or killed child).
    """
    matches = list(_RAN_TESTS.finditer(output))
    if not matches:
        return None, {}
    for line in output[matches[-1].end() :].splitlines():
        m = _OUTCOME.match(line.strip())
        if not m:
            continue
        counts: dict[str, int] = {}
        for item in (m.group(2) or "").split(","):
            key, sep, value = item.partition("=")
            if sep and value.strip().isdigit():
                counts[key.strip()] = int(value)
        return m.group(1), counts
    return None, {}


def evaluate_unit_result(rc: int, output: str, *, mandatory: bool = False) -> tuple[int, str]:
    """Require a completed, successful unittest run, not only a zero child exit.

    ``mandatory`` suites must also execute at least one test that is not skipped.
    """
    if rc == 124:
        return 124, "Module timed out; see watchdog backtraces above."
    if _died_from_signal(rc):
        return 1, f"GUI child segfaulted ({_format_rc(rc)})."
    completed = parse_completed_test_count(output)
    if completed is None:
        return 4, "Module produced no 'Ran N tests' summary."
    if completed < 1:
        return 4, "Module completed 0 tests."
    if rc != 0:
        return rc, f"Module exited with code {_format_rc(rc)}."
    outcome, counts = parse_final_outcome(output)
    if outcome is None:
        return 4, f"Module ran {completed} tests but printed no final OK/FAILED outcome."
    if outcome != "OK":
        return 1, f"Module reported {outcome} ({', '.join(f'{k}={v}' for k, v in counts.items())})."
    if mandatory and counts.get("skipped", 0) >= completed:
        return 4, f"Mandatory suite skipped all {completed} tests."
    return 0, ""


# fcrash v1, written from the signal handler. See src/Base/CrashReporter/Format.h.
# Little-endian header is 128 bytes; the first 77 are the fields below.
_FCRASH_MAGIC = 0x52434346  # 'FCCR'
_FCRASH_HEADER = struct.Struct("<IIQQqIIIIIIIIIIBBBBB")
_FCRASH_FRAME = struct.Struct("<QQII")
_FCRASH_NO_STRING = 0xFFFFFFFF
_SIGNAL_NAMES = {4: "SIGILL", 6: "SIGABRT", 7: "SIGBUS", 8: "SIGFPE", 11: "SIGSEGV"}

# Printed by FreeCADCmd between markers so startup logs can be ignored.
_CRASH_DECODE_PY = """
import FreeCAD as App
print("FCRASH_BEGIN")
reports = App.getCrashReports()
if not reports:
    print("FCRASH_EMPTY")
else:
    for report in reports:
        print("SYMBOLICATED %s" % int(bool(report.symbolicated)))
        print("FAULT %s %s" % (report.fault_code, report.fault_name))
        for frame in report.stack_frames:
            offset = frame.module_offset
            offset_text = "" if offset is None else format(int(offset), "x")
            symbol = frame.symbol or ""
            location = ""
            if frame.file:
                line = 0 if frame.line is None else int(frame.line)
                location = "%s:%s" % (frame.file, line)
            module = frame.module or ""
            print("FRAME\\t%s\\t%s\\t%s\\t%s" % (offset_text, module, symbol, location))
print("FCRASH_END")
"""

Symbolize = Callable[[str, int], str | None]


def crash_report_search_roots() -> list[Path]:
    """Directories that can contain a ``CrashReports`` folder for this process.

    ``Application::initCrashReporter`` writes ``crash-<time>-<pid>.fcrash`` under
    ``getUserAppDataDir() + "CrashReports"``. The FreeCAD and FreeCADCmd mains set
    ``AppDataSkipVendor``, so on Linux that data dir is ``$FREECAD_USER_DATA`` when
    set, else ``$FREECAD_USER_HOME``, else ``$XDG_DATA_HOME/FreeCAD`` (default
    ``~/.local/share/FreeCAD``) plus ``v<major>-<minor>`` when the tree is versioned.
    Searching the FreeCAD data root finds ``v27-1/CrashReports`` without hard-coding
    the version.
    """
    data = os.environ.get("FREECAD_USER_DATA")
    home = os.environ.get("FREECAD_USER_HOME")
    if data:
        roots = [Path(data)]
    elif home:
        roots = [Path(home)]
    else:
        xdg = os.environ.get("XDG_DATA_HOME")
        base = Path(xdg) if xdg else Path.home() / ".local" / "share"
        roots = [base / "FreeCAD"]
    unique: list[Path] = []
    seen: set[Path] = set()
    for root in roots:
        if root in seen:
            continue
        seen.add(root)
        unique.append(root)
    return unique


def _fcrash_files_under(roots: Sequence[Path]) -> set[Path]:
    found: set[Path] = set()
    for root in roots:
        if not root.is_dir():
            continue
        for path in root.rglob("*.fcrash"):
            if path.is_file():
                found.add(path.resolve())
    return found


def _string_at(table: bytes, offset: int) -> str | None:
    if offset == _FCRASH_NO_STRING:
        return None
    if offset < 0 or offset + 2 > len(table):
        raise ValueError(f"string offset {offset} is outside the string table")
    (length,) = struct.unpack_from("<H", table, offset)
    start = offset + 2
    end = start + length
    if length > 4096 or end > len(table):
        raise ValueError(f"string at {offset} does not fit in the string table")
    return table[start:end].decode("utf-8", "replace")


def parse_fcrash(path: Path) -> dict:
    """Parse one v1 ``.fcrash`` file into fault metadata and stack frames.

    Each frame keeps the module path stored in the file (a full path on Linux)
    and the module-relative offset. Symbolication is separate.
    """
    data = path.read_bytes()
    if len(data) < _FCRASH_HEADER.size + 4:
        raise ValueError(f"crash report is too small: {path}")
    if len(data) > (1 << 20):
        raise ValueError(f"crash report is larger than 1 MiB: {path}")
    header = _FCRASH_HEADER.unpack_from(data, 0)
    (
        magic,
        version,
        fault_address,
        _thread_id,
        _timestamp,
        process_id,
        code,
        frame_count,
        file_size,
        flags,
        frame_table_offset,
        string_table_offset,
        _build_id,
        _suffix,
        _minidump,
        _os_id,
        _arch,
        _major,
        _minor,
        _patch,
    ) = header
    if magic != _FCRASH_MAGIC:
        raise ValueError(f"unexpected fcrash magic in {path}")
    if version != 1:
        raise ValueError(f"unsupported fcrash version {version} in {path}")
    if file_size != len(data):
        raise ValueError(f"fcrash size mismatch in {path}")
    if frame_count > 128:
        raise ValueError(f"fcrash frame count {frame_count} is too large")
    frame_bytes = frame_count * _FCRASH_FRAME.size
    if frame_table_offset + frame_bytes > string_table_offset:
        raise ValueError(f"fcrash frame table does not fit in {path}")
    if string_table_offset + 4 > file_size:
        raise ValueError(f"fcrash string table does not fit in {path}")
    checksum = struct.unpack_from("<I", data, file_size - 4)[0]
    calculated = zlib.crc32(data[: file_size - 4]) & 0xFFFFFFFF
    string_table = data[string_table_offset : file_size - 4]
    frames: list[dict] = []
    for index in range(frame_count):
        raw_address, module_offset, module_string, _pad = _FCRASH_FRAME.unpack_from(
            data, frame_table_offset + index * _FCRASH_FRAME.size
        )
        module = _string_at(string_table, module_string) or ""
        frames.append(
            {
                "address": raw_address,
                "offset": module_offset,
                "module": module,
            }
        )
    return {
        "path": path,
        "code": code,
        "fault_address": fault_address,
        "pid": process_id,
        "partial": calculated != checksum or bool(flags & (1 << 1)),
        "frames": frames,
    }


def _freecad_cmd(freecad_exec: str) -> str | None:
    path = Path(freecad_exec)
    candidates: list[Path] = []
    if path.name.endswith("FreeCADCmd"):
        candidates.append(path)
    if path.name == "FreeCAD":
        candidates.append(path.with_name("FreeCADCmd"))
    for candidate in candidates:
        if candidate.is_file() and os.access(candidate, os.X_OK):
            return str(candidate)
    return shutil.which("FreeCADCmd")


def _symbols_from_freecad(freecad_exec: str, report_path: Path) -> dict[int, list[str]]:
    """Ask FreeCADCmd to parse and symbolicate a copy of ``report_path``.

    Startup scans ``$FREECAD_USER_DATA/CrashReports`` and moves the copy into
    ``archive/``. The original file is left in place. Empty when FreeCADCmd is
    missing or the report does not match this build (no symbolication).
    """
    cmd = _freecad_cmd(freecad_exec)
    if not cmd:
        return {}
    try:
        with tempfile.TemporaryDirectory(prefix="fc-crash-decode-") as tmp:
            data_dir = Path(tmp)
            dest_dir = data_dir / "CrashReports"
            dest_dir.mkdir()
            shutil.copy2(report_path, dest_dir / report_path.name)
            script_path = data_dir / "decode_crash.py"
            script_path.write_text(_CRASH_DECODE_PY, encoding="utf-8")
            env = os.environ.copy()
            env["FREECAD_USER_DATA"] = str(data_dir)
            env.setdefault("QT_QPA_PLATFORM", "offscreen")
            proc = subprocess.run(
                [cmd, "-c", f"exec(open({str(script_path)!r}).read())"],
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
                check=False,
                env=env,
                timeout=120,
            )
    except (OSError, subprocess.TimeoutExpired):
        return {}
    text = proc.stdout or ""
    begin = text.find("FCRASH_BEGIN")
    end = text.find("FCRASH_END")
    if begin < 0 or end < begin or "FCRASH_EMPTY" in text[begin:end]:
        return {}
    if "SYMBOLICATED 1" not in text[begin:end]:
        return {}
    symbols: dict[int, list[str]] = defaultdict(list)
    for line in text[begin:end].splitlines():
        if not line.startswith("FRAME\t"):
            continue
        parts = line.split("\t")
        if len(parts) < 5 or not parts[1]:
            continue
        try:
            offset = int(parts[1], 16)
        except ValueError:
            continue
        symbol = parts[3].strip()
        location = parts[4].strip()
        if not symbol and not location:
            continue
        rendered = symbol
        if location:
            rendered = f"{symbol} at {location}".strip()
        symbols[offset].append(rendered)
    return symbols


def _symbolize_native(module: str, offset: int) -> str | None:
    """Resolve ``module+offset`` with addr2line, then gdb, when the file exists."""
    if not module or not Path(module).is_file():
        return None
    address = hex(offset)
    addr2line = shutil.which("addr2line")
    if addr2line:
        proc = subprocess.run(
            [addr2line, "-f", "-C", "-i", "-p", "-e", module, address],
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            text=True,
            check=False,
            timeout=30,
        )
        rendered = []
        for line in (proc.stdout or "").splitlines():
            text = line.strip()
            if not text or text == "??" or text.startswith("?? ") or text.startswith("??:"):
                continue
            rendered.append(text)
        if rendered:
            return " / ".join(rendered)
    gdb = shutil.which("gdb")
    if not gdb:
        return None
    proc = subprocess.run(
        [gdb, "-batch", "-nx", "-ex", "set pagination off", "-ex", f"info line *{address}", module],
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        check=False,
        timeout=30,
    )
    for line in (proc.stdout or "").splitlines():
        stripped = line.strip()
        if stripped.startswith("Line ") or " is in " in stripped:
            return stripped
    return None


def format_crash_report(
    path: Path,
    *,
    freecad_exec: str | None = None,
    symbolize: Symbolize | None = None,
) -> str:
    """Return a readable backtrace for one ``.fcrash`` file.

    Frames always include module + offset. Symbols come from the injected
    ``symbolize`` callable, otherwise from FreeCAD's parser
    (``App.getCrashReports`` via FreeCADCmd) and then addr2line or gdb.
    """
    parsed = parse_fcrash(path)
    freecad_symbols: dict[int, list[str]] = {}
    if symbolize is None and freecad_exec:
        freecad_symbols = _symbols_from_freecad(freecad_exec, path)
    name = _SIGNAL_NAMES.get(parsed["code"], "signal")
    partial = " partial" if parsed["partial"] else ""
    count = len(parsed["frames"])
    noun = "frame" if count == 1 else "frames"
    lines = [
        (
            f"Crash report {parsed['path']}: {name} ({parsed['code']}) "
            f"pid={parsed['pid']}{partial}, {count} {noun}"
        )
    ]
    for index, frame in enumerate(parsed["frames"]):
        module = frame["module"] or "?"
        line = f"#{index} {module}+0x{frame['offset']:x}"
        symbol: str | None = None
        if symbolize is not None:
            symbol = symbolize(module, frame["offset"])
        else:
            queued = freecad_symbols.get(frame["offset"])
            if queued:
                symbol = queued.pop(0)
            if not symbol:
                symbol = _symbolize_native(module, frame["offset"])
        if symbol:
            line = f"{line} {symbol}"
        lines.append(line)
    return "\n".join(lines)


def _emit_crash_reports(
    roots: Sequence[Path],
    before: set[Path],
    *,
    freecad_exec: str,
    symbolize: Symbolize | None,
) -> None:
    new_files = sorted(_fcrash_files_under(roots) - before)
    if not new_files:
        _log("No crash report (.fcrash) found.", error=True)
        return
    for path in new_files:
        try:
            text = format_crash_report(path, freecad_exec=freecad_exec, symbolize=symbolize)
        except (OSError, ValueError, struct.error, subprocess.TimeoutExpired) as exc:
            text = f"Could not decode crash report {path}: {exc}"
        _log(text, error=True)


def _rerun_under_gdb(freecad_exec: str, unit: str, run: RunCommand) -> str:
    gdb = shutil.which("gdb")
    if not gdb:
        return ""
    _log(f"Re-running {unit} under gdb for a backtrace.", error=True)
    if run is run_and_capture:
        _, output = _gdb_capture(
            [
                gdb,
                "-batch",
                *_gdb_commands(),
                "-ex",
                "run",
                *_gdb_stacks(),
                "--args",
                freecad_exec,
                "-t",
                unit,
            ],
            _module_timeout(),
            interrupt=True,
        )
        return output
    _, gdb_out = run(
        [
            gdb,
            "-batch",
            "-return-child-result",
            "-ex",
            "set pagination off",
            "-ex",
            "run",
            "-ex",
            "thread apply all bt 30",
            "--args",
            freecad_exec,
            "-t",
            unit,
        ]
    )
    return gdb_out


_GUI_MODULE_PRIORITY: dict[str, int] = {
    "TestSketcherGui": 0,
    "TestAssemblyGui": 1,
    "TestDraftGui": 2,
    "TestArchGui": 3,
    "TestPartDesignGui": 4,
    "TestStepViewsGui": 5,
    "TestModelDiffGui": 6,
    "AssemblyTests.TestIsolateSelectionGui": 7,
    "TestCoinNodeSnapshots": 8,
    "TestImportGui": 9,
}


def _gui_jobs_default() -> int:
    raw = os.environ.get("FREECAD_GUI_TEST_JOBS", "1").strip()
    if not raw:
        return 1
    try:
        value = int(raw)
    except ValueError as exc:
        raise ValueError(f"FREECAD_GUI_TEST_JOBS must be a positive integer, got {raw!r}") from exc
    if value < 1:
        raise ValueError(f"FREECAD_GUI_TEST_JOBS must be >= 1, got {value}")
    return value


def _worker_env(sandbox: Path) -> tuple[dict[str, str], Path]:
    # Woodpecker runs as root and tests like TestModelDiffGui drop privileges
    # to nobody (uid 65534) inside $TMPDIR; keep the sandbox traversable and
    # tmp sticky world-writable like /tmp, and avoid forcing an unprivileged
    # child onto a root-only XDG_RUNTIME_DIR.
    sandbox.chmod(0o755)
    home = sandbox / "home"
    data = sandbox / "data"
    cfg = sandbox / "config"
    tmp = sandbox / "tmp"
    for d in (home, data, cfg, tmp):
        d.mkdir(parents=True, exist_ok=True)
    tmp.chmod(0o1777)
    home.chmod(0o755)
    data.chmod(0o755)
    cfg.chmod(0o755)
    env = os.environ.copy()
    env.pop("XDG_RUNTIME_DIR", None)
    env.update(
        HOME=str(home),
        TMPDIR=str(tmp),
        TEMP=str(tmp),
        TMP=str(tmp),
        XDG_CONFIG_HOME=str(cfg),
        XDG_DATA_HOME=str(data),
        FREECAD_USER_HOME=str(home),
        FREECAD_USER_DATA=str(data),
    )
    return env, data


def run_gui_modules(
    freecad_exec: str,
    *,
    freecad_cmd_exec: str | None = None,
    run: RunCommand = run_and_capture,
    expected_suites: Sequence[str] = EXPECTED_GUI_SUITES,
    crash_helper: bool = True,
    crash_reports_dir: Path | None = None,
    symbolize: Symbolize | None = None,
    jobs: int = 1,
) -> int:
    """Discover GUI suites and run them. Non-zero means the e2e gate failed."""
    if jobs < 1:
        _log(f"Invalid jobs count {jobs}; must be >= 1.", error=True)
        return 2
    resolved_gui = resolve_gui_executable(freecad_exec)
    if not resolved_gui:
        _log(f"Could not locate GUI executable {freecad_exec}.", error=True)
        return 2
    freecad_exec = resolved_gui
    required_suites = tuple(dict.fromkeys((*expected_suites, *NEWLY_REQUIRED_GUI_SUITES)))
    listing_rc, listing_out = run([freecad_exec, "-t"])
    if listing_rc != 0:
        _log(
            f"Warning: listing tests returned exit code {_format_rc(listing_rc)}.",
            error=True,
        )
        if run is not run_and_capture:
            _log(listing_out, error=True)
        disc_rc, _, disc_err = discover_gui_suites(
            listing_rc, listing_out, 0, "", expected_suites
        )
        _log(disc_err, error=True)
        return disc_rc

    console_exec = find_console_executable(freecad_exec)
    if freecad_cmd_exec and (
        not console_exec
        or resolve_gui_executable(freecad_cmd_exec) != console_exec
    ):
        _log("Requested console executable is not the GUI binary's companion.", error=True)
        return 2
    if not console_exec:
        _log(
            f"Could not locate companion FreeCADCmd executable for {freecad_exec}.",
            error=True,
        )
        return 2

    console_rc, console_out = run([console_exec, "-t"])
    if console_rc != 0:
        _log(
            f"Warning: listing console tests returned exit code {_format_rc(console_rc)}.",
            error=True,
        )
        if run is not run_and_capture:
            _log(console_out, error=True)

    disc_rc, gui_tests, disc_err = discover_gui_suites(
        listing_rc,
        listing_out,
        console_rc,
        console_out,
        required_suites,
    )
    if disc_rc != 0:
        _log(disc_err, error=True)
        return disc_rc

    _log("Found GUI test modules:")
    for t in gui_tests:
        _log(f"  {t}")

    report_roots = (
        [crash_reports_dir] if crash_reports_dir is not None else crash_report_search_roots()
    )
    if jobs == 1:
        last_rc = 0
        for mod in gui_tests:
            units = units_for_module(mod)
            if len(units) > 1:
                _log(
                    f"\nRunning registered suite {mod}, then {len(units) - 1} class units"
                )
            for unit in units:
                _log(f"\nRunning GUI tests for module: {unit}")
                before_reports = _fcrash_files_under(report_roots)
                cmd = _line_buffered([freecad_exec, "-t", unit])
                rc, out = run(_with_crash_helper(cmd) if crash_helper else cmd)
                if run is not run_and_capture:
                    _log(out)
                eval_rc, eval_err = evaluate_unit_result(rc, out, mandatory=unit in required_suites)
                if eval_rc != 0:
                    _log(f"Module {unit}: {eval_err}", error=True)
                    last_rc = eval_rc
                    if _died_from_signal(rc):
                        _log(
                            f"Stopping after {unit}: FreeCAD GUI child segfaulted.",
                            error=True,
                        )
                        _emit_crash_reports(
                            report_roots,
                            before_reports,
                            freecad_exec=freecad_exec,
                            symbolize=symbolize,
                        )
                        gdb_out = _rerun_under_gdb(freecad_exec, unit, run)
                        if gdb_out:
                            _log(gdb_out, error=True)
                        return 1
        return last_rc

    # Parallel execution: each unit runs in an isolated sandbox and, when using
    # the real subprocess runner on Linux with xvfb-run installed, on its own
    # dedicated Xvfb display. Captured output is flushed atomically per unit
    # under log_lock so check-log-errors.py preserves exact module attribution.
    # For modules split into aggregate + class units (TestSketcherGui), run the
    # aggregate unit first and then fan out its class units across the pool so
    # TestSketcherOffsetGui does not serialize behind the other 6 class units.
    log_lock = threading.Lock()
    xvfb = shutil.which("xvfb-run") if run is run_and_capture else None
    scheduled_mods = sorted(
        gui_tests,
        key=lambda mod: (_GUI_MODULE_PRIORITY.get(mod, 100), gui_tests.index(mod)),
    )
    _log(f"Running {len(scheduled_mods)} GUI module groups in parallel (jobs={jobs}).")

    def execute_unit(unit: str) -> int:
        sandbox = Path(tempfile.mkdtemp(prefix=f"fc-gui-{unit}-"))
        try:
            env, data_dir = _worker_env(sandbox)
            worker_report_roots = (
                [crash_reports_dir] if crash_reports_dir is not None else [data_dir]
            )
            with log_lock:
                _log(f"[parallel] starting {unit}")
            before_reports = _fcrash_files_under(worker_report_roots)
            cmd = _line_buffered([freecad_exec, "-t", unit])
            if crash_helper:
                cmd = _with_crash_helper(cmd)
            if run is run_and_capture:
                if xvfb:
                    worker_env = dict(env)
                    worker_env.pop("DISPLAY", None)
                    # xvfb-run forks, so the permission for gdb to attach must be
                    # given again to the command that it starts.
                    exec_cmd = [xvfb, "-a", "-s", "-screen 0 1024x768x24", *_allow_ptrace(cmd)]
                    rc, out = run_and_capture(exec_cmd, stream=False, env=worker_env)
                else:
                    rc, out = run_and_capture(cmd, stream=False, env=env)
            else:
                rc, out = run(cmd)
            eval_rc, eval_err = evaluate_unit_result(
                rc, out, mandatory=unit in required_suites
            )
            with log_lock:
                _log(f"\nRunning GUI tests for module: {unit}")
                if out:
                    sys.stdout.write(out)
                    if not out.endswith("\n"):
                        sys.stdout.write("\n")
                    sys.stdout.flush()
                if eval_rc != 0:
                    _log(f"Module {unit}: {eval_err}", error=True)
                    if _died_from_signal(rc):
                        _log(
                            f"Stopping {unit}: FreeCAD GUI child segfaulted.",
                            error=True,
                        )
                        _emit_crash_reports(
                            worker_report_roots,
                            before_reports,
                            freecad_exec=freecad_exec,
                            symbolize=symbolize,
                        )
                        gdb_out = _rerun_under_gdb(freecad_exec, unit, run)
                        if gdb_out:
                            _log(gdb_out, error=True)
                        return 1
            return eval_rc
        finally:
            shutil.rmtree(sandbox, ignore_errors=True)

    last_rc = 0
    with ThreadPoolExecutor(max_workers=jobs) as pool:
        pending = {}
        followups: dict[str, list[str]] = {}
        for mod in scheduled_mods:
            units = units_for_module(mod)
            if len(units) > 1:
                with log_lock:
                    _log(
                        f"\nRunning registered suite {mod}, then {len(units) - 1} class units"
                    )
                followups[units[0]] = list(units[1:])
            pending[pool.submit(execute_unit, units[0])] = units[0]

        while pending:
            done_iter = as_completed(list(pending))
            for future in done_iter:
                unit = pending.pop(future)
                rc = future.result()
                if rc != 0:
                    last_rc = rc
                if unit in followups:
                    # Schedule heaviest class unit (TestSketcherOffsetGui) first.
                    extras = sorted(
                        followups.pop(unit),
                        key=lambda name: (0 if "OffsetGui" in name else 1, name),
                    )
                    for extra in extras:
                        pending[pool.submit(execute_unit, extra)] = extra
                    break
    return last_rc


def main(argv: list[str]) -> int:
    """Entry point: run GUI test modules registered in the FreeCAD executable.

    Usage: run_gui_tests.py [--jobs N] [FREECAD_EXEC]

    Returns the last non-zero exit code from any GUI test module, or 0 on success.
    """
    _ensure_headless_gl()
    try:
        jobs = _gui_jobs_default()
    except ValueError as exc:
        _log(f"Aborting: {exc}", error=True)
        return 2

    args = list(argv[1:])
    exec_arg: str | None = None
    i = 0
    while i < len(args):
        tok = args[i]
        if tok in ("-j", "--jobs"):
            if i + 1 >= len(args):
                _log("Aborting: --jobs requires a positive integer", error=True)
                return 2
            try:
                jobs = int(args[i + 1])
            except ValueError:
                _log(f"Aborting: invalid --jobs value {args[i + 1]!r}", error=True)
                return 2
            if jobs < 1:
                _log(f"Aborting: --jobs must be >= 1 (got {jobs})", error=True)
                return 2
            i += 2
            continue
        if tok.startswith("--jobs="):
            raw = tok.split("=", 1)[1]
            try:
                jobs = int(raw)
            except ValueError:
                _log(f"Aborting: invalid --jobs value {raw!r}", error=True)
                return 2
            if jobs < 1:
                _log(f"Aborting: --jobs must be >= 1 (got {jobs})", error=True)
                return 2
            i += 1
            continue
        if exec_arg is None:
            exec_arg = tok
        i += 1

    freecad_exec = find_executable(exec_arg)

    _log(f"Using FreeCAD executable: {freecad_exec}")
    _log(
        "headless env "
        f"QT_QPA_PLATFORM={os.environ.get('QT_QPA_PLATFORM')} "
        f"LIBGL_ALWAYS_SOFTWARE={os.environ.get('LIBGL_ALWAYS_SOFTWARE')} "
        f"FREECAD_GUI_TEST_JOBS={jobs}"
    )

    ok, msg = validate_executable(freecad_exec)
    if msg:
        _log(msg, error=True)
    if not ok:
        _log(f"Aborting: invalid FreeCAD executable: {freecad_exec}", error=True)
        return 3

    return run_gui_modules(freecad_exec, jobs=jobs)


if __name__ == "__main__":
    sys.exit(main(sys.argv))

#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Linux Pixi build, GUI and MCP smoke test using a disposable user profile.

Run from any directory with Python 3 and Pixi installed. The public launcher
installs the locked project dependencies automatically. No system Qt or APT
changes are needed, including on a VM with a headless Qt platform.
"""

from __future__ import annotations

import argparse
import importlib.util
import json
import os
from pathlib import Path
import selectors
import signal
import subprocess
import sys
import tempfile
import time

REPO = Path(__file__).resolve().parents[2]
GUI_READY = b"FREECAD_LAUNCHER_SMOKE_READY"


def _wait_for_readiness(process, output, timeout: float) -> str:
    deadline = time.monotonic() + timeout
    built = None
    gui_ready = mcp_ready = False
    pending = b""
    with selectors.DefaultSelector() as selector:
        selector.register(process.stdout, selectors.EVENT_READ)
        while not (built and gui_ready and mcp_ready):
            remaining = deadline - time.monotonic()
            if remaining <= 0 or not selector.select(remaining):
                raise TimeoutError("build/start timed out waiting for the GUI and MCP")
            chunk = os.read(process.stdout.fileno(), 65536)
            if not chunk:
                raise RuntimeError("launcher output closed before the GUI and MCP were ready")
            output.write(chunk)
            output.flush()
            *lines, pending = (pending + chunk).split(b"\n")
            for line in lines:
                line = line.rstrip(b"\r")
                if line.startswith(b"Built executable: "):
                    built = os.fsdecode(line.removeprefix(b"Built executable: "))
                elif line == GUI_READY:
                    gui_ready = True
                elif line.startswith(b"MCP RPC server is ready on localhost:"):
                    mcp_ready = True
    return built


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--config", choices=("release", "debug"), default="release")
    parser.add_argument("--jobs", type=int, default=2)
    parser.add_argument("--skip-submodules", action="store_true")
    parser.add_argument("--timeout", type=float, default=7200, help="Build/start timeout in seconds")
    parser.add_argument("--log", type=Path, default=REPO / "build/launcher-smoke.log")
    args = parser.parse_args()
    if not sys.platform.startswith("linux"):
        parser.error("this smoke test requires Linux")
    if args.jobs < 1 or args.timeout <= 0:
        parser.error("--jobs and --timeout must be positive")

    spec = importlib.util.spec_from_file_location(
        "smoke_launcher", REPO / "tools/launcher/start_freecad_impl.py"
    )
    launcher = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(launcher)
    if launcher._port_is_occupied():
        raise SystemExit("MCP port 9875 is occupied; close that session before running the smoke test.")
    args.log = args.log.resolve()
    args.log.parent.mkdir(parents=True, exist_ok=True)
    print(f"Build/start log: {args.log}", flush=True)
    with tempfile.TemporaryDirectory(prefix="freecad-launcher-smoke-") as directory:
        profile = Path(directory)
        marker = profile / "runtime.json"
        quit_request = profile / "quit"
        macro = profile / "LauncherSmoke.FCMacro"
        ready_line = b"\n" + GUI_READY + b"\n"
        macro.write_text(
            "import json, os\n"
            "from pathlib import Path\n"
            "import FreeCAD as App, FreeCADGui as Gui, Part\n"
            "from PySide import QtCore\n"
            "shape = Part.makeBox(1, 2, 3)\n"
            "assert abs(shape.Volume - 6.0) < 1e-9\n"
            "assert Gui.getMainWindow() is not None\n"
            f"Path({str(marker)!r}).write_text(json.dumps({{'pid': os.getpid(), 'volume': shape.Volume, "
            "'executable': os.path.realpath('/proc/self/exe'), "
            "'qt_plugin_env': os.environ.get('QT_PLUGIN_PATH'), "
            "'qt_plugins': QtCore.QLibraryInfo.path(QtCore.QLibraryInfo.LibraryPath.PluginsPath)}))\n"
            f"def smoke_maybe_quit(_path=Path({str(quit_request)!r}), _window=Gui.getMainWindow()):\n"
            "    if _path.exists():\n"
            "        _window.close()\n"
            "smoke_timer = QtCore.QTimer(Gui.getMainWindow())\n"
            "smoke_timer.timeout.connect(smoke_maybe_quit)\n"
            "smoke_timer.start(200)\n"
            f"QtCore.QTimer.singleShot(0, lambda: os.write(1, {ready_line!r}))\n"
            "QtCore.QTimer.singleShot(120000, Gui.getMainWindow().close)\n",
            encoding="utf-8",
        )
        compile(macro.read_text(encoding="utf-8"), str(macro), "exec")
        environment = os.environ.copy()
        # Isolate application preferences while retaining the compiler cache.
        cache_home = Path(os.environ.get("XDG_CACHE_HOME", str(Path.home() / ".cache")))
        environment.setdefault("CCACHE_DIR", str(cache_home / "ccache"))
        # Match the launcher's XDG data lookup and FreeCAD's profile lookup.
        for variable, relative in (
            ("XDG_CONFIG_HOME", "config"), ("XDG_DATA_HOME", "data"),
            ("XDG_CACHE_HOME", "cache"), ("FREECAD_USER_HOME", "data/FreeCAD"),
            ("FREECAD_USER_DATA", "data/FreeCAD"),
        ):
            path = profile / relative
            path.mkdir(parents=True, exist_ok=True)
            environment[variable] = str(path)
        environment.update({"PYTHONUNBUFFERED": "1", "QT_QPA_PLATFORM": "offscreen",
                            "LIBGL_ALWAYS_SOFTWARE": "1", "GALLIUM_DRIVER": "llvmpipe"})
        command = [
            sys.executable, str(REPO / "start_freecad.py"), "--build", "--build-config", args.config,
            "--build-jobs", str(args.jobs), "--wait", "--mcp-timeout", "90",
        ]
        if args.skip_submodules:
            command.append("--build-skip-submodules")
        command.append(str(macro))
        process = None
        try:
            with args.log.open("wb") as output:
                process = subprocess.Popen(command, cwd=REPO, env=environment, stdout=subprocess.PIPE,
                                           stderr=subprocess.STDOUT, start_new_session=True)
                built = _wait_for_readiness(process, output, args.timeout)
                runtime = json.loads(marker.read_text(encoding="utf-8"))
                if Path(runtime["executable"]).resolve() != Path(built).resolve():
                    raise RuntimeError("GUI executable does not match the reported build result")
                expected_plugins = launcher._qt_plugin_env(REPO / ".pixi/envs/default").get("QT_PLUGIN_PATH")
                if not expected_plugins or any(
                    Path(runtime[key]).resolve() != Path(expected_plugins).resolve()
                    for key in ("qt_plugins", "qt_plugin_env")
                ):
                    raise RuntimeError("GUI Qt plugin paths do not match the project environment")
                client = launcher.JsonRpcClient("127.0.0.1")
                if not client.call("ping") or launcher._mcp_rpc_process_id(client) != runtime["pid"]:
                    raise RuntimeError("MCP did not respond from the GUI process started by this test")
                quit_request.touch()
                tail, _ = process.communicate(timeout=45)
                output.write(tail)
                if process.returncode != 0:
                    raise RuntimeError(f"FreeCAD did not shut down cleanly: {process.returncode}")
            report = {"config": args.config, "status": "passed", "runtime": runtime, "log": str(args.log)}
            args.log.with_suffix(".json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
            print(json.dumps(report, indent=2))
            return 0
        except (
            OSError, RuntimeError, TimeoutError, ValueError, KeyError, TypeError,
            StopIteration, subprocess.TimeoutExpired,
        ) as error:
            print(f"Smoke test failed: {error}", file=sys.stderr)
            print(args.log.read_text(encoding="utf-8", errors="replace")[-8000:], file=sys.stderr)
            return 1
        finally:
            quit_request.touch()
            if process is not None and process.poll() is None:
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    os.killpg(process.pid, signal.SIGTERM)
                    try:
                        process.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        os.killpg(process.pid, signal.SIGKILL)
                        process.wait()


if __name__ == "__main__":
    raise SystemExit(main())

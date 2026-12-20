#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later

"""
Start FreeCAD and bring up the MCP RPC server (FreeCADMCP addon).

Dev builds on Windows need Qt and other DLLs from the pixi/conda environment.
This script adds those directories to PATH before launching FreeCAD.

Examples:

  python start_freecad.py
  python start_freecad.py --build
  python start_freecad.py --codex
  python start_freecad.py model.FCStd
  python start_freecad.py --freecad FreeCAD/build/release/bin/FreeCAD.exe
  python start_freecad.py --no-wait-for-mcp
"""

from __future__ import annotations

import argparse
import contextlib
import copy
import importlib.util
import json
import math
import os
import platform
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
import xml.etree.ElementTree as ET
from pathlib import Path


MCP_RPC_PORT = 9875
MCP_SETTINGS_FILENAME = "freecad_mcp_settings.json"
MCP_ADDON_DIRNAME = "FreeCADMCP"
PIXI_EXTERNAL_MODS = ("freecad.robotcad",)
WSLG_RUNTIME_DIR = Path("/mnt/wslg/runtime-dir")
DEFAULT_CURSOR_SIZE = "24"
LOCAL_LAUNCHER_SETTINGS = ".freecad-launcher.json"


def _is_freecad_repo(path: Path) -> bool:
    return (path / "src" / "Main").is_dir()


def _repo_root() -> Path:
    for env_var in ("FREECAD_REPO", "FREECAD_ROOT"):
        value = os.environ.get(env_var, "").strip()
        if value:
            return Path(value)

    # This module lives at <repo>/tools/launcher/, so the repository is an
    # ancestor rather than the script's own directory. Walk up and take the
    # first ancestor that actually looks like the FreeCAD source tree.
    script_dir = Path(__file__).resolve().parent
    for candidate in (script_dir, *script_dir.parents):
        if _is_freecad_repo(candidate):
            return candidate

    # Kept for the historical layout, where the launcher sat beside a FreeCAD
    # checkout rather than inside one.
    nested = script_dir / "FreeCAD"
    if _is_freecad_repo(nested):
        return nested

    return script_dir


def _pixi_env_dir() -> Path | None:
    # Prefer this checkout's environment to an unrelated activated Conda env.
    pixi = _repo_root() / ".pixi" / "envs" / "default"
    if pixi.is_dir():
        return pixi

    for env_var in ("PIXI_ENV", "CONDA_PREFIX"):
        value = os.environ.get(env_var, "").strip()
        if value:
            return Path(value)

    return None


def _pixi_exe() -> str | None:
    executable = shutil.which("pixi") or shutil.which("pixi.exe")
    if executable:
        return executable
    home = Path(os.environ.get("PIXI_HOME") or Path.home() / ".pixi")
    candidate = home / "bin" / ("pixi.exe" if sys.platform == "win32" else "pixi")
    return str(candidate) if candidate.is_file() and os.access(candidate, os.X_OK) else None


def _is_native_build(freecad_exe: Path) -> bool:
    # Native builds explicitly opted out of Pixi. Respect their cache when
    # launching them too, so Pixi's Qt plugins cannot contaminate system Qt.
    root = _repo_root().resolve()
    for parent in freecad_exe.resolve().parents:
        if parent == root or root not in parent.parents:
            break
        cache = parent / "CMakeCache.txt"
        if cache.is_file():
            lines = cache.read_text(encoding="utf-8", errors="replace").splitlines()
            conda = next(
                (line.split("=", 1)[1] for line in lines
                 if line.startswith("BUILD_WITH_CONDA:") and "=" in line),
                "OFF",
            )
            return conda.upper() not in ("ON", "TRUE", "1", "YES")
    return False


def _pixi_env_for_freecad(freecad_exe: Path) -> Path | None:
    if _is_native_build(freecad_exe):
        return None
    environment = _pixi_env_dir()
    if _is_relative_to(freecad_exe, _repo_root()) or (
        environment is not None and _is_relative_to(freecad_exe, environment)
    ):
        return environment
    return None


def _is_relative_to(path: Path, parent: Path) -> bool:
    try:
        path.resolve().relative_to(parent.resolve())
        return True
    except ValueError:
        return False


def _path_for_pixi_run(path: Path, cwd: Path) -> str:
    try:
        return path.resolve().relative_to(cwd.resolve()).as_posix()
    except ValueError:
        return path.resolve().as_posix()


def _freecad_mcp_dir() -> Path:
    return _repo_root() / "tools" / "mcp" / "freecad-mcp"


def _build_resource_mod_dir(freecad_exe: Path) -> Path | None:
    if freecad_exe.parent.name.lower() != "bin":
        return None

    candidate = freecad_exe.parent.parent / "data" / "Mod"
    if candidate.is_dir():
        return candidate

    return None


def _link_or_copy_dir(source: Path, target: Path) -> None:
    if target.exists():
        return
    if _is_reparse_point(target):
        _remove_link(target)

    target.parent.mkdir(parents=True, exist_ok=True)

    try:
        os.symlink(source, target, target_is_directory=True)
        print(f"Linked FreeCAD workbench resources: {target} -> {source}")
        return
    except OSError:
        pass

    if os.name == "nt":
        result = subprocess.run(
            ["cmd", "/c", "mklink", "/J", str(target), str(source)],
            capture_output=True,
            text=True,
        )
        if result.returncode == 0:
            print(f"Linked FreeCAD workbench resources: {target} -> {source}")
            return

    shutil.copytree(source, target)
    print(f"Copied FreeCAD workbench resources to: {target}")


def _ensure_pixi_external_mods(freecad_exe: Path) -> None:
    target_mod_dir = _build_resource_mod_dir(freecad_exe)
    pixi_env = _pixi_env_for_freecad(freecad_exe)
    if target_mod_dir is None or pixi_env is None:
        return

    source_mod_dir = pixi_env / "Library" / "data" / "Mod"
    if not source_mod_dir.is_dir():
        return

    for mod_name in PIXI_EXTERNAL_MODS:
        source = source_mod_dir / mod_name
        target = target_mod_dir / mod_name
        if source.is_dir() and not target.exists():
            _link_or_copy_dir(source, target)


def _default_freecad() -> str | None:
    for env_var in ("FREECAD", "FC_FREECAD", "FREECAD_EXE"):
        value = os.environ.get(env_var, "").strip()
        if value:
            return value

    root = _repo_root()
    build_dir = root / "build"
    candidates = [
        build_dir / "release" / "bin" / "FreeCAD.exe",
        build_dir / "release" / "bin" / "FreeCAD",
        build_dir / "debug" / "bin" / "FreeCAD.exe",
        build_dir / "debug" / "bin" / "FreeCAD",
        build_dir / "bin" / "FreeCAD.exe",
        build_dir / "bin" / "FreeCAD",
        *sorted(build_dir.glob("*/bin/FreeCAD.exe")),
        *sorted(build_dir.glob("*/bin/FreeCAD")),
    ]

    pixi = _pixi_env_dir()
    if pixi is not None:
        candidates.append(pixi / "Library" / "bin" / "FreeCAD.exe")
        candidates.append(pixi / "Library" / "bin" / "FreeCAD")

    candidate = _newest_existing_file(candidates)
    if candidate is not None:
        return str(candidate)

    return shutil.which("FreeCAD") or shutil.which("FreeCAD.exe")


def _newest_existing_file(candidates: list[Path]) -> Path | None:
    existing: list[Path] = []
    seen: set[str] = set()

    for candidate in candidates:
        if sys.platform == "win32" and candidate.suffix.lower() != ".exe":
            continue
        if not candidate.is_file():
            continue
        try:
            key = str(candidate.resolve()).lower()
        except OSError:
            key = str(candidate.absolute()).lower()
        if key in seen:
            continue
        seen.add(key)
        existing.append(candidate)

    if not existing:
        return None

    def sort_key(path: Path) -> tuple[int, int, str]:
        try:
            mtime = path.stat().st_mtime_ns
        except OSError:
            mtime = 0
        exe_preference = 1 if path.suffix.lower() == ".exe" else 0
        return (mtime, exe_preference, str(path).lower())

    return max(existing, key=sort_key)


def _freecad_user_data_base() -> Path:
    if sys.platform == "win32":
        appdata = os.environ.get("APPDATA", "").strip()
        if appdata:
            return Path(appdata) / "FreeCAD"
        return Path.home() / "AppData" / "Roaming" / "FreeCAD"

    xdg_data = os.environ.get("XDG_DATA_HOME", "").strip()
    if xdg_data:
        return Path(xdg_data) / "FreeCAD"

    return Path.home() / ".local" / "share" / "FreeCAD"


def _freecad_user_data_dirs() -> list[Path]:
    base = _freecad_user_data_base()
    dirs = [base]
    if base.is_dir():
        for child in sorted(base.glob("v*")):
            if child.is_dir():
                dirs.append(child)
    return dirs


def _runtime_path_entries(freecad_exe: Path) -> list[str]:
    entries: list[str] = []
    seen: set[str] = set()

    def add(path: Path) -> None:
        if not path.is_dir():
            return
        key = str(path.resolve()).lower()
        if key in seen:
            return
        seen.add(key)
        entries.append(str(path))

    add(freecad_exe.parent)

    if freecad_exe.parent.name.lower() == "bin":
        mod_dir = freecad_exe.parent.parent / "Mod"
        if mod_dir.is_dir():
            for child in sorted(mod_dir.iterdir()):
                if child.is_dir() and any(child.glob("*.pyd")):
                    add(child)

    pixi = _pixi_env_for_freecad(freecad_exe)
    if pixi is not None:
        add(pixi)
        add(pixi / "Library" / "bin")
        add(pixi / "Library" / "lib")
        add(pixi / "Library" / "lib" / "qt6" / "bin")
        add(pixi / "Library" / "lib" / "qt6" / "plugins")

    for part in os.environ.get("PATH", "").split(os.pathsep):
        part = part.strip()
        if part:
            add(Path(part))

    return entries


def _launch_env(freecad_exe: Path) -> dict[str, str]:
    env = os.environ.copy()
    env["PATH"] = os.pathsep.join(_runtime_path_entries(freecad_exe))
    mcp_root = str(_freecad_mcp_dir())
    existing_pythonpath = env.get("PYTHONPATH", "")
    pythonpath_parts = [mcp_root]
    if existing_pythonpath:
        pythonpath_parts.extend(
            part
            for part in existing_pythonpath.split(os.pathsep)
            if part and part != mcp_root
        )
    env["PYTHONPATH"] = os.pathsep.join(pythonpath_parts)

    pixi = _pixi_env_for_freecad(freecad_exe)
    if pixi is not None:
        env["CONDA_PREFIX"] = str(pixi)
        env.update(_qt_plugin_env(pixi))

    env.update(_wslg_display_env(env))
    env.update(_wslg_graphics_env(env))
    return env


def _qt_plugin_env(pixi_env: Path) -> dict[str, str]:
    prefix = pixi_env / "Library" if sys.platform == "win32" else pixi_env
    # Conda Qt installations use these layouts. Do not query a system qmake
    # or inject a path that does not exist in the selected environment.
    for plugin_root in (prefix / "lib" / "qt6" / "plugins", prefix / "plugins"):
        if plugin_root.is_dir():
            result = {"QT_PLUGIN_PATH": str(plugin_root)}
            if (plugin_root / "platforms").is_dir():
                result["QT_QPA_PLATFORM_PLUGIN_PATH"] = str(plugin_root / "platforms")
            return result
    return {}


def _wslg_display_env(
    env: dict[str, str],
    wslg_runtime_dir: Path = WSLG_RUNTIME_DIR,
) -> dict[str, str]:
    """Display settings that make Qt behave under WSLg.

    FreeCAD runs on X11 (xcb) by default. Without XCURSOR_SIZE, libxcb-cursor
    sizes the cursor as 1/48 of the whole multi-monitor X screen, which makes
    it far too large, so a standard size is set.

    Native Wayland stays available with QT_QPA_PLATFORM=wayland. With systemd
    enabled, WSL mounts a fresh tmpfs over $XDG_RUNTIME_DIR, which hides the
    wayland-0 socket WSLg publishes there, so WAYLAND_DISPLAY is pointed at the
    socket WSLg still exposes under /mnt/wslg. Values the user already set are
    left alone.
    """
    if not sys.platform.startswith("linux") or not wslg_runtime_dir.is_dir():
        return {}

    updates: dict[str, str] = {}

    if env.get("DISPLAY", "").strip() and not env.get("QT_QPA_PLATFORM", "").strip():
        updates["QT_QPA_PLATFORM"] = "xcb"

    wayland_display = env.get("WAYLAND_DISPLAY", "").strip()
    if wayland_display and not os.path.isabs(wayland_display):
        runtime_dir = env.get("XDG_RUNTIME_DIR", "").strip()
        if not (runtime_dir and (Path(runtime_dir) / wayland_display).exists()):
            wslg_socket = wslg_runtime_dir / wayland_display
            if wslg_socket.exists():
                updates["WAYLAND_DISPLAY"] = str(wslg_socket)

    if not env.get("XCURSOR_SIZE", "").strip():
        updates["XCURSOR_SIZE"] = DEFAULT_CURSOR_SIZE

    return updates


def _wslg_graphics_env(
    env: dict[str, str],
    settings_path: Path | None = None,
    wslg_runtime_dir: Path = WSLG_RUNTIME_DIR,
) -> dict[str, str]:
    """Apply an optional, repository-local WSLg Mesa policy to the child only.

    Mesa's software winsys can choose llvmpipe before trying D3D12. Explicit
    D3D12 selection belongs in this shared launch environment, not FreeCAD's
    Qt software-OpenGL preference. Hardware names belong in the ignored local
    settings file, and explicit caller driver selections take precedence.
    """
    if not sys.platform.startswith("linux") or not wslg_runtime_dir.is_dir():
        return {}

    path = (
        settings_path
        if settings_path is not None
        else _repo_root() / LOCAL_LAUNCHER_SETTINGS
    )
    if not path.exists():
        return {}

    def invalid(reason: str) -> None:
        raise SystemExit(f"ERROR: invalid WSLg graphics settings in {path}: {reason}")

    try:
        settings = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, UnicodeError, json.JSONDecodeError) as exc:
        invalid(str(exc))
    if not isinstance(settings, dict):
        invalid("the top level must be a JSON object")
    graphics = settings.get("wslg", {})
    if not isinstance(graphics, dict):
        invalid("wslg must be a JSON object")
    unknown = graphics.keys() - {"renderer", "adapter"}
    if unknown:
        invalid(f"unknown wslg setting: {', '.join(sorted(unknown))}")
    renderer = graphics.get("renderer", "auto")
    if renderer not in ("auto", "d3d12", "software"):
        invalid("wslg.renderer must be auto, d3d12, or software")
    adapter = graphics.get("adapter")
    if "adapter" in graphics and (not isinstance(adapter, str) or not adapter.strip()):
        invalid("wslg.adapter must be a nonempty adapter-name string")

    if renderer == "auto":
        return {}
    if "GALLIUM_DRIVER" in env or "MESA_LOADER_DRIVER_OVERRIDE" in env:
        return {}

    # LIBGL_ALWAYS_SOFTWARE alone does not override an explicitly selected
    # D3D12 driver in this Mesa software-winsys path. Select llvmpipe instead.
    software_requested = env.get("LIBGL_ALWAYS_SOFTWARE", "").strip().lower() in {
        "1", "true", "yes", "on",
    }
    if renderer == "software" or software_requested:
        return {"GALLIUM_DRIVER": "llvmpipe"}

    updates = {"GALLIUM_DRIVER": "d3d12"}
    if adapter is not None and "MESA_D3D12_DEFAULT_ADAPTER_NAME" not in env:
        updates["MESA_D3D12_DEFAULT_ADAPTER_NAME"] = adapter.strip()
    return updates


def _appearance_parameters(root: ET.Element) -> dict[tuple[str, ...], ET.Element]:
    """Select appearance values without copying documents, layout, or MCP settings."""
    result: dict[tuple[str, ...], ET.Element] = {}

    def visit(group: ET.Element, path: tuple[str, ...] = ()) -> None:
        if group.tag == "FCParamGroup":
            path = (*path, group.get("Name", ""))
        for child in group:
            if child.tag == "FCParamGroup":
                visit(child, path)
                continue
            if path[:3] != ("Root", "BaseApp", "Preferences"):
                continue
            name = child.get("Name", "")
            section = path[3:]
            if (
                section[:1] in (("Themes",), ("StyleParameters",))
                or (section[:1] == ("Editor",) and child.tag == "FCUInt")
                or "color" in name.lower()
                or "font" in name.lower()
                or (section == ("MainWindow",) and name in {
                    "Theme", "StyleSheet", "OverlayActiveStyleSheet", "QtStyle", "IconSize",
                })
                or (section == ("View",) and name in {
                    "Gradient", "RadialGradient", "Simple", "UseBackgroundColorMid",
                })
            ):
                result[(*path, name)] = child

    visit(root)
    return result


def _sync_appearance_config(source: Path, destination: Path) -> bool:
    """Refresh only visual preferences in a stopped isolated profile, atomically."""
    if not source.is_file() or source.resolve() == destination.resolve():
        return False
    try:
        source_root = ET.parse(source).getroot()
        target_root = (
            ET.parse(destination).getroot() if destination.is_file()
            else ET.Element("FCParameters")
        )
    except (ET.ParseError, OSError) as exc:
        raise SystemExit(f"Cannot read FreeCAD appearance preferences: {exc}") from exc
    if source_root.tag != "FCParameters" or target_root.tag != "FCParameters":
        raise SystemExit("Appearance settings must be FreeCAD parameter files.")
    source_values = _appearance_parameters(source_root)
    target_values = _appearance_parameters(target_root)
    if source_values.keys() == target_values.keys() and all(
        source_values[key].tag == target_values[key].tag
        and source_values[key].attrib == target_values[key].attrib
        and (source_values[key].text or "") == (target_values[key].text or "")
        for key in source_values
    ):
        return False

    for key in source_values.keys() | target_values.keys():
        group = target_root
        for name in key[:-1]:
            child_group = next((
                child for child in group
                if child.tag == "FCParamGroup" and child.get("Name") == name
            ), None)
            if child_group is None:
                child_group = ET.SubElement(group, "FCParamGroup", Name=name)
            group = child_group
        for child in list(group):
            if child.tag != "FCParamGroup" and child.get("Name") == key[-1]:
                group.remove(child)
        if key in source_values:
            group.append(copy.deepcopy(source_values[key]))

    destination.parent.mkdir(parents=True, exist_ok=True)
    temporary = None
    try:
        with tempfile.NamedTemporaryFile(dir=destination.parent, prefix=".appearance-", delete=False) as handle:
            temporary = Path(handle.name)
            ET.indent(target_root)
            ET.ElementTree(target_root).write(handle, encoding="utf-8", xml_declaration=True)
            handle.flush()
            os.fsync(handle.fileno())
        if destination.exists():
            os.chmod(temporary, destination.stat().st_mode & 0o777)
        os.replace(temporary, destination)
    finally:
        if temporary is not None:
            temporary.unlink(missing_ok=True)
    return True


def _sync_appearance_preferences(freecad: Path, profile: Path) -> None:
    # --get-config exits during argument processing, before any GUI is started.
    # Query the executable's own path resolution, including versioned profiles.
    command = freecad.with_name("FreeCADCmd.exe" if freecad.suffix.lower() == ".exe" else "FreeCADCmd")
    if not command.is_file():
        command = freecad
    result = subprocess.run(
        [str(command), "--get-config", "UserConfigPath"],
        env=_launch_env(freecad), capture_output=True, text=True, timeout=15,
    )
    config_path = result.stdout.strip()
    if result.returncode or not config_path:
        raise SystemExit("Cannot resolve the normal FreeCAD profile for appearance settings.")
    source = Path(config_path) / "user.cfg"
    if _sync_appearance_config(source, profile / "user.cfg"):
        print(f"Using the normal FreeCAD appearance from: {source}", flush=True)


def _pixi_for_freecad(freecad_exe: Path) -> str | None:
    pixi = _pixi_exe()
    if pixi is None:
        return None

    root = _repo_root()
    if not (root / "pixi.toml").is_file():
        return None

    if _is_native_build(freecad_exe):
        return None

    if _is_relative_to(freecad_exe, root / "build"):
        return pixi

    pixi_env = _pixi_env_dir()
    if pixi_env is not None and _is_relative_to(freecad_exe, pixi_env):
        return pixi

    return None


def _launch_details(
    freecad_exe: Path,
    freecad_args: list[str],
) -> tuple[list[str], str, dict[str, str]]:
    freecad_exe = freecad_exe.expanduser().resolve()
    pixi = _pixi_for_freecad(freecad_exe)
    if pixi is not None:
        cwd = _repo_root()
        env = _launch_env(freecad_exe)
        return (
            [pixi, "run", "--locked", "--", _path_for_pixi_run(freecad_exe, cwd), *freecad_args],
            str(cwd),
            env,
        )

    return (
        [str(freecad_exe), *freecad_args],
        str(freecad_exe.parent),
        _launch_env(freecad_exe),
    )


def _is_reparse_point(path: Path) -> bool:
    """True if path is a symlink or (on Windows) a directory junction."""
    try:
        st = path.lstat()
    except OSError:
        return False
    if os.name == "nt":
        FILE_ATTRIBUTE_REPARSE_POINT = 0x400
        return bool(getattr(st, "st_file_attributes", 0) & FILE_ATTRIBUTE_REPARSE_POINT)
    import stat as _stat

    return _stat.S_ISLNK(st.st_mode)


def _link_points_to(path: Path, source: Path) -> bool:
    try:
        return path.resolve() == source.resolve()
    except OSError:
        return False


def _remove_link(path: Path) -> None:
    """Remove a symlink or Windows directory junction without its target."""
    if os.name == "nt":
        os.rmdir(path)
    else:
        path.unlink()


def _remove_install(path: Path) -> None:
    """Remove an existing install without following a link into its target."""
    if _is_reparse_point(path):
        # Drop the link itself only; never recurse into the source contents.
        _remove_link(path)
    elif path.is_dir():
        shutil.rmtree(path)
    elif path.exists():
        path.unlink()


def _install_mcp_addon_to(mod_dir: Path, source: Path) -> None:
    # Keep an existing link that already points at the current source. Anything
    # else (stale plain copy, or a link to the wrong place) is replaced so the
    # addon FreeCAD loads always matches the repo source.
    if _is_reparse_point(mod_dir) and _link_points_to(mod_dir, source):
        return

    _remove_install(mod_dir)
    mod_dir.parent.mkdir(parents=True, exist_ok=True)

    try:
        os.symlink(source, mod_dir, target_is_directory=True)
        print(f"Linked MCP addon: {mod_dir} -> {source}")
        return
    except OSError:
        pass

    if os.name == "nt":
        result = subprocess.run(
            ["cmd", "/c", "mklink", "/J", str(mod_dir), str(source)],
            capture_output=True,
            text=True,
        )
        if result.returncode == 0:
            print(f"Linked MCP addon (junction): {mod_dir} -> {source}")
            return

    shutil.copytree(source, mod_dir)
    print(f"Copied MCP addon to: {mod_dir}")


def _ensure_mcp_addon_installed() -> None:
    source = _freecad_mcp_dir() / "addon" / MCP_ADDON_DIRNAME
    if not source.is_dir():
        print(f"WARNING: MCP addon source not found: {source}", file=sys.stderr)
        return

    for data_dir in _freecad_user_data_dirs():
        _install_mcp_addon_to(data_dir / "Mod" / MCP_ADDON_DIRNAME, source)


def _ensure_mcp_auto_start() -> None:
    defaults = {
        "remote_enabled": False,
        "allowed_ips": "127.0.0.1",
        "auto_start_rpc": True,
    }

    for data_dir in _freecad_user_data_dirs():
        settings_path = data_dir / MCP_SETTINGS_FILENAME
        settings_path.parent.mkdir(parents=True, exist_ok=True)

        settings = dict(defaults)
        if settings_path.is_file():
            try:
                loaded = json.loads(settings_path.read_text(encoding="utf-8"))
                if isinstance(loaded, dict):
                    settings.update(loaded)
            except (OSError, json.JSONDecodeError) as exc:
                print(f"WARNING: could not read {settings_path}: {exc}", file=sys.stderr)

        settings["auto_start_rpc"] = True
        settings_path.write_text(json.dumps(settings, indent=2) + "\n", encoding="utf-8")


class JsonRpcError(Exception):
    """A JSON-RPC 2.0 error object returned by the server, preserved intact."""

    def __init__(self, code: object, message: object, data: object = None) -> None:
        super().__init__(f"JSON-RPC error {code}: {message}")
        self.code = code
        self.message = message
        self.data = data


class JsonRpcTransportError(Exception):
    """Transport, protocol, or response-shape failure. Never a server error."""


class JsonRpcClient:
    """Strict JSON-RPC 2.0 client for the MCP listener.

    The listener retired XML-RPC: it answers 410 Gone on /RPC2 with
    `Link: </jsonrpc>; rel="successor-version"`. There is deliberately no
    XML-RPC fallback here -- falling back would silently reintroduce a
    transport the server rejects.

    Every response is validated: HTTP status, JSON object shape, protocol
    version, request-ID match, and exactly one of result/error.
    """

    JSON_RPC_PATH = "/jsonrpc"

    def __init__(self, host: str = "localhost", port: int = MCP_RPC_PORT) -> None:
        self.host = host
        self.port = port
        self.url = f"http://{host}:{port}{self.JSON_RPC_PATH}"
        self._next_id = 0

    def call(self, method: str, params: object = None, timeout: float = 30.0) -> object:
        self._next_id += 1
        request_id = self._next_id
        payload = json.dumps({
            "jsonrpc": "2.0",
            "id": request_id,
            "method": method,
            "params": {} if params is None else params,
        }).encode("utf-8")
        request = urllib.request.Request(
            self.url, data=payload, headers={"Content-Type": "application/json"}
        )

        try:
            with urllib.request.urlopen(request, timeout=timeout) as response:
                status = getattr(response, "status", response.getcode())
                body = response.read()
        except urllib.error.HTTPError as exc:  # includes the retired 410
            detail = ""
            try:
                detail = exc.read().decode("utf-8", "replace")[:200]
            except Exception:  # noqa: BLE001
                pass
            raise JsonRpcTransportError(
                f"HTTP {exc.code} from {self.url}: {detail}"
            ) from exc
        except urllib.error.URLError as exc:
            raise JsonRpcTransportError(f"cannot reach {self.url}: {exc.reason}") from exc
        except OSError as exc:
            raise JsonRpcTransportError(f"cannot reach {self.url}: {exc}") from exc

        if status != 200:
            raise JsonRpcTransportError(f"HTTP {status} from {self.url}")

        try:
            decoded = json.loads(body.decode("utf-8"))
        except (UnicodeDecodeError, json.JSONDecodeError) as exc:
            raise JsonRpcTransportError(f"malformed JSON from {self.url}: {exc}") from exc

        if not isinstance(decoded, dict):
            raise JsonRpcTransportError(f"response is not a JSON object: {type(decoded).__name__}")
        if decoded.get("jsonrpc") != "2.0":
            raise JsonRpcTransportError(f"unexpected jsonrpc version: {decoded.get('jsonrpc')!r}")
        if decoded.get("id") != request_id:
            raise JsonRpcTransportError(
                f"response id {decoded.get('id')!r} does not match request id {request_id!r}"
            )

        has_result = "result" in decoded
        has_error = "error" in decoded
        if has_result == has_error:
            raise JsonRpcTransportError(
                "response must carry exactly one of 'result' or 'error'"
            )
        if has_error:
            error = decoded["error"]
            if not isinstance(error, dict):
                raise JsonRpcTransportError(f"error member is not an object: {error!r}")
            raise JsonRpcError(error.get("code"), error.get("message"), error.get("data"))
        return decoded["result"]


def _ping_mcp_rpc(host: str = "localhost", port: int = MCP_RPC_PORT) -> bool:
    try:
        return bool(JsonRpcClient(host, port).call("ping", timeout=5.0))
    except (JsonRpcError, JsonRpcTransportError):
        return False


def _mcp_rpc_proxy(host: str = "localhost", port: int = MCP_RPC_PORT):
    client = JsonRpcClient(host, port)
    try:
        if client.call("ping", timeout=5.0):
            return client
    except (JsonRpcError, JsonRpcTransportError):
        return None
    return None


def _mcp_rpc_process_id(proxy) -> int | None:
    """PID of a session this launcher started.

    This runs code in the target process, so it must never be used to identify
    a session we do not own. Callers must have established ownership first.
    """
    if proxy is None:
        return None
    try:
        result = proxy.call(
            "execute_code",
            {"code": "import os\nprint('freecad_process_id=' + str(os.getpid()))"},
            timeout=30.0,
        )
    except (JsonRpcError, JsonRpcTransportError):
        return None

    if not isinstance(result, dict) or not result.get("success"):
        return None

    for line in str(result.get("message", "")).splitlines():
        line = line.strip()
        if line.startswith("Output:"):
            line = line[len("Output:"):].strip()
        if not line.startswith("freecad_process_id="):
            continue
        try:
            return int(line.split("=", 1)[1])
        except ValueError:
            return None

    return None


def _port_is_occupied(host: str = "localhost", port: int = MCP_RPC_PORT) -> bool:
    """True if anything accepts a TCP connection on the endpoint."""
    with contextlib.closing(socket.socket(socket.AF_INET, socket.SOCK_STREAM)) as sock:
        sock.settimeout(1.0)
        return sock.connect_ex((host, port)) == 0


def _resolve_freecad_file_arg(arg: str) -> Path | None:
    if arg.startswith("-"):
        return None

    path = Path(arg).expanduser()
    if not path.is_absolute():
        path = Path.cwd() / path

    try:
        path = path.resolve()
    except OSError:
        return None

    if path.is_file():
        return path
    return None


def _open_files_in_mcp(proxy, freecad_args: list[str]) -> bool:
    if not freecad_args:
        return True

    paths: list[Path] = []
    for arg in freecad_args:
        path = _resolve_freecad_file_arg(arg)
        if path is None:
            return False
        paths.append(path)

    code = f"""
import os
import FreeCAD

try:
    import FreeCADGui
except Exception:
    FreeCADGui = None

_paths = {json.dumps([str(path) for path in paths])}
_opened = []

def _existing_doc_for_path(_path):
    _target = os.path.normcase(os.path.abspath(_path))
    for _doc in FreeCAD.listDocuments().values():
        _filename = getattr(_doc, "FileName", "")
        if _filename and os.path.normcase(os.path.abspath(_filename)) == _target:
            return _doc
    return None

for _path in _paths:
    _doc = _existing_doc_for_path(_path)
    if _doc is None:
        _doc = FreeCAD.openDocument(_path)
    if _doc is not None:
        FreeCAD.setActiveDocument(_doc.Name)
        _opened.append(_doc.Name)

if FreeCADGui is not None:
    try:
        FreeCADGui.getMainWindow().raise_()
    except Exception:
        pass

print("opened_documents=" + repr(_opened))
"""
    result = proxy.execute_code(code)
    if not result.get("success"):
        print(
            f"ERROR: existing MCP server could not open file(s): {result.get('error')}",
            file=sys.stderr,
        )
        return False
    message = result.get("message", "")
    if message:
        print(message.strip())
    return True


# Automatic session reuse is disabled.
#
# While the readiness probe still spoke the retired XML-RPC transport it could
# never succeed, so this path was dead and the risk was theoretical. Migrating
# to JSON-RPC makes it live again, which is only safe if the launcher can first
# prove the listening session is the one it means to drive.
#
# That proof needs a READ-ONLY method reporting the executable, the profile or
# instance identity, the endpoint, and a live PID. The surface offers no such
# method: `ping` returns only true, and `handshake_v2` is an authenticated
# lease operation requiring credentials and a payload. The only way to identify
# a session would be to run `execute_code` inside it -- executing code in a
# process of unknown provenance purely to discover what it is, which is exactly
# backwards.
#
# So reuse stays off until a read-only identity method exists. An occupied port
# is refused instead, and never attached to.
REUSE_DISABLED_REASON = (
    "no read-only identity method is available to prove which session is listening"
)


def _reuse_existing_mcp_if_possible(
    freecad_args: list[str],
    force_new: bool,
) -> bool:
    del freecad_args, force_new
    return False


def _wait_for_mcp_rpc(
    timeout_s: float,
    host: str = "localhost",
    port: int = MCP_RPC_PORT,
    process: subprocess.Popen[bytes] | None = None,
    previous_mcp_pid: int | None = None,
) -> str:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        if process is None:
            if _ping_mcp_rpc(host, port):
                return "ready"
        else:
            proxy = _mcp_rpc_proxy(host, port)
            if proxy is not None:
                rpc_pid = _mcp_rpc_process_id(proxy)
                if rpc_pid is None:
                    if previous_mcp_pid is None:
                        return "ready"
                elif previous_mcp_pid is None or rpc_pid != previous_mcp_pid:
                    return "ready"
        if process is not None and process.poll() is not None:
            return "exited"
        time.sleep(0.5)
    return "timeout"


def _parse_args(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--freecad",
        help=(
            "Path to the FreeCAD executable "
            "(default: pixi install, build/*/bin/FreeCAD, or PATH)"
        ),
    )
    parser.add_argument(
        "--build",
        action="store_true",
        help=(
            "Update Pixi and its environment, then build FreeCAD with "
            "build_freecad.py before launching (native builds: "
            "build_freecad.py --no-pixi)"
        ),
    )
    parser.add_argument(
        "--build-config", choices=("release", "debug"), default="release",
        help="Configuration to build and launch with --build (default: release)",
    )
    parser.add_argument(
        "--build-fresh", action="store_true",
        help="Reset the selected build's incompatible CMake cache before building",
    )
    parser.add_argument("--build-jobs", type=int, metavar="N", help="Maximum parallel build jobs")
    parser.add_argument(
        "--build-skip-submodules", action="store_true",
        help="Keep existing submodule checkouts when building",
    )
    parser.add_argument(
        "--diagnostics", "--gui-diagnostics",
        action="store_true",
        help=(
            "Record Qt heartbeats and a nonfatal Python traceback after a "
            "30-second GUI stall; does not stop or restart FreeCAD"
        ),
    )
    parser.add_argument(
        "--wait",
        action="store_true",
        help="Wait for FreeCAD to exit before this script returns",
    )
    parser.add_argument(
        "--no-wait-for-mcp",
        action="store_true",
        help="Do not wait for the MCP RPC server to respond after launching FreeCAD",
    )
    parser.add_argument(
        "--force-new",
        action="store_true",
        help="Start a new FreeCAD process even if the MCP RPC server is already running",
    )
    parser.add_argument(
        "--mcp-timeout",
        type=float,
        default=120.0,
        help="Seconds to wait for the MCP RPC server (default: 120)",
    )
    parser.add_argument(
        "--codex",
        action="store_true",
        help=(
            "Sync the locked MCP environment, launch authenticated FreeCAD, "
            "and register the freecad MCP server with Codex"
        ),
    )
    parser.add_argument(
        "--authenticated-isolated",
        action="store_true",
        help=(
            "Provision and launch the existing manifest-bound authenticated "
            "isolated MCP profile instead of the legacy compatibility listener"
        ),
    )
    parser.add_argument(
        "args",
        nargs=argparse.REMAINDER,
        help="Arguments passed to FreeCAD (e.g. a .FCStd file)",
    )
    args = parser.parse_args(argv)
    if not args.build and (
        args.build_config != "release" or args.build_fresh
        or args.build_jobs is not None or args.build_skip_submodules
    ):
        parser.error(
            "--build-config, --build-fresh, --build-jobs and --build-skip-submodules require --build"
        )
    if args.build_jobs is not None and args.build_jobs < 1:
        parser.error("--build-jobs must be greater than zero")
    return args


def _build_freecad(args: argparse.Namespace) -> int:
    build_script = _repo_root() / "build_freecad.py"
    if not build_script.is_file():
        print(f"ERROR: build script not found: {build_script}", file=sys.stderr)
        return 1

    print("Updating Pixi and its environment, then building FreeCAD before launch.", flush=True)
    with tempfile.TemporaryDirectory(prefix="freecad-build-result-") as directory:
        result_file = Path(directory) / "result.json"
        command = [
            sys.executable, str(build_script), "--config", args.build_config,
            "--result-file", str(result_file),
        ]
        if args.build_fresh:
            command.append("--fresh")
        if args.build_jobs is not None:
            command.extend(["--jobs", str(args.build_jobs)])
        if args.build_skip_submodules:
            command.append("--skip-submodules")
        code = subprocess.run(command).returncode
        if code:
            return code
        try:
            result = json.loads(result_file.read_text(encoding="utf-8"))
            executable = Path(result["executable"])
            if not executable.is_absolute() or not executable.is_file():
                raise ValueError(f"built executable does not exist: {executable}")
            print(f"Built preset: {result['preset']}\nBuilt executable: {executable}", flush=True)
        except (OSError, ValueError, KeyError, TypeError) as error:
            print(f"ERROR: could not read build result: {error}", file=sys.stderr)
            return 1
        # Feed the exact build result to both legacy and authenticated launch.
        args.freecad = args.freecad or str(executable)
    return 0


def _start_freecad(
    freecad: Path,
    freecad_args: list[str],
    wait: bool,
) -> subprocess.Popen[bytes] | int:
    launch_args, cwd, env = _launch_details(freecad, freecad_args)
    process = subprocess.Popen(launch_args, cwd=cwd, env=env)
    if wait:
        return process
    return process


def _diagnostic_launch_args(profile: Path, arguments: list[str]) -> list[str]:
    """Load the opt-in helper only when requested, before document arguments."""
    source = Path(__file__).with_name("gui_hang_diagnostics.py")
    spec = importlib.util.spec_from_file_location("freecad_launcher_gui_diagnostics", source)
    if spec is None or spec.loader is None:
        raise RuntimeError("GUI diagnostics runtime could not be loaded")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    directory, result = module.prepare_launch(profile, arguments)
    print(f"GUI diagnostics directory: {directory}", flush=True)
    return result


def _diagnostic_isolated_profile(arguments: list[str], environment: dict[str, str]) -> Path:
    override = environment.get("FREECAD_MCP_PROFILE_DIR")
    if override:
        return Path(override).expanduser().resolve()
    name = ".freecad-mcp-isolated"
    index = 0
    while index < len(arguments):
        value = arguments[index]
        if value == "--profile-name":
            if index + 1 >= len(arguments):
                raise ValueError("--profile-name requires a value")
            name = arguments[index + 1]
            index += 1
        elif value.startswith("--profile-name="):
            name = value.split("=", 1)[1]
        index += 1
    if not name or name in (".", "..") or "/" in name or "\\" in name:
        raise ValueError("--profile-name must be a single directory name")
    return (_repo_root() / name).resolve()


def _diagnostic_exit_monitor_args(arguments: list[str]) -> tuple[Path | None, list[str], float]:
    """Use the isolated helper's exact child wait without delaying registration."""
    status = None
    timeout = 900.0  # Existing isolated helper's absolute startup cap.
    index = 0
    while index < len(arguments):
        option = arguments[index]
        for name in ("--exit-status-file", "--rpc-wait-timeout"):
            if option == name or option.startswith(name + "="):
                if option == name:
                    if index + 1 >= len(arguments):
                        raise ValueError(f"{name} requires a value")
                    index += 1
                    value = arguments[index]
                else:
                    value = option.split("=", 1)[1]
                if not value:
                    raise ValueError(f"{name} requires a value")
                if name == "--exit-status-file":
                    if status is not None:
                        raise ValueError("--exit-status-file may be specified only once")
                    status = Path(value).resolve()
                else:
                    timeout = float(value)
                    if not math.isfinite(timeout) or timeout <= 0:
                        raise ValueError("--rpc-wait-timeout requires a finite positive value")
                break
        index += 1
    if "--supervise" in arguments:
        if status is not None:
            raise ValueError("--exit-status-file cannot be combined with --supervise")
        return None, list(arguments), timeout
    result = list(arguments)
    if status is None:
        macro = next((Path(value) for value in arguments if Path(value).name == "GuiDiagnostics.FCMacro"), None)
        if macro is None:
            raise ValueError("GUI diagnostics startup macro is missing")
        status = macro.parent / "exit-status.json"
        result = ["--exit-status-file", str(status), *result]
    return status, result, timeout


def _diagnostic_status_signature(path: Path) -> tuple[int, int, int] | None:
    try:
        info = path.stat()
        return info.st_ino, info.st_mtime_ns, info.st_size
    except FileNotFoundError:
        return None


def _launch_diagnostic_isolated(command: list[str], environment: dict[str, str],
                                status_file: Path, timeout: float) -> int:
    """Retain a helper as exit-code owner, returning after its proven readiness.

    Only the helper writes the child status, after authenticated readiness. No
    document RPC, PID attachment, process termination, or new lifetime supervisor
    is introduced here. A missing/stale receipt never counts as readiness.
    """
    previous = _diagnostic_status_signature(status_file)
    options = {"env": environment, "stdin": subprocess.DEVNULL}
    if os.name == "nt":
        options["creationflags"] = subprocess.CREATE_NEW_PROCESS_GROUP | subprocess.DETACHED_PROCESS
    else:
        options["start_new_session"] = True
    process = subprocess.Popen(command, **options)
    print(f"GUI diagnostics exit monitor: pid={process.pid}; status={status_file}", flush=True)
    deadline = time.monotonic() + timeout + 15.0
    while time.monotonic() < deadline:
        signature = _diagnostic_status_signature(status_file)
        if signature is not None and signature != previous:
            with status_file.open("rb") as stream:
                raw = stream.read(4097)
            if len(raw) > 4096:
                raise ValueError("GUI diagnostics exit status exceeds its byte bound")
            record = json.loads(raw)
            if (not isinstance(record, dict) or set(record) != {"pid", "returncode"}
                    or type(record["pid"]) is not int or record["pid"] <= 0
                    or (record["returncode"] is not None and type(record["returncode"]) is not int)):
                raise ValueError("GUI diagnostics exit status has an invalid schema")
            if record["returncode"] is not None:
                print(f"ERROR: FreeCAD exited during diagnostic launch (raw code {record['returncode']}).",
                      file=sys.stderr)
                return record["returncode"] or 1
            if process.poll() is None:
                # This initial receipt is emitted only after HMAC readiness.
                # The detached helper now waits for the child's exact exit.
                return 0
        code = process.poll()
        if code is not None:
            print(f"ERROR: GUI diagnostics launch monitor exited before readiness (code {code}).",
                  file=sys.stderr)
            return code or 1
        time.sleep(0.1)
    print("ERROR: GUI diagnostics readiness receipt timed out; the existing helper retains lifecycle ownership.",
          file=sys.stderr)
    return 1


def _codex_executable() -> str | None:
    command = shutil.which("codex")
    if command is not None:
        return command

    system = {"linux": "linux", "darwin": "darwin", "win32": "windows"}.get(sys.platform)
    architecture = {
        "x86_64": "x86_64", "amd64": "x86_64",
        "aarch64": "aarch64", "arm64": "aarch64",
    }.get(platform.machine().lower())
    if system is None or architecture is None:
        return None
    executable = "codex.exe" if system == "windows" else "codex"
    target = f"{system}-{architecture}"
    candidates: list[tuple[tuple[int, ...], Path]] = []
    for directory in (
        ".vscode-server/extensions", ".vscode-server-insiders/extensions",
        ".vscode/extensions", ".vscode-insiders/extensions",
    ):
        for candidate in (Path.home() / directory).glob(
            f"openai.chatgpt-*/bin/{target}/{executable}"
        ):
            if not candidate.is_file() or not os.access(candidate, os.X_OK):
                continue
            version = candidate.parents[2].name.removeprefix("openai.chatgpt-").split("-")[0]
            try:
                version_key = tuple(int(part) for part in version.split("."))
            except ValueError:
                continue
            candidates.append((version_key, candidate))
    if not candidates:
        return None
    return str(max(candidates, key=lambda item: item[0])[1])


def _start_authenticated_isolated(args: argparse.Namespace) -> int:
    mcp_root = _freecad_mcp_dir()
    scripts = mcp_root / "scripts"
    environment = os.environ.copy()
    environment.update(_wslg_display_env(environment))
    python = sys.executable
    codex = None

    if args.codex:
        codex = _codex_executable()
        uv = shutil.which("uv")
        if codex is None:
            print(
                "ERROR: Codex CLI not found on PATH or in an installed Codex VS Code "
                "extension. Install the CLI or add its directory to PATH.",
                file=sys.stderr,
            )
            return 1
        if uv is None:
            print("ERROR: --codex requires uv on PATH.", file=sys.stderr)
            return 1
        freecad = args.freecad or _default_freecad()
        if not freecad or not Path(freecad).is_file():
            print("ERROR: could not find FreeCAD; pass --freecad PATH.", file=sys.stderr)
            return 1
        environment["FREECAD_MCP_ISOLATED_FREECAD"] = str(Path(freecad).resolve())
        print(f"Using Codex CLI: {codex}", flush=True)
        print("Syncing the FreeCAD MCP environment from uv.lock.", flush=True)
        result = subprocess.run(
            [uv, "sync", "--locked", "--inexact", "--directory", str(mcp_root)]
        )
        if result.returncode:
            return result.returncode
        python = str(
            mcp_root / ".venv" / ("Scripts/python.exe" if os.name == "nt" else "bin/python")
        )
        if not Path(python).is_file():
            print(f"ERROR: MCP Python environment not found: {python}", file=sys.stderr)
            return 1
    elif args.freecad:
        environment["FREECAD_MCP_ISOLATED_FREECAD"] = str(Path(args.freecad).resolve())

    print("Starting manifest-bound authenticated isolated MCP profile.", flush=True)
    setup_result = subprocess.run(
        [python, str(scripts / "setup_isolated_profile.py")], env=environment
    )
    if setup_result.returncode:
        return setup_result.returncode
    freecad_args = args.args
    if args.diagnostics:
        try:
            profile = _diagnostic_isolated_profile(freecad_args, environment)
            freecad_args = _diagnostic_launch_args(profile, freecad_args)
        except (OSError, ValueError, RuntimeError) as error:
            print(f"ERROR: GUI diagnostics preparation failed: {error}", file=sys.stderr)
            return 1
    try:
        status_file = None
        if args.diagnostics:
            status_file, freecad_args, startup_timeout = _diagnostic_exit_monitor_args(freecad_args)
        command = [python, str(scripts / "start_freecad_isolated.py"), *freecad_args]
        if status_file is None:
            launch_code = subprocess.run(command, env=environment).returncode
        else:
            launch_code = _launch_diagnostic_isolated(command, environment, status_file, startup_timeout)
    except (OSError, ValueError, RuntimeError) as error:
        print(f"ERROR: GUI diagnostics launch failed: {error}", file=sys.stderr)
        return 1
    if launch_code or codex is None:
        return launch_code

    profile = Path(
        environment.get("FREECAD_MCP_PROFILE_DIR") or _repo_root() / ".freecad-mcp-isolated"
    ).resolve()
    result = subprocess.run(
        [
            codex, "mcp", "add", "freecad",
            "--env", "FREECAD_MCP_CLIENT=codex",
            "--", python, "-m", "freecad_mcp.server",
            "--instance-manifest", str(profile / "instance-manifest.json"),
        ]
    )
    if result.returncode == 0:
        print(
            "FreeCAD MCP is registered with Codex. Reload the Codex IDE extension "
            "or start a new Codex CLI session to load its tools.",
            flush=True,
        )
    return result.returncode


def main(argv: list[str] | None = None) -> int:
    args = _parse_args(argv if argv is not None else sys.argv[1:])

    if args.authenticated_isolated or args.codex:
        incompatible = [
            flag
            for flag, enabled in (
                ("--wait", args.wait),
                ("--no-wait-for-mcp", args.no_wait_for_mcp),
                ("--force-new", args.force_new),
            )
            if enabled
        ]
        if incompatible or args.mcp_timeout != 120.0:
            print(
                "ERROR: authenticated launch owns its readiness and lifecycle; "
                "do not combine it with legacy launcher wait, force, or timeout options.",
                file=sys.stderr,
            )
            return 2

    if args.build:
        build_result = _build_freecad(args)
        if build_result:
            return build_result

    if args.authenticated_isolated or args.codex:
        return _start_authenticated_isolated(args)

    # Resolve the default after the optional build so a newly created binary
    # can be selected and launched in the same invocation.
    freecad_arg = args.freecad or _default_freecad()

    if not freecad_arg:
        print(
            "ERROR: could not find FreeCAD; pass --freecad "
            "FreeCAD/build/<preset>/bin/FreeCAD.exe (or set $FREECAD)",
            file=sys.stderr,
        )
        return 1

    freecad = Path(freecad_arg)
    if not freecad.is_file():
        print(f"ERROR: FreeCAD executable not found: {freecad}", file=sys.stderr)
        return 1
    print(f"Selected FreeCAD executable: {freecad.resolve()}", flush=True)

    # Refuse an occupied endpoint before touching the profile or starting
    # anything. Starting a second instance would race for the port, and
    # attaching is not permitted because the listener cannot be identified.
    if _port_is_occupied():
        reachable = _ping_mcp_rpc()
        print(
            f"ERROR: localhost:{MCP_RPC_PORT} is already in use by "
            f"{'a live MCP RPC server' if reachable else 'another process'}.\n"
            f"       Refusing to start: {REUSE_DISABLED_REASON}.\n"
            "       Stop the existing session, or free the port, and retry.",
            file=sys.stderr,
        )
        return 1

    _ensure_pixi_external_mods(freecad)
    _ensure_mcp_addon_installed()
    _ensure_mcp_auto_start()

    freecad_args = args.args
    if args.diagnostics:
        try:
            freecad_args = _diagnostic_launch_args(_freecad_user_data_base(), freecad_args)
        except (OSError, ValueError, RuntimeError) as error:
            print(f"ERROR: GUI diagnostics preparation failed: {error}", file=sys.stderr)
            return 1

    # The port was proven free above, so any server that answers from here on
    # is the one this launcher started.
    previous_mcp_pid = None

    if args.wait:
        process = _start_freecad(freecad, freecad_args, wait=True)
        assert isinstance(process, subprocess.Popen)
        if not args.no_wait_for_mcp:
            mcp_status = _wait_for_mcp_rpc(
                args.mcp_timeout,
                process=process,
                previous_mcp_pid=previous_mcp_pid,
            )
            if mcp_status != "ready":
                if process.poll() is None:
                    process.terminate()
                if mcp_status == "exited":
                    print(
                        f"ERROR: FreeCAD exited before MCP RPC server responded "
                        f"(exit code {process.returncode}).",
                        file=sys.stderr,
                    )
                else:
                    print(
                        f"ERROR: MCP RPC server did not respond on localhost:{MCP_RPC_PORT} "
                        f"within {args.mcp_timeout:.0f}s",
                        file=sys.stderr,
                    )
                return process.returncode or 1
        if not args.no_wait_for_mcp:
            print(f"MCP RPC server is ready on localhost:{MCP_RPC_PORT}")
        return process.wait()

    process = _start_freecad(freecad, freecad_args, wait=False)
    assert isinstance(process, subprocess.Popen)
    print(f"Started FreeCAD: {freecad}")

    if args.no_wait_for_mcp:
        return 0

    print(f"Waiting for MCP RPC server on localhost:{MCP_RPC_PORT}...")
    mcp_status = _wait_for_mcp_rpc(
        args.mcp_timeout,
        process=process,
        previous_mcp_pid=previous_mcp_pid,
    )
    if mcp_status != "ready":
        if mcp_status == "exited":
            print(
                f"ERROR: FreeCAD exited before MCP RPC server responded "
                f"(exit code {process.returncode}).",
                file=sys.stderr,
            )
            return process.returncode or 1
        print(
            f"ERROR: MCP RPC server did not respond within {args.mcp_timeout:.0f}s. "
            "Open the FreeCAD MCP workbench and start the RPC server manually if needed.",
            file=sys.stderr,
        )
        return 1

    print(f"MCP RPC server is ready on localhost:{MCP_RPC_PORT}")
    print(
        "Legacy compatibility listener is unauthenticated; authenticated RPC v2 "
        "lifecycle tools are unavailable in this mode.\n"
        "For the manifest-bound authenticated isolated instance, run:\n"
        "  start_freecad.py --authenticated-isolated\n"
        "Then configure MCP with the command printed by the isolated launcher."
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

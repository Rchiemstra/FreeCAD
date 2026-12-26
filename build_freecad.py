#!/usr/bin/env python3
"""Small FreeCAD build wrapper for this checkout.

The script prefers Pixi because this repository already defines the FreeCAD
Conda toolchain there. It upgrades an outdated Pixi executable to the minimum
declared by the repository, then synchronizes the environment before building.
System CMake/Git are used only when --no-pixi is explicitly given.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tempfile


def host_platform_name() -> str:
    if sys.platform.startswith("win"):
        return "windows"
    if sys.platform == "darwin":
        return "macos"
    if sys.platform.startswith("linux"):
        return "linux"
    raise SystemExit(f"Unsupported host platform: {sys.platform}")


def command_prefix(use_pixi: bool) -> list[str]:
    if not use_pixi:
        return []

    pixi = find_pixi()
    if pixi:
        return [pixi, "run", "--locked", "--"]

    raise SystemExit(
        "Pixi was not found on PATH or in $PIXI_HOME/bin / ~/.pixi/bin. "
        "Install Pixi from https://pixi.sh, then retry. "
        "For a deliberately system-managed build, pass --no-pixi."
    )


def find_pixi() -> str | None:
    executable = shutil.which("pixi") or shutil.which("pixi.exe")
    if executable:
        return executable
    home = Path(os.environ.get("PIXI_HOME") or Path.home() / ".pixi")
    candidate = home / "bin" / ("pixi.exe" if sys.platform == "win32" else "pixi")
    return str(candidate) if candidate.is_file() and os.access(candidate, os.X_OK) else None


def format_command(command: list[str]) -> str:
    if os.name == "nt":
        return subprocess.list2cmdline(command)
    return shlex.join(command)


def run(
    command: list[str],
    *,
    cwd: Path,
    env: dict[str, str] | None,
    dry_run: bool,
    retries: int = 0,
) -> None:
    print(f"> {format_command(command)}", flush=True)
    if dry_run:
        return

    for attempt in range(retries + 1):
        completed = subprocess.run(command, cwd=cwd, env=env)
        if completed.returncode == 0:
            return
        if attempt < retries:
            print(
                f"Command failed with exit code {completed.returncode}; retrying once.",
                file=sys.stderr,
                flush=True,
            )

    raise SystemExit(completed.returncode)


def configure_environment() -> dict[str, str]:
    env = os.environ.copy()
    for name in ("CFLAGS", "CXXFLAGS", "DEBUG_CFLAGS", "DEBUG_CXXFLAGS"):
        env[name] = ""
    return env


def required_pixi_version(repo_root: Path) -> str | None:
    """Return the simple minimum version declared by requires-pixi, if any."""
    manifest = repo_root / "pixi.toml"
    try:
        contents = manifest.read_text(encoding="utf-8")
    except OSError:
        return None

    match = re.search(
        r'^\s*requires-pixi\s*=\s*["\']\s*>=\s*(\d+(?:\.\d+){1,2})',
        contents,
        flags=re.MULTILINE,
    )
    return match.group(1) if match else None


def installed_pixi_version(pixi: str) -> str | None:
    try:
        completed = subprocess.run(
            [pixi, "--version"],
            capture_output=True,
            text=True,
        )
    except OSError:
        return None

    output = f"{completed.stdout}\n{completed.stderr}"
    match = re.search(r"\bpixi\s+(\d+(?:\.\d+){1,2})", output)
    return match.group(1) if match else None


def version_key(version: str) -> tuple[int, int, int]:
    parts = [int(part) for part in version.split(".")]
    normalized = (parts + [0, 0, 0])[:3]
    return normalized[0], normalized[1], normalized[2]


def configure_preset(config: str, use_pixi: bool) -> str:
    if use_pixi:
        return f"conda-{host_platform_name()}-{config}"
    return config


def configure_fingerprint(
    repo_root: Path,
    *,
    preset: str,
    cmake_args: list[str],
    use_pixi: bool,
) -> str:
    """Identify inputs that can invalidate configure-time generated files."""
    inputs: dict[str, object] = {
        "preset": preset,
        "cmake_args": cmake_args,
        "use_pixi": use_pixi,
    }
    for path in preset_files(repo_root):
        inputs[str(path)] = hashlib.sha256(path.read_bytes()).hexdigest()
    if use_pixi:
        for filename in ("pixi.toml", "pixi.lock"):
            path = repo_root / filename
            try:
                inputs[filename] = hashlib.sha256(path.read_bytes()).hexdigest()
            except OSError:
                inputs[filename] = None
    encoded = json.dumps(inputs, sort_keys=True, separators=(",", ":")).encode()
    return hashlib.sha256(encoded).hexdigest()


def preset_files(repo_root: Path) -> list[Path]:
    """Include inherited preset files in configuration invalidation."""
    files: list[Path] = []

    def visit(path: Path) -> None:
        path = path.resolve()
        if path in files or not path.is_file():
            return
        files.append(path)
        for included in json.loads(path.read_text(encoding="utf-8")).get("include", []):
            visit(path.parent / included)

    visit(repo_root / "CMakePresets.json")
    visit(repo_root / "CMakeUserPresets.json")
    return files


def resolved_preset(repo_root: Path, name: str) -> dict:
    presets = {}
    for path in preset_files(repo_root):
        for preset in json.loads(path.read_text(encoding="utf-8")).get("configurePresets", []):
            presets[preset["name"]] = preset

    def resolve(current: str, seen: tuple[str, ...] = ()) -> dict:
        if current in seen or current not in presets:
            raise SystemExit(f"Invalid configure preset inheritance: {current}")
        preset = presets[current]
        result: dict = {"cacheVariables": {}}
        parents = preset.get("inherits", [])
        if isinstance(parents, str):
            parents = [parents]
        # CMake gives the first parent precedence.
        for parent in reversed(parents):
            inherited = resolve(parent, (*seen, current))
            result["cacheVariables"].update(inherited.pop("cacheVariables"))
            result.update(inherited)
        result["cacheVariables"].update(preset.get("cacheVariables", {}))
        result.update({key: value for key, value in preset.items() if key != "cacheVariables"})
        return result

    return resolve(name)


def read_cache(path: Path) -> dict[str, str]:
    if not path.is_file():
        return {}
    values = {}
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        match = re.match(r"^([^/#][^:]*):[^=]*=(.*)$", line)
        if match:
            values[match.group(1)] = match.group(2)
    return values


def cmake_overrides(arguments: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("-G", dest="generator")
    parser.add_argument("-A", dest="architecture")
    parser.add_argument("-T", dest="toolset")
    parser.add_argument("--toolchain")
    parser.add_argument("-D", dest="definitions", action="append", default=[])
    return parser.parse_known_args(arguments)[0]


def cache_conflicts(
    cache: dict[str, str], repo_root: Path, preset: dict,
    cmake_args: list[str], use_pixi: bool,
) -> list[str]:
    """Reject caches that CMake cannot safely turn into the requested build."""
    if not cache:
        return []
    expected = {}
    for key, value in preset.get("cacheVariables", {}).items():
        expected[key] = value.get("value") if isinstance(value, dict) else value
    overrides = cmake_overrides(cmake_args)
    generator = overrides.generator or preset.get("generator") or os.environ.get("CMAKE_GENERATOR")
    for argument in overrides.definitions:
        if "=" in argument:
            key, value = argument.split("=", 1)
            expected[key.split(":", 1)[0]] = value
    toolchain = overrides.toolchain or preset.get("toolchainFile", expected.get("CMAKE_TOOLCHAIN_FILE"))
    toolchain = toolchain or os.environ.get("CMAKE_TOOLCHAIN_FILE", "")
    conflicts = []
    if not cache.get("CMAKE_HOME_DIRECTORY") or (
        Path(cache["CMAKE_HOME_DIRECTORY"]).resolve() != repo_root.resolve()
    ):
        conflicts.append("the cache belongs to another source checkout")
    if generator and cache.get("CMAKE_GENERATOR") != generator:
        conflicts.append(f"generator is {cache.get('CMAKE_GENERATOR')!r}, expected {generator!r}")
    for key, wanted in (("CMAKE_GENERATOR_PLATFORM", overrides.architecture),
                        ("CMAKE_GENERATOR_TOOLSET", overrides.toolset)):
        if wanted is not None or generator == "Ninja":
            if cache.get(key, "") != (wanted or ""):
                conflicts.append(f"{key} changed")
    conda = cache.get("BUILD_WITH_CONDA", "OFF").upper() in ("ON", "TRUE", "1", "YES")
    if conda != use_pixi:
        conflicts.append("the cache uses a different build backend (Pixi/system)")
    env_dir = repo_root / ".pixi" / "envs" / "default"

    def expand(value: str) -> str:
        return value.replace("${sourceDir}", str(repo_root)).replace("$env{CONDA_PREFIX}", str(env_dir))

    cached_toolchain = cache.get("CMAKE_TOOLCHAIN_FILE", "")
    if (str((repo_root / expand(str(toolchain))).resolve()) if toolchain else "") != (
        str((repo_root / cached_toolchain).resolve()) if cached_toolchain else ""
    ):
        conflicts.append("CMAKE_TOOLCHAIN_FILE changed")
    for key in ("CMAKE_C_COMPILER", "CMAKE_CXX_COMPILER"):
        wanted = expected.get(key)
        cached = cache.get(key)
        if wanted and cached:
            search_path = str(env_dir / "bin") if use_pixi else os.environ.get("PATH", "")
            wanted_path = shutil.which(expand(str(wanted)), path=search_path) or expand(str(wanted))
            cached_path = shutil.which(cached, path=search_path) or cached
            if Path(wanted_path).resolve() != Path(cached_path).resolve():
                conflicts.append(f"{key} changed from {cached!r} to {wanted!r}")
    if use_pixi:
        qt_host = cache.get("QT_HOST_PATH")
        qt_dir = cache.get("Qt6_DIR")
        if (qt_host and Path(qt_host).resolve() != env_dir.resolve()) or (
            qt_dir and env_dir.resolve() not in Path(qt_dir).resolve().parents
        ):
            conflicts.append("the cache uses another Qt/Pixi environment")
    return conflicts


def build_executable(build_dir: Path, config: str) -> Path:
    filename = "FreeCAD.exe" if sys.platform == "win32" else "FreeCAD"
    candidates = [build_dir / "bin" / filename]
    if sys.platform == "win32":
        candidates.append(build_dir / "bin" / config.capitalize() / filename)
    if sys.platform == "darwin":
        candidates.append(build_dir / "bin" / "FreeCAD.app" / "Contents" / "MacOS" / "FreeCAD")
    return next((path for path in candidates if path.is_file()), candidates[0])


def configured_with_fingerprint(stamp_file: Path, fingerprint: str) -> bool:
    try:
        stamp = json.loads(stamp_file.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        return False
    return isinstance(stamp, dict) and stamp.get("fingerprint") == fingerprint


def write_configure_fingerprint(stamp_file: Path, fingerprint: str) -> None:
    stamp_file.parent.mkdir(parents=True, exist_ok=True)
    descriptor, name = tempfile.mkstemp(
        dir=stamp_file.parent, prefix=stamp_file.name + ".", suffix=".tmp"
    )
    temporary = Path(name)
    try:
        with os.fdopen(descriptor, "w", encoding="utf-8") as handle:
            handle.write(json.dumps({"fingerprint": fingerprint}, indent=2) + "\n")
        temporary.replace(stamp_file)
    except BaseException:
        temporary.unlink(missing_ok=True)
        raise


def ensure_compatible_pixi(pixi: str, repo_root: Path, dry_run: bool) -> None:
    required = required_pixi_version(repo_root)
    installed = installed_pixi_version(pixi)
    if required is None or installed is None:
        return
    if version_key(installed) >= version_key(required):
        return

    print(f"Pixi {installed} is older than the required {required}; updating Pixi.")
    run(
        [pixi, "self-update", "--version", required],
        cwd=repo_root,
        env=None,
        dry_run=dry_run,
    )


def flatten_targets(targets: list[list[str]]) -> list[str]:
    return [target for group in targets for target in group]


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Configure and build FreeCAD from this source checkout.",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    parser.add_argument(
        "--config",
        choices=("release", "debug"),
        default="release",
        help="Build configuration to use.",
    )
    parser.add_argument(
        "--target",
        action="append",
        default=[],
        nargs="+",
        metavar="NAME",
        help="CMake target to build, for example SketcherGui. May be repeated.",
    )
    parser.add_argument(
        "-j",
        "--jobs",
        type=int,
        metavar="N",
        help="Maximum parallel build jobs.",
    )
    parser.add_argument(
        "--configure",
        action="store_true",
        help="Force CMake configure even when the cached environment is current.",
    )
    parser.add_argument(
        "--fresh", action="store_true",
        help="Reset CMake's cache and CMakeFiles for this build tree, then configure.",
    )
    parser.add_argument(
        "--result-file", type=Path, metavar="PATH",
        help="Write the selected preset and executable as JSON after a successful full build.",
    )
    parser.add_argument(
        "--no-configure",
        action="store_true",
        help="Skip CMake configure. Requires a configured tree with a compatible cache.",
    )
    parser.add_argument(
        "--configure-only",
        action="store_true",
        help="Configure the selected build tree without building it.",
    )
    parser.add_argument(
        "--cmake-arg",
        action="append",
        default=[],
        metavar="ARG",
        help="Extra CMake configure argument. Use --cmake-arg=-DNAME=VALUE.",
    )
    parser.add_argument(
        "--clean-first",
        action="store_true",
        help="Ask CMake to clean the requested target before building.",
    )
    parser.add_argument(
        "--test",
        action="store_true",
        help="Run ctest after building.",
    )
    parser.add_argument(
        "--test-filter",
        metavar="REGEX",
        help="Only run tests matching this ctest -R regular expression.",
    )
    parser.add_argument(
        "--ctest-arg",
        action="append",
        default=[],
        metavar="ARG",
        help="Extra ctest argument. Use --ctest-arg=--verbose for dashed values.",
    )
    parser.add_argument(
        "--install",
        action="store_true",
        help="Run cmake --install after building.",
    )
    parser.add_argument(
        "--skip-submodules",
        action="store_true",
        help="Skip git submodule update before configure.",
    )
    parser.add_argument(
        "--no-pixi",
        action="store_true",
        help="Use system Git/CMake/CTest instead of pixi run.",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Print commands without executing them.",
    )
    return parser


def main() -> int:
    parser = build_parser()
    args = parser.parse_args()

    if (args.configure or args.fresh) and args.no_configure:
        parser.error("--configure/--fresh and --no-configure cannot be used together")
    if args.configure_only and args.no_configure:
        parser.error("--configure-only and --no-configure cannot be used together")
    if args.configure_only and (args.target or args.clean_first or args.test or args.install):
        parser.error(
            "--configure-only cannot be combined with build targets, cleaning, tests, or install"
        )
    if args.cmake_arg and args.no_configure:
        parser.error("--cmake-arg requires configure; remove --no-configure")
    if (args.test_filter or args.ctest_arg) and not args.test:
        parser.error("--test-filter and --ctest-arg require --test")
    if args.jobs is not None and args.jobs < 1:
        parser.error("--jobs must be greater than zero")
    if args.result_file and (args.dry_run or args.configure_only or args.target):
        parser.error("--result-file requires a full build, without --dry-run or --configure-only")
    for argument in args.cmake_arg:
        if argument.startswith(("-B", "-S", "--preset")):
            parser.error(
                "Select build directories in CMakePresets.json and use --config to select the preset"
            )

    repo_root = Path(__file__).resolve().parent
    if not (repo_root / "CMakePresets.json").exists():
        raise SystemExit(f"CMakePresets.json was not found next to {__file__}")

    prefix = command_prefix(not args.no_pixi)
    if not prefix and shutil.which("cmake") is None:
        raise SystemExit("cmake was not found on PATH. Install CMake or run with Pixi available.")

    preset = configure_preset(args.config, bool(prefix))
    settings = resolved_preset(repo_root, preset)
    build_dir = Path(settings["binaryDir"].replace("${sourceDir}", str(repo_root)))
    if not build_dir.is_absolute():
        build_dir = repo_root / build_dir
    cache_file = build_dir / "CMakeCache.txt"
    print(f"Build preset: {preset}\nBuild directory: {build_dir}", flush=True)
    if args.no_configure and not cache_file.exists():
        raise SystemExit(f"{cache_file} does not exist. Run without --no-configure first.")
    conflicts = cache_conflicts(read_cache(cache_file), repo_root, settings, args.cmake_arg, bool(prefix))
    if conflicts and not args.fresh:
        recovery = "Retry the same build command with --fresh (remove --no-configure if present)."
        if prefix:
            recovery += (
                f"\nFor the launcher: python3 start_freecad.py --build "
                f"--build-config {args.config} --build-fresh"
            )
        raise SystemExit(
            f"Incompatible CMake cache in {build_dir}:\n  " + "\n  ".join(conflicts)
            + f"\n{recovery}"
        )

    configure_env = configure_environment()
    if prefix:
        ensure_compatible_pixi(prefix[0], repo_root, args.dry_run)
        # Keep the local environment in sync with pixi.toml/pixi.lock before
        # any tool from that environment is used for the build.
        run(
            [prefix[0], "install", "--locked"],
            cwd=repo_root,
            env=None,
            dry_run=args.dry_run,
            retries=1,
        )

    fingerprint = configure_fingerprint(
        repo_root,
        preset=preset,
        cmake_args=args.cmake_arg,
        use_pixi=bool(prefix),
    )
    stamp_file = build_dir / ".build_freecad_configure.json"
    # CI and other split workflows configure with extra options in an earlier
    # invocation. --no-configure uses that compatible cache without requiring
    # callers to repeat its configure arguments or a wrapper-owned stamp.
    needs_configure = not args.no_configure and (
        args.configure or args.fresh
        or not cache_file.exists()
        or not configured_with_fingerprint(stamp_file, fingerprint)
    )

    if needs_configure:
        if not args.skip_submodules:
            if not prefix and shutil.which("git") is None:
                raise SystemExit("git was not found on PATH. Install Git or use --skip-submodules.")
            run(
                prefix + ["git", "submodule", "update", "--init", "--recursive"],
                cwd=repo_root,
                env=configure_env,
                dry_run=args.dry_run,
            )

        configure_cmd = prefix + ["cmake", "--preset", preset]
        if args.fresh:
            configure_cmd.append("--fresh")
        if sys.platform.startswith("win") and preset.startswith("conda-windows-"):
            configure_cmd.extend(["-DCMAKE_GENERATOR_PLATFORM=", "-DCMAKE_GENERATOR_TOOLSET="])
        configure_cmd.extend(args.cmake_arg)
        if not args.dry_run:
            stamp_file.unlink(missing_ok=True)
        run(configure_cmd, cwd=repo_root, env=configure_env, dry_run=args.dry_run)
        if not args.dry_run:
            write_configure_fingerprint(stamp_file, fingerprint)

    if args.configure_only:
        if args.dry_run:
            print("Configure dry run finished.")
        else:
            print("Configure finished successfully.")
        return 0

    targets = flatten_targets(args.target)
    build_cmd = prefix + ["cmake", "--build", str(build_dir), "--config", args.config.capitalize()]
    if args.clean_first:
        build_cmd.append("--clean-first")
    if args.jobs:
        build_cmd.extend(["--parallel", str(args.jobs)])
    if targets:
        build_cmd.extend(["--target", *targets])
    run(build_cmd, cwd=repo_root, env=None, dry_run=args.dry_run)

    if args.test:
        ctest_cmd = prefix + [
            "ctest", "--test-dir", str(build_dir), "--output-on-failure",
            "--build-config", args.config.capitalize(),
        ]
        if args.jobs:
            ctest_cmd.extend(["--parallel", str(args.jobs)])
        if args.test_filter:
            ctest_cmd.extend(["-R", args.test_filter])
        ctest_cmd.extend(args.ctest_arg)
        run(ctest_cmd, cwd=repo_root, env=None, dry_run=args.dry_run)

    if args.install:
        install_cmd = prefix + ["cmake", "--install", str(build_dir), "--config", args.config.capitalize()]
        run(install_cmd, cwd=repo_root, env=None, dry_run=args.dry_run)

    executable = build_executable(build_dir, args.config)
    if args.result_file:
        if not executable.is_file():
            raise SystemExit(f"Build completed but FreeCAD executable was not found: {executable}")
        args.result_file.write_text(
            json.dumps({"preset": preset, "executable": str(executable.resolve())}) + "\n",
            encoding="utf-8",
        )
    if executable.is_file():
        print(f"FreeCAD executable: {executable}", flush=True)

    if args.dry_run:
        print("Dry run finished.")
    else:
        print("Build script finished successfully.")

    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except KeyboardInterrupt:
        raise SystemExit(130)

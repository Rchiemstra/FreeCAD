#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Publish and fetch immutable FreeCAD CI build artifacts.

The identity is the commit, gitlink submodule revisions, compiler, build
options, dependency image, and variant. A test job refuses an artifact whose
manifest or payload checksum does not match that identity.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.request

VARIANTS = ("address", "ubsan", "tsan", "debug")
COMMON_OPTIONS = (
    "-DCMAKE_C_COMPILER=/usr/bin/gcc",
    "-DCMAKE_CXX_COMPILER=/usr/bin/g++",
    "-DCMAKE_C_COMPILER_LAUNCHER=ccache",
    "-DCMAKE_CXX_COMPILER_LAUNCHER=ccache",
    "-DFREECAD_USE_PCH=OFF",
    "-DFREECAD_VERSION_INCLUDE_GIT=OFF",
    "-DENABLE_DEVELOPER_TESTS=ON",
)
VARIANT_OPTIONS = {
    "address": ("-DCMAKE_BUILD_TYPE=RelWithDebInfo", *COMMON_OPTIONS, "-DFREECAD_USE_SANITIZER_ASAN=ON"),
    "ubsan": ("-DCMAKE_BUILD_TYPE=RelWithDebInfo", *COMMON_OPTIONS, "-DFREECAD_USE_SANITIZER_UBSAN=ON"),
    "tsan": ("-DCMAKE_BUILD_TYPE=RelWithDebInfo", *COMMON_OPTIONS, "-DFREECAD_USE_SANITIZER_TSAN=ON"),
    # Every atomic operation in FreeCAD code calls libatomic, so Helgrind's
    # preloaded valgrind/hgatomic.c can see acquire and release. Memcheck
    # uses the same artifact and does not care.
    "debug": (
        "-DCMAKE_BUILD_TYPE=Debug",
        *COMMON_OPTIONS,
        "-DCMAKE_C_FLAGS=-fno-inline-atomics",
        "-DCMAKE_CXX_FLAGS=-fno-inline-atomics",
        "-DCMAKE_C_STANDARD_LIBRARIES=-latomic",
        "-DCMAKE_CXX_STANDARD_LIBRARIES=-latomic",
    ),
}
SKIP_DIR_NAMES = {"CMakeFiles", "Testing"}
SKIP_SUFFIXES = (".o", ".obj", ".a", ".d", ".gcda", ".gcno")
DEBUG_MARKER = b".debug_info"
# Per variant. Pull requests build at the same time, and each one's test
# workflows fetch its artifacts after the build, so the store keeps several.
ARTIFACTS_KEPT_PER_VARIANT = 4
# FREECAD_ARTIFACT_ARCHIVE names a directory on slower, larger storage that the
# runner mounts. When it exists, only the newest artifact per variant stays in
# the store. The older ones move to the archive, which keeps the rest of
# ARTIFACTS_KEPT_PER_VARIANT, and fetch looks there before FREECAD_ARTIFACT_URL.
ARTIFACTS_KEPT_WITH_ARCHIVE = 1


class ArtifactError(RuntimeError):
    """The artifact is missing, incomplete, stale, or does not match this job."""


def options_for(variant: str) -> tuple[str, ...]:
    try:
        return VARIANT_OPTIONS[variant]
    except KeyError as exc:
        raise ArtifactError(f"unknown variant {variant}") from exc


def resolve_commit(repo: Path) -> str:
    commit = os.environ.get("CI_COMMIT_SHA", "").strip()
    if commit:
        return commit
    proc = subprocess.run(
        ["git", "-c", "safe.directory=*", "-C", str(repo), "rev-parse", "HEAD"],
        check=False,
        capture_output=True,
        text=True,
    )
    if proc.returncode != 0:
        raise ArtifactError(proc.stderr.strip() or "git rev-parse failed")
    return proc.stdout.strip()


def submodule_revisions(repo: Path, commit: str) -> list[dict[str, str]]:
    proc = subprocess.run(
        ["git", "-c", "safe.directory=*", "-C", str(repo), "ls-tree", "-r", commit],
        check=False,
        capture_output=True,
        text=True,
    )
    if proc.returncode != 0:
        raise ArtifactError(proc.stderr.strip() or "git ls-tree failed")
    found: list[dict[str, str]] = []
    for line in proc.stdout.splitlines():
        meta, sep, path = line.partition("\t")
        if not sep:
            continue
        parts = meta.split()
        if len(parts) >= 3 and parts[0] == "160000":
            found.append({"path": path, "sha": parts[2]})
    found.sort(key=lambda item: item["path"])
    return found


def compiler_id() -> str:
    override = os.environ.get("FREECAD_ARTIFACT_COMPILER", "").strip()
    if override:
        return override
    proc = subprocess.run(
        ["g++", "-dumpfullversion"],
        check=False,
        capture_output=True,
        text=True,
    )
    if proc.returncode != 0 or not proc.stdout.strip():
        raise ArtifactError("g++ -dumpfullversion failed")
    return "g++ " + proc.stdout.strip()


def image_id() -> str:
    image = os.environ.get("FREECAD_CI_IMAGE", "").strip()
    if not image:
        raise ArtifactError("FREECAD_CI_IMAGE is required")
    return image


def identity(repo: Path, variant: str, commit: str | None = None) -> dict:
    resolved = commit or resolve_commit(repo)
    payload = {
        "commit": resolved,
        "compiler": compiler_id(),
        "image": image_id(),
        "options": list(options_for(variant)),
        "submodules": submodule_revisions(repo, resolved),
        "variant": variant,
    }
    canonical = json.dumps(payload, sort_keys=True, separators=(",", ":")).encode("utf-8")
    payload["id"] = hashlib.sha256(canonical).hexdigest()
    return payload


def artifact_dir(root: Path, artifact_id: str) -> Path:
    return root / "builds" / artifact_id


def _sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def _has_debug_info(path: Path) -> bool:
    with path.open("rb") as handle:
        return DEBUG_MARKER in handle.read()


def required_test_binaries(listing: Path) -> list[str]:
    names = []
    for line in listing.read_text(encoding="utf-8").splitlines():
        name = line.strip()
        if name and not name.startswith("#"):
            names.append(f"tests/{name}")
    return names


def iter_payload(build_dir: Path) -> list[Path]:
    files: list[Path] = []
    for path in build_dir.rglob("*"):
        relative = path.relative_to(build_dir)
        if any(part in SKIP_DIR_NAMES for part in relative.parts):
            continue
        if path.is_symlink() or path.is_file():
            if path.name.endswith(SKIP_SUFFIXES):
                continue
            files.append(path)
    files.sort(key=lambda item: item.relative_to(build_dir).as_posix())
    return files


def _check_required(build_dir: Path, required: list[str], *, need_debug: bool) -> None:
    missing = [rel for rel in required if not (build_dir / rel).exists()]
    if missing:
        raise ArtifactError("missing required files: " + ", ".join(missing))
    if not need_debug:
        return
    bare = [rel for rel in required if not _has_debug_info(build_dir / rel)]
    if bare:
        raise ArtifactError("required binaries lack debug info: " + ", ".join(bare))


def _write_tar(build_dir: Path, archive: Path, files: list[Path]) -> None:
    with tarfile.open(archive, "w:gz") as archive_handle:
        for path in files:
            relative = path.relative_to(build_dir).as_posix()
            if path.is_symlink():
                info = tarfile.TarInfo(name=relative)
                info.type = tarfile.SYMTYPE
                info.linkname = os.readlink(path)
                archive_handle.addfile(info)
            else:
                archive_handle.add(path, arcname=relative, recursive=False)


def _safe_members(archive: tarfile.TarFile):
    for member in archive.getmembers():
        parts = Path(member.name).parts
        if member.name.startswith("/") or ".." in parts or not member.name:
            raise ArtifactError(f"unsafe archive path {member.name}")
        yield member


def publish(repo: Path, build_dir: Path, variant: str, required: list[str], *, need_debug: bool = True) -> dict:
    root = _root()
    info = identity(repo, variant)
    _check_required(build_dir, required, need_debug=need_debug)
    files = iter_payload(build_dir)
    if not files:
        raise ArtifactError(f"{build_dir} has no runtime files")
    final = artifact_dir(root, info["id"])
    if (final / "READY").is_file():
        verify_store(final, info)
        print(f"ARTIFACT publish reused id={info['id']} variant={variant}")
        return info
    staging = root / "staging" / f"{info['id']}.{os.getpid()}"
    if staging.exists():
        shutil.rmtree(staging)
    staging.mkdir(parents=True)
    archive = staging / "payload.tar.gz"
    started = time.monotonic()
    _write_tar(build_dir, archive, files)
    checksum = _sha256_file(archive)
    (staging / "payload.sha256").write_text(checksum + "\n", encoding="utf-8")
    manifest = {
        "identity": {key: info[key] for key in ("commit", "compiler", "image", "options", "submodules", "variant")},
        "id": info["id"],
        "payload_sha256": checksum,
        "payload_bytes": archive.stat().st_size,
        "file_count": len(files),
        "required": required,
    }
    (staging / "manifest.json").write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    (staging / "READY").write_text(info["id"] + "\n", encoding="utf-8")
    payload_bytes = archive.stat().st_size
    final.parent.mkdir(parents=True, exist_ok=True)
    if final.exists():
        shutil.rmtree(staging)
        verify_store(final, info)
    else:
        os.rename(staging, final)
    elapsed = time.monotonic() - started
    _prune_old_artifacts(root, info["id"], variant)
    print(
        f"ARTIFACT publish id={info['id']} variant={variant} "
        f"bytes={payload_bytes} files={len(files)} seconds={elapsed:.1f}"
    )
    return info


def _artifacts_of(builds: Path, variant: str, skip: str = "") -> list[Path]:
    """The complete artifacts of ``variant`` under ``builds``, newest first."""
    if not builds.is_dir():
        return []
    found: list[tuple[float, Path]] = []
    for child in builds.iterdir():
        if child.name == skip:
            continue
        try:
            manifest = json.loads((child / "manifest.json").read_text(encoding="utf-8"))
            published = (child / "READY").stat().st_mtime
        except (OSError, json.JSONDecodeError):
            continue
        if (manifest.get("identity") or {}).get("variant") == variant:
            found.append((published, child))
    found.sort(reverse=True)
    return [child for _, child in found]


def _archive_root(root: Path) -> Path | None:
    """The archive directory, or None when it is unset or not mounted.

    The archive is never created here. On a runner without the mount the path
    does not exist, and the store keeps ARTIFACTS_KEPT_PER_VARIANT itself.
    """
    raw = os.environ.get("FREECAD_ARTIFACT_ARCHIVE", "").strip()
    if not raw:
        return None
    archive = Path(raw)
    if not archive.is_dir():
        return None
    resolved, resolved_root = archive.resolve(), root.resolve()
    if resolved == resolved_root or resolved_root in resolved.parents or resolved in resolved_root.parents:
        raise ArtifactError("FREECAD_ARTIFACT_ARCHIVE must not overlap FREECAD_ARTIFACT_ROOT")
    return archive


def _move_to_archive(source: Path, archive: Path) -> None:
    """Copy one artifact into the archive, then remove it from the store.

    The copy is renamed into place only when complete, so a fetch running at
    the same time finds the artifact in at least one of the two places.
    """
    final = artifact_dir(archive, source.name)
    if not (final / "READY").is_file():
        staging = archive / "staging" / f"{source.name}.{os.getpid()}"
        shutil.rmtree(staging, ignore_errors=True)
        try:
            staging.parent.mkdir(parents=True, exist_ok=True)
            shutil.copytree(source, staging)
            final.parent.mkdir(parents=True, exist_ok=True)
            os.rename(staging, final)
        except OSError as exc:
            # A full archive must not keep the store full: the artifact is
            # dropped, as it was before the archive existed.
            print(f"WARNING: could not archive artifact {source.name}: {exc}", file=sys.stderr)
            shutil.rmtree(staging, ignore_errors=True)
    shutil.rmtree(source, ignore_errors=True)


def _prune_old_artifacts(root: Path, keep_id: str, variant: str) -> list[str]:
    """Keep the newest few artifacts of ``variant``; move or delete the rest.

    Publishing used to delete every artifact from another commit, across all
    variants. With two pull requests in flight, one PR's publish then removed
    the other's artifacts before that PR's test workflows had fetched them.
    With an archive, those older artifacts are fetched from the archive.
    """
    keep = max(1, int(os.environ.get("FREECAD_ARTIFACT_KEEP", ARTIFACTS_KEPT_PER_VARIANT)))
    archive = _archive_root(root)
    kept_here = min(keep, ARTIFACTS_KEPT_WITH_ARCHIVE) if archive is not None else keep
    removed = []
    for child in _artifacts_of(root / "builds", variant, skip=keep_id)[kept_here - 1 :]:
        if archive is not None:
            _move_to_archive(child, archive)
        else:
            shutil.rmtree(child, ignore_errors=True)
        removed.append(child.name)
    if archive is not None:
        for child in _artifacts_of(archive / "builds", variant)[keep - kept_here :]:
            shutil.rmtree(child, ignore_errors=True)
        # Copies left behind by a job that was killed while archiving.
        staging = archive / "staging"
        for child in staging.iterdir() if staging.is_dir() else ():
            try:
                stale = time.time() - child.stat().st_mtime > 12 * 3600
            except OSError:
                continue
            if stale:
                shutil.rmtree(child, ignore_errors=True)
    return removed


def verify_store(directory: Path, expected: dict) -> dict:
    ready = directory / "READY"
    manifest_path = directory / "manifest.json"
    archive = directory / "payload.tar.gz"
    checksum_path = directory / "payload.sha256"
    if not ready.is_file() or not manifest_path.is_file() or not archive.is_file() or not checksum_path.is_file():
        raise ArtifactError(f"incomplete artifact at {directory}")
    if ready.read_text(encoding="utf-8").strip() != expected["id"]:
        raise ArtifactError("READY marker does not match the requested identity")
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    if manifest.get("id") != expected["id"]:
        raise ArtifactError("manifest id does not match the requested identity")
    stored = manifest.get("identity") or {}
    for key in ("commit", "compiler", "image", "options", "submodules", "variant"):
        if stored.get(key) != expected[key]:
            raise ArtifactError(f"stale or incompatible artifact field {key}")
    recorded = checksum_path.read_text(encoding="utf-8").strip().split()[0]
    actual = _sha256_file(archive)
    if recorded != manifest.get("payload_sha256") or actual != recorded:
        raise ArtifactError("payload checksum does not match the manifest")
    return manifest


def _download(url: str, dest: Path) -> None:
    dest.parent.mkdir(parents=True, exist_ok=True)
    with urllib.request.urlopen(url, timeout=120) as response, dest.open("wb") as handle:
        shutil.copyfileobj(response, handle)


def _materialize_from_url(url_root: str, artifact_id: str, staging: Path) -> None:
    base = url_root.rstrip("/") + "/builds/" + artifact_id
    for name in ("manifest.json", "payload.tar.gz", "payload.sha256", "READY"):
        _download(f"{base}/{name}", staging / name)


def _extract(source: Path, info: dict, dest: Path, required: list[str]) -> dict:
    manifest = verify_store(source, info)
    if dest.exists():
        shutil.rmtree(dest)
    dest.mkdir(parents=True)
    with tarfile.open(source / "payload.tar.gz", "r:gz") as archive:
        archive.extractall(dest, members=_safe_members(archive))
    _check_required(dest, required, need_debug=True)
    return manifest


def fetch(repo: Path, variant: str, dest: Path, required: list[str]) -> dict:
    info = identity(repo, variant)
    root = _root()
    resolved_dest = dest.resolve()
    resolved_root = root.resolve()
    if resolved_dest == resolved_root or resolved_root in resolved_dest.parents:
        raise ArtifactError("refusing to extract an artifact into the shared store")
    archive = _archive_root(root)
    if archive is not None:
        resolved_archive = archive.resolve()
        if resolved_dest == resolved_archive or resolved_archive in resolved_dest.parents:
            raise ArtifactError("refusing to extract an artifact into the archive")
    local = artifact_dir(root, info["id"])
    started = time.monotonic()
    places = [("store", local)]
    if archive is not None:
        places.append(("archive", artifact_dir(archive, info["id"])))
    manifest = None
    origin = ""
    for origin, source in places:
        if not (source / "READY").is_file():
            continue
        try:
            manifest = _extract(source, info, dest, required)
            break
        except (ArtifactError, OSError, tarfile.TarError):
            # Another publish moved it to the archive while this one read it.
            if (source / "READY").is_file():
                raise
    if manifest is None:
        url_root = os.environ.get("FREECAD_ARTIFACT_URL", "").strip()
        if not url_root:
            raise ArtifactError(
                f"no artifact {info['id']} for {variant} at {local}, and FREECAD_ARTIFACT_URL is unset"
            )
        downloaded = Path(tempfile.mkdtemp(prefix="fc-artifact-"))
        try:
            _materialize_from_url(url_root, info["id"], downloaded)
            manifest = _extract(downloaded, info, dest, required)
        finally:
            shutil.rmtree(downloaded, ignore_errors=True)
        origin = "url"
    elapsed = time.monotonic() - started
    print(
        f"ARTIFACT transfer id={info['id']} variant={variant} from={origin} "
        f"bytes={manifest.get('payload_bytes', 0)} seconds={elapsed:.1f}"
    )
    return info


def save_reports(repo: Path, job: str, source: Path) -> Path:
    if not source.is_dir():
        raise ArtifactError(f"report directory does not exist: {source}")
    commit = resolve_commit(repo)
    dest = _root() / "reports" / commit / job
    dest.parent.mkdir(parents=True, exist_ok=True)
    if dest.exists():
        shutil.rmtree(dest)
    shutil.copytree(source, dest, symlinks=True)
    print(f"ARTIFACT reports job={job} path={dest}")
    return dest


def _root() -> Path:
    raw = os.environ.get("FREECAD_ARTIFACT_ROOT", "").strip()
    if not raw:
        raise ArtifactError("FREECAD_ARTIFACT_ROOT is required")
    root = Path(raw)
    root.mkdir(parents=True, exist_ok=True)
    return root


def _repo(args: argparse.Namespace) -> Path:
    return Path(args.repo).resolve()


def _required(args: argparse.Namespace) -> list[str]:
    listing = required_test_binaries(Path(args.required_list))
    return ["bin/FreeCAD", "bin/FreeCADCmd", *listing]


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Publish or fetch a FreeCAD CI build artifact")
    sub = parser.add_subparsers(dest="command", required=True)
    common = argparse.ArgumentParser(add_help=False)
    common.add_argument("--repo", default=".")

    options = sub.add_parser("options", parents=[common])
    options.add_argument("--variant", required=True)

    ident = sub.add_parser("identity", parents=[common])
    ident.add_argument("--variant", required=True)

    published = sub.add_parser("publish", parents=[common])
    published.add_argument("--variant", required=True)
    published.add_argument("--build-dir", required=True)
    published.add_argument("--required-list", required=True)
    published.add_argument("--skip-debug-check", action="store_true")

    fetched = sub.add_parser("fetch", parents=[common])
    fetched.add_argument("--variant", required=True)
    fetched.add_argument("--dest", required=True)
    fetched.add_argument("--required-list", required=True)

    reports = sub.add_parser("save-reports", parents=[common])
    reports.add_argument("--job", required=True)
    reports.add_argument("--source", required=True)

    args = parser.parse_args(argv)
    try:
        if args.command == "options":
            print(" ".join(options_for(args.variant)))
            return 0
        if args.command == "identity":
            print(json.dumps(identity(_repo(args), args.variant), indent=2, sort_keys=True))
            return 0
        if args.command == "publish":
            publish(
                _repo(args),
                Path(args.build_dir),
                args.variant,
                _required(args),
                need_debug=not args.skip_debug_check,
            )
            return 0
        if args.command == "fetch":
            fetch(_repo(args), args.variant, Path(args.dest), _required(args))
            return 0
        save_reports(_repo(args), args.job, Path(args.source))
        return 0
    except ArtifactError as exc:
        print(f"FATAL: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())

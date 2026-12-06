#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Keep a CI build tree between pipelines so Ninja recompiles only what changed.

Every pipeline clones a fresh checkout, so every tracked file gets a new mtime.
Ninja then thinks every source is newer than its object and rebuilds the whole
tree. ``restore`` fixes that before CMake runs:

* a file whose blob matches the last build gets back the mtime it had then;
* a changed or new file gets the current time, which is newer than every output.

``save`` records the blob and mtime of every tracked file after the build.

Two files live inside the build tree:

``.ci-build-cache.json``
    The stamp. It is written only by ``save``, after the build step, and says
    which sources the tree was built from. The guard on the CI host treats a
    tree without a stamp as garbage and uses the stamp's mtime for LRU eviction.
``.ci-build-cache.pending.json``
    Written by ``restore``. ``save`` does nothing without it, so a save can
    only follow a restore of the same tree.

``restore`` deletes the stamp before it touches anything. A build that dies
part way therefore leaves a tree that the next pipeline rebuilds from scratch,
never one that claims to match its sources.

A branch without this script can build in the same tree and leave the stamp in
place. The stamp therefore holds a hash of Ninja's log, which every build
changes. A tree whose log no longer matches is rebuilt from scratch.

The tree is rebuilt from scratch when the key changes. The key covers the
variant, the checkout and build paths, the CI image, the compiler, the
configure options and the contents of the configure scripts. CMakeCache.txt
keeps old option values, so a tree is also rebuilt after ``--max-age-days``.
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
import time

SCHEMA = 1
STAMP = ".ci-build-cache.json"
PENDING = ".ci-build-cache.pending.json"
NINJA_LOG = ".ninja_log"
GITLINK = "160000"


class CacheError(Exception):
    pass


def _git(repo: Path, *args: str) -> bytes:
    proc = subprocess.run(
        ["git", "-C", str(repo), "-c", "safe.directory=*", *args],
        check=False,
        capture_output=True,
    )
    if proc.returncode != 0:
        raise CacheError(f"git {' '.join(args)} failed: {proc.stderr.decode(errors='replace').strip()}")
    return proc.stdout


def tracked_blobs(repo: Path) -> dict[str, str]:
    """Return {path: blob} for every tracked file, including submodule files."""
    out = _git(repo, "ls-files", "-z", "--stage", "--recurse-submodules")
    blobs: dict[str, str] = {}
    for record in out.split(b"\0"):
        if not record:
            continue
        meta, _, path = record.partition(b"\t")
        fields = meta.split()
        if len(fields) != 3 or not path:
            raise CacheError(f"unexpected git ls-files record {record!r}")
        mode, blob, stage = (field.decode() for field in fields)
        if mode == GITLINK or stage != "0":
            continue
        blobs[os.fsdecode(path)] = blob
    if not blobs:
        raise CacheError(f"git ls-files found no tracked files in {repo}")
    return blobs


def _compiler() -> str:
    explicit = os.environ.get("FREECAD_ARTIFACT_COMPILER")
    if explicit:
        return explicit
    try:
        proc = subprocess.run(["g++", "-dumpfullversion"], check=False, capture_output=True, text=True)
    except OSError:
        return "unknown"
    return f"g++ {proc.stdout.strip()}" if proc.returncode == 0 else "unknown"


def cache_key(repo: Path, build_dir: Path, variant: str, parts: list[str], files: list[Path]) -> str:
    digest = hashlib.sha256()

    def add(label: str, value: str) -> None:
        digest.update(f"{label}={len(value)}:{value}\n".encode())

    add("schema", str(SCHEMA))
    add("variant", variant)
    add("repo", str(repo))
    add("build_dir", str(build_dir))
    add("image", os.environ.get("FREECAD_CI_IMAGE", ""))
    add("compiler", _compiler())
    for part in parts:
        add("part", part)
    for path in files:
        full = path if path.is_absolute() else repo / path
        content = hashlib.sha256(full.read_bytes()).hexdigest() if full.is_file() else "missing"
        add(f"file:{path}", content)
    return digest.hexdigest()


def _read_json(path: Path) -> dict | None:
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None
    return data if isinstance(data, dict) else None


def _write_json(path: Path, data: dict) -> None:
    tmp = path.with_name(f"{path.name}.{os.getpid()}.tmp")
    tmp.write_text(json.dumps(data, separators=(",", ":"), sort_keys=True), encoding="utf-8")
    os.replace(tmp, path)


def _unlink(path: Path) -> None:
    try:
        path.unlink()
    except FileNotFoundError:
        pass


def _ninja_log_hash(build_dir: Path) -> str:
    try:
        return hashlib.sha256((build_dir / NINJA_LOG).read_bytes()).hexdigest()
    except FileNotFoundError:
        return "missing"


def _inside(child: Path, parent: Path) -> bool:
    return child != parent and parent in child.parents


def wipe(repo: Path, build_dir: Path) -> None:
    """Empty ``build_dir``. Only a directory below ``<repo>/build`` is wiped."""
    if not build_dir.exists():
        return
    if not _inside(build_dir, repo / "build"):
        if any(build_dir.iterdir()):
            raise CacheError(
                f"refusing to wipe {build_dir}: build caches must live below {repo / 'build'}"
            )
        return
    for child in build_dir.iterdir():
        if child.is_dir() and not child.is_symlink():
            shutil.rmtree(child)
        else:
            child.unlink()


def _reuse_reason(
    stamp: dict | None, key: str, ninja_log: str, now: float, max_age_days: float
) -> str | None:
    """Return why the tree cannot be reused, or None when it can."""
    if stamp is None:
        return "no stamp from a finished build"
    if stamp.get("schema") != SCHEMA:
        return "stamp schema changed"
    if stamp.get("key") != key:
        return "image, compiler, paths or configure options changed"
    if not isinstance(stamp.get("files"), dict):
        return "stamp has no file list"
    # Stamps saved before the log was recorded have no entry for it.
    if stamp.get("ninja_log", ninja_log) != ninja_log:
        return "another build used the tree after the stamp was saved"
    created = stamp.get("created")
    if not isinstance(created, (int, float)) or now - created > max_age_days * 86400:
        return f"tree is older than {max_age_days:g} days"
    return None


def restore(
    repo: Path,
    build_dir: Path,
    variant: str,
    parts: list[str],
    key_files: list[Path],
    *,
    max_age_days: float = 7.0,
) -> dict:
    repo = repo.resolve()
    build_dir = build_dir.resolve()
    label = f"build-cache[{variant}]"
    key = cache_key(repo, build_dir, variant, parts, key_files)
    stamp_path = build_dir / STAMP
    pending_path = build_dir / PENDING
    stamp = _read_json(stamp_path)
    # From here on the tree claims nothing until save() runs again.
    _unlink(stamp_path)
    _unlink(pending_path)
    now = time.time()
    reason = _reuse_reason(stamp, key, _ninja_log_hash(build_dir), now, max_age_days)
    current: dict[str, str] | None = None
    if reason is None:
        try:
            current = tracked_blobs(repo)
        except CacheError as exc:
            reason = str(exc)

    result = {"variant": variant, "reused": False, "unchanged": 0, "changed": 0}
    if reason is not None or current is None or stamp is None:
        print(f"{label}: full build in {build_dir}: {reason}")
        wipe(repo, build_dir)
        created = now
    else:
        recorded = stamp["files"]
        now_ns = time.time_ns()
        for path, blob in current.items():
            entry = recorded.get(path)
            if isinstance(entry, list) and len(entry) == 2 and entry[0] == blob:
                mtime_ns = int(entry[1])
                result["unchanged"] += 1
            else:
                mtime_ns = now_ns
                result["changed"] += 1
            try:
                os.utime(repo / path, ns=(mtime_ns, mtime_ns), follow_symlinks=False)
            except FileNotFoundError:
                pass
        result["reused"] = True
        created = stamp["created"]
        origin = stamp.get("commit") or "unknown commit"
        print(
            f"{label}: reusing {build_dir} (last built from {str(origin)[:12]}): "
            f"{result['unchanged']} files unchanged, {result['changed']} changed or new"
        )
    build_dir.mkdir(parents=True, exist_ok=True)
    _write_json(
        pending_path,
        {
            "schema": SCHEMA,
            "key": key,
            "variant": variant,
            "created": created,
            "commit": os.environ.get("CI_COMMIT_SHA", ""),
            "pipeline": os.environ.get("CI_PIPELINE_NUMBER", ""),
        },
    )
    return result


def check_owner(build_dir: Path) -> None:
    """Fail unless this pipeline was the last one to restore ``build_dir``."""
    pending = _read_json(build_dir.resolve() / PENDING)
    if pending is None:
        raise CacheError(f"{build_dir} was not prepared by a restore, or was built since")
    owner = pending.get("pipeline")
    current = os.environ.get("CI_PIPELINE_NUMBER", "")
    if owner != current:
        raise CacheError(
            f"pipeline {owner or '?'} took over {build_dir} after pipeline {current or '?'} "
            "configured it; run this pipeline again"
        )


def save(repo: Path, build_dir: Path) -> bool:
    repo = repo.resolve()
    build_dir = build_dir.resolve()
    pending_path = build_dir / PENDING
    pending = _read_json(pending_path)
    if pending is None or pending.get("schema") != SCHEMA:
        print(f"build-cache: no restore ran for {build_dir}; not saving")
        return False
    label = f"build-cache[{pending.get('variant', '?')}]"
    try:
        blobs = tracked_blobs(repo)
    except CacheError as exc:
        print(f"{label}: not saving: {exc}")
        return False
    files: dict[str, list] = {}
    for path, blob in blobs.items():
        try:
            files[path] = [blob, os.lstat(repo / path).st_mtime_ns]
        except FileNotFoundError:
            continue
    stamp = dict(pending)
    stamp["files"] = files
    stamp["ninja_log"] = _ninja_log_hash(build_dir)
    stamp["saved"] = time.time()
    _write_json(build_dir / STAMP, stamp)
    _unlink(pending_path)
    print(f"{label}: saved {len(files)} source mtimes for {build_dir}")
    return True


def _parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest="command", required=True)
    default_repo = Path(__file__).resolve().parents[2]

    rest = sub.add_parser("restore", help="prepare the tree and the checkout for an incremental build")
    rest.add_argument("--repo", type=Path, default=default_repo)
    rest.add_argument("--build-dir", type=Path, required=True)
    rest.add_argument("--variant", required=True)
    rest.add_argument("--key-part", action="append", default=[], help="text that must match the last build")
    rest.add_argument("--key-file", action="append", default=[], type=Path, help="file whose content must match")
    rest.add_argument("--max-age-days", type=float, default=float(os.environ.get("FREECAD_BUILD_CACHE_MAX_AGE_DAYS", "7")))

    sav = sub.add_parser("save", help="record the sources this tree was built from")
    sav.add_argument("--repo", type=Path, default=default_repo)
    sav.add_argument("--build-dir", type=Path, required=True)

    own = sub.add_parser("check-owner", help="fail if another pipeline prepared the tree since our restore")
    own.add_argument("--build-dir", type=Path, required=True)
    return parser


def main(argv: list[str] | None = None) -> int:
    args = _parser().parse_args(argv)
    try:
        if args.command == "restore":
            restore(
                args.repo,
                args.build_dir,
                args.variant,
                args.key_part,
                args.key_file,
                max_age_days=args.max_age_days,
            )
        elif args.command == "check-owner":
            check_owner(args.build_dir)
        else:
            save(args.repo, args.build_dir)
    except CacheError as exc:
        print(f"build-cache: FATAL: {exc}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

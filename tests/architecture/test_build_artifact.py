# SPDX-License-Identifier: LGPL-2.1-or-later
"""The CI artifact store rejects stale, damaged, and incomplete builds."""

from __future__ import annotations

import importlib.util
import os
from pathlib import Path
import subprocess
import tempfile
import threading
import unittest
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer

ROOT = Path(__file__).resolve().parents[2]
MODULE_PATH = ROOT / "ci/woodpecker/build_artifact.py"


def _load():
    spec = importlib.util.spec_from_file_location("build_artifact", MODULE_PATH)
    module = importlib.util.module_from_spec(spec)
    assert spec is not None and spec.loader is not None
    spec.loader.exec_module(module)
    return module


def _git(repo: Path, *args: str) -> str:
    proc = subprocess.run(
        ["git", "-C", str(repo), *args],
        check=True,
        capture_output=True,
        text=True,
    )
    return proc.stdout.strip()


def _init_repo(repo: Path) -> str:
    _git(repo, "init", "-q")
    _git(repo, "config", "user.email", "test@example.com")
    _git(repo, "config", "user.name", "Test")
    (repo / "README").write_text("base\n", encoding="utf-8")
    _git(repo, "add", "README")
    _git(repo, "commit", "-q", "-m", "base")
    coin = "a" * 40
    _git(repo, "update-index", "--add", "--cacheinfo", f"160000,{coin},src/3rdParty/coin")
    _git(repo, "commit", "-q", "-m", "coin")
    return _git(repo, "rev-parse", "HEAD")


def _binary(path: Path, payload: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(payload)
    path.chmod(0o755)


class BuildArtifactTests(unittest.TestCase):
    def setUp(self) -> None:
        self.mod = _load()
        self._old = {
            key: os.environ.get(key)
            for key in (
                "FREECAD_ARTIFACT_ROOT",
                "FREECAD_ARTIFACT_URL",
                "FREECAD_CI_IMAGE",
                "FREECAD_ARTIFACT_COMPILER",
                "CI_COMMIT_SHA",
                "FREECAD_ARTIFACT_KEEP",
                "FREECAD_ARTIFACT_ARCHIVE",
            )
        }
        os.environ["FREECAD_CI_IMAGE"] = "127.0.0.1:5001/freecad-ci-deps:test"
        os.environ["FREECAD_ARTIFACT_COMPILER"] = "g++ 13.2.0"
        os.environ.pop("FREECAD_ARTIFACT_URL", None)
        os.environ.pop("FREECAD_ARTIFACT_KEEP", None)
        os.environ.pop("FREECAD_ARTIFACT_ARCHIVE", None)

    def tearDown(self) -> None:
        for key, value in self._old.items():
            if value is None:
                os.environ.pop(key, None)
            else:
                os.environ[key] = value

    def _tree(self, build: Path, *, debug: bool = True) -> None:
        marker = b"\x7fELF .debug_info\n" if debug else b"\x7fELF stripped\n"
        _binary(build / "bin/FreeCAD", marker)
        _binary(build / "bin/FreeCADCmd", marker)
        _binary(build / "tests/App_tests_run", marker)
        _binary(build / "lib/libFreeCADApp.so", marker)
        (build / "Mod/Part/Init.py").parent.mkdir(parents=True, exist_ok=True)
        (build / "Mod/Part/Init.py").write_text("print('part')\n", encoding="utf-8")
        object_file = build / "src/App/CMakeFiles/App.dir/Document.cpp.o"
        object_file.parent.mkdir(parents=True, exist_ok=True)
        object_file.write_bytes(b"object")

    def test_publish_fetch_and_reject_damage_or_a_different_commit(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            repo = root / "repo"
            store = root / "store"
            build = root / "build"
            repo.mkdir()
            commit = _init_repo(repo)
            os.environ["CI_COMMIT_SHA"] = commit
            os.environ["FREECAD_ARTIFACT_ROOT"] = str(store)
            self._tree(build)
            listing = root / "bins.txt"
            listing.write_text("App_tests_run\n", encoding="utf-8")
            required = self.mod.required_test_binaries(listing)
            info = self.mod.publish(
                repo, build, "address", ["bin/FreeCAD", "bin/FreeCADCmd", *required]
            )
            object_names = [
                path.name
                for path in self.mod.iter_payload(build)
                if path.name.endswith(".o")
            ]
            self.assertEqual(object_names, [])
            dest = root / "use"
            self.mod.fetch(repo, "address", dest, ["bin/FreeCAD", "bin/FreeCADCmd", *required])
            self.assertTrue((dest / "bin/FreeCADCmd").is_file())
            self.assertFalse((dest / "src/App/CMakeFiles/App.dir/Document.cpp.o").exists())
            store_file = store / "builds" / info["id"] / "payload.tar.gz"
            before = store_file.read_bytes()
            self.mod.fetch(repo, "address", root / "use-again", ["bin/FreeCAD", "bin/FreeCADCmd", *required])
            self.assertEqual(store_file.read_bytes(), before)

            store_file.write_bytes(before + b"damaged")
            with self.assertRaises(self.mod.ArtifactError):
                self.mod.fetch(repo, "address", root / "damaged", ["bin/FreeCAD", "bin/FreeCADCmd", *required])
            store_file.write_bytes(before)

            ready = store / "builds" / info["id"] / "READY"
            ready.unlink()
            with self.assertRaises(self.mod.ArtifactError):
                self.mod.fetch(repo, "address", root / "partial", ["bin/FreeCAD", "bin/FreeCADCmd", *required])
            ready.write_text(info["id"] + "\n", encoding="utf-8")

            os.environ["CI_COMMIT_SHA"] = "b" * 40
            with self.assertRaises(self.mod.ArtifactError):
                self.mod.fetch(repo, "address", root / "stale", ["bin/FreeCAD", "bin/FreeCADCmd", *required])

            os.environ["CI_COMMIT_SHA"] = commit
            with self.assertRaises(self.mod.ArtifactError):
                self.mod.fetch(repo, "address", store / "builds" / "nested", ["bin/FreeCAD", "bin/FreeCADCmd", *required])

    def test_publish_prunes_only_the_oldest_artifacts_of_its_own_variant(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            repo = root / "repo"
            store = root / "store"
            build = root / "build"
            repo.mkdir()
            commits = {"1": _init_repo(repo)}
            for name in ("2", "3"):
                _git(repo, "commit", "-q", "--allow-empty", "-m", name)
                commits[name] = _git(repo, "rev-parse", "HEAD")
            os.environ["FREECAD_ARTIFACT_ROOT"] = str(store)
            os.environ["FREECAD_ARTIFACT_KEEP"] = "2"
            self._tree(build)
            listing = root / "bins.txt"
            listing.write_text("App_tests_run\n", encoding="utf-8")
            required = ["bin/FreeCAD", "bin/FreeCADCmd", *self.mod.required_test_binaries(listing)]
            ids = {}
            order = [("address", "1"), ("ubsan", "1"), ("address", "2"), ("address", "3")]
            for published_at, (variant, commit) in enumerate(order):
                os.environ["CI_COMMIT_SHA"] = commits[commit]
                info = self.mod.publish(repo, build, variant, required)
                ready = store / "builds" / info["id"] / "READY"
                os.utime(ready, (1000 + published_at, 1000 + published_at))
                ids[(variant, commit)] = info["id"]
            remaining = {path.name for path in (store / "builds").iterdir()}
            # The other commit's ubsan artifact survives; only the oldest address one goes.
            self.assertEqual(
                remaining,
                {ids[("ubsan", "1")], ids[("address", "2")], ids[("address", "3")]},
            )

    def _publish_series(self, root: Path, count: int) -> tuple[Path, dict[str, str], dict, list[str]]:
        """Publish address for ``count`` commits and ubsan for the first one."""
        repo = root / "repo"
        build = root / "build"
        repo.mkdir()
        commits = [_init_repo(repo)]
        for number in range(1, count):
            _git(repo, "commit", "-q", "--allow-empty", "-m", str(number))
            commits.append(_git(repo, "rev-parse", "HEAD"))
        self._tree(build)
        listing = root / "bins.txt"
        listing.write_text("App_tests_run\n", encoding="utf-8")
        required = ["bin/FreeCAD", "bin/FreeCADCmd", *self.mod.required_test_binaries(listing)]
        store = Path(os.environ["FREECAD_ARTIFACT_ROOT"])
        order = [("ubsan", 0)] + [("address", number) for number in range(count)]
        ids = {}
        for published_at, (variant, number) in enumerate(order):
            os.environ["CI_COMMIT_SHA"] = commits[number]
            info = self.mod.publish(repo, build, variant, required)
            os.utime(store / "builds" / info["id"] / "READY", (1000 + published_at, 1000 + published_at))
            ids[f"{variant}{number}"] = info["id"]
        return repo, ids, commits, required

    def test_with_an_archive_only_the_newest_artifact_stays_in_the_store(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            store = root / "nvme-store"
            archive = root / "hdd-archive"
            archive.mkdir()
            os.environ["FREECAD_ARTIFACT_ROOT"] = str(store)
            os.environ["FREECAD_ARTIFACT_ARCHIVE"] = str(archive)
            repo, ids, commits, required = self._publish_series(root, 5)
            self.assertEqual({p.name for p in (store / "builds").iterdir()}, {ids["ubsan0"], ids["address4"]})
            # The archive holds the rest of the four kept per variant; the oldest is gone.
            self.assertEqual(
                {p.name for p in (archive / "builds").iterdir()},
                {ids["address1"], ids["address2"], ids["address3"]},
            )
            self.assertEqual(list((archive / "staging").iterdir()), [])

            os.environ["CI_COMMIT_SHA"] = commits[2]
            dest = root / "use-archived"
            self.mod.fetch(repo, "address", dest, required)
            self.assertTrue((dest / "tests/App_tests_run").is_file())
            with self.assertRaises(self.mod.ArtifactError):
                self.mod.fetch(repo, "address", archive / "builds" / "nested", required)
            os.environ["CI_COMMIT_SHA"] = commits[0]
            with self.assertRaises(self.mod.ArtifactError):
                self.mod.fetch(repo, "address", root / "dropped", required)

    def test_an_unmounted_archive_is_not_created_and_the_store_keeps_four(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            store = root / "store"
            missing = root / "not-mounted"
            os.environ["FREECAD_ARTIFACT_ROOT"] = str(store)
            os.environ["FREECAD_ARTIFACT_ARCHIVE"] = str(missing)
            _repo, ids, _commits, _required = self._publish_series(root, 5)
            self.assertFalse(missing.exists())
            self.assertEqual(
                {p.name for p in (store / "builds").iterdir()},
                {ids["ubsan0"], ids["address1"], ids["address2"], ids["address3"], ids["address4"]},
            )

    def test_stripped_binary_and_http_fetch_from_another_root(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            repo = root / "repo"
            store = root / "store"
            repo.mkdir()
            commit = _init_repo(repo)
            os.environ["CI_COMMIT_SHA"] = commit
            os.environ["FREECAD_ARTIFACT_ROOT"] = str(store)
            build = root / "build"
            self._tree(build, debug=False)
            with self.assertRaises(self.mod.ArtifactError):
                self.mod.publish(repo, build, "debug", ["bin/FreeCAD", "bin/FreeCADCmd", "tests/App_tests_run"])

            self._tree(build, debug=True)
            info = self.mod.publish(repo, build, "debug", ["bin/FreeCAD", "bin/FreeCADCmd", "tests/App_tests_run"])

            class Handler(SimpleHTTPRequestHandler):
                def __init__(self, *args, **kwargs):
                    super().__init__(*args, directory=str(store), **kwargs)

                def log_message(self, _format: str, *_args) -> None:
                    return

            server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
            thread = threading.Thread(target=server.serve_forever, daemon=True)
            thread.start()
            try:
                empty = root / "empty-store"
                empty.mkdir()
                os.environ["FREECAD_ARTIFACT_ROOT"] = str(empty)
                os.environ["FREECAD_ARTIFACT_URL"] = f"http://127.0.0.1:{server.server_port}"
                # SimpleHTTPRequestHandler serves its cwd unless directory is set
                # on the handler class via the Python 3.7+ directory attribute.
                dest = root / "remote"
                self.mod.fetch(repo, "debug", dest, ["bin/FreeCAD", "bin/FreeCADCmd", "tests/App_tests_run"])
                self.assertEqual((dest / "tests/App_tests_run").read_bytes()[:4], b"\x7fELF")
                self.assertFalse((empty / "builds" / info["id"]).exists())
            finally:
                server.shutdown()


if __name__ == "__main__":
    unittest.main()

# SPDX-License-Identifier: LGPL-2.1-or-later
"""A persistent CI build tree is reused only for the sources it was built from."""

from __future__ import annotations

import contextlib
import importlib.util
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import time
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
MODULE_PATH = ROOT / "ci/woodpecker/build_cache.py"


def _load():
    spec = importlib.util.spec_from_file_location("build_cache", MODULE_PATH)
    module = importlib.util.module_from_spec(spec)
    assert spec is not None and spec.loader is not None
    spec.loader.exec_module(module)
    return module


def _git(repo: Path, *args: str) -> str:
    proc = subprocess.run(["git", "-C", str(repo), *args], check=True, capture_output=True, text=True)
    return proc.stdout.strip()


def _commit_all(repo: Path, message: str) -> None:
    _git(repo, "add", "-A")
    _git(repo, "commit", "-q", "-m", message)


def _init(repo: Path, files: dict[str, str]) -> None:
    repo.mkdir(parents=True, exist_ok=True)
    _git(repo, "init", "-q")
    _git(repo, "config", "user.email", "test@example.com")
    _git(repo, "config", "user.name", "Test")
    for name, text in files.items():
        (repo / name).parent.mkdir(parents=True, exist_ok=True)
        (repo / name).write_text(text, encoding="utf-8")
    (repo / ".gitignore").write_text("/build/\n", encoding="utf-8")
    _commit_all(repo, "base")


def _quiet(func, *args, **kwargs):
    with contextlib.redirect_stdout(io.StringIO()):
        return func(*args, **kwargs)


class BuildCacheTests(unittest.TestCase):
    def setUp(self) -> None:
        self.mod = _load()
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.repo = self.root / "repo"
        _init(self.repo, {"a.c": "int a;\n", "b.c": "int b;\n", "lib/c.h": "#define C 1\n"})
        self.build = self.repo / "build" / "address"
        self._old_image = os.environ.get("FREECAD_CI_IMAGE")
        os.environ["FREECAD_CI_IMAGE"] = "registry/freecad-ci-deps:one"

    def tearDown(self) -> None:
        if self._old_image is None:
            os.environ.pop("FREECAD_CI_IMAGE", None)
        else:
            os.environ["FREECAD_CI_IMAGE"] = self._old_image
        self.tmp.cleanup()

    def restore(self, *parts: str, **kwargs) -> dict:
        return _quiet(self.mod.restore, self.repo, self.build, "address", list(parts) or ["opts"], [], **kwargs)

    def save(self) -> bool:
        return _quiet(self.mod.save, self.repo, self.build)

    def _set_mtime(self, name: str, seconds: int) -> None:
        os.utime(self.repo / name, ns=(seconds * 10**9, seconds * 10**9))

    def test_tree_without_a_stamp_is_wiped_and_save_records_every_tracked_file(self) -> None:
        (self.build / "old.o").parent.mkdir(parents=True)
        (self.build / "old.o").write_text("stale", encoding="utf-8")
        result = self.restore()
        self.assertFalse(result["reused"])
        self.assertFalse((self.build / "old.o").exists())
        self.assertFalse((self.build / self.mod.STAMP).exists())
        self.assertTrue(self.save())
        stamp = json.loads((self.build / self.mod.STAMP).read_text(encoding="utf-8"))
        self.assertEqual(set(stamp["files"]), {".gitignore", "a.c", "b.c", "lib/c.h"})
        self.assertFalse((self.build / self.mod.PENDING).exists())

    def test_unchanged_files_get_their_old_mtime_back_and_changed_files_the_current_time(self) -> None:
        self.restore()
        for name in ("a.c", "b.c", "lib/c.h"):
            self._set_mtime(name, 1_000_000)
        self.save()
        (self.build / "a.c.o").write_text("object", encoding="utf-8")

        # The next pipeline: a fresh checkout with new mtimes and one edited file.
        (self.repo / "b.c").write_text("int b = 2;\n", encoding="utf-8")
        _commit_all(self.repo, "edit b")
        (self.repo / "new.c").write_text("int n;\n", encoding="utf-8")
        _commit_all(self.repo, "add new")
        for name in ("a.c", "b.c", "lib/c.h", "new.c"):
            self._set_mtime(name, 2_000_000)

        before = time.time_ns()
        result = self.restore()
        self.assertTrue(result["reused"])
        self.assertEqual((result["unchanged"], result["changed"]), (3, 2))
        self.assertTrue((self.build / "a.c.o").exists())
        self.assertEqual((self.repo / "a.c").stat().st_mtime_ns, 1_000_000 * 10**9)
        self.assertEqual((self.repo / "lib/c.h").stat().st_mtime_ns, 1_000_000 * 10**9)
        self.assertGreaterEqual((self.repo / "b.c").stat().st_mtime_ns, before)
        self.assertGreaterEqual((self.repo / "new.c").stat().st_mtime_ns, before)

    def test_restore_invalidates_the_stamp_until_the_build_saves_again(self) -> None:
        self.restore()
        self.save()
        self.restore()
        self.assertFalse((self.build / self.mod.STAMP).exists())
        # The build died before save: the next pipeline starts from scratch.
        (self.build / "half.o").write_text("partial", encoding="utf-8")
        self.assertFalse(self.restore()["reused"])
        self.assertFalse((self.build / "half.o").exists())

    def test_changed_options_image_or_key_file_force_a_full_build(self) -> None:
        self.restore("opts-1")
        self.save()
        self.assertFalse(self.restore("opts-2")["reused"])
        self.save()
        os.environ["FREECAD_CI_IMAGE"] = "registry/freecad-ci-deps:two"
        self.assertFalse(self.restore("opts-2")["reused"])
        self.save()
        self.assertTrue(self.restore("opts-2")["reused"])
        self.save()

        key_file = Path("lib/c.h")
        _quiet(self.mod.restore, self.repo, self.build, "address", ["opts-2"], [key_file])
        self.save()
        (self.repo / "lib/c.h").write_text("#define C 2\n", encoding="utf-8")
        result = _quiet(self.mod.restore, self.repo, self.build, "address", ["opts-2"], [key_file])
        self.assertFalse(result["reused"])

    def test_old_trees_are_rebuilt_so_cmake_cache_drift_stays_bounded(self) -> None:
        self.restore()
        self.save()
        stamp_path = self.build / self.mod.STAMP
        stamp = json.loads(stamp_path.read_text(encoding="utf-8"))
        stamp["created"] -= 8 * 86400
        stamp_path.write_text(json.dumps(stamp), encoding="utf-8")
        self.assertFalse(self.restore(max_age_days=7)["reused"])

    def test_a_build_by_a_branch_without_the_cache_invalidates_the_stamp(self) -> None:
        log = self.build / ".ninja_log"
        self.restore()
        log.write_text("# ninja log v5\n", encoding="utf-8")
        self.save()
        self.assertTrue(self.restore()["reused"])
        self.save()

        log.write_text("# ninja log v5\n0\t1\t2\ta.o\tff\n", encoding="utf-8")
        (self.build / "a.o").write_text("object of another branch", encoding="utf-8")
        self.assertFalse(self.restore()["reused"])
        self.assertFalse((self.build / "a.o").exists())

    def test_a_stamp_without_a_log_hash_is_still_accepted(self) -> None:
        self.restore()
        self.save()
        stamp_path = self.build / self.mod.STAMP
        stamp = json.loads(stamp_path.read_text(encoding="utf-8"))
        del stamp["ninja_log"]
        stamp_path.write_text(json.dumps(stamp), encoding="utf-8")
        self.assertTrue(self.restore()["reused"])

    def test_only_the_pipeline_that_restored_the_tree_may_build_it(self) -> None:
        with self.assertRaisesRegex(self.mod.CacheError, "not prepared"):
            self.mod.check_owner(self.build)
        command = ["check-owner", "--build-dir", str(self.build)]
        with mock.patch.dict(os.environ, {"CI_PIPELINE_NUMBER": "7"}):
            self.restore()
            self.assertEqual(self.mod.main(command), 0)
        with mock.patch.dict(os.environ, {"CI_PIPELINE_NUMBER": "8"}):
            with self.assertRaisesRegex(self.mod.CacheError, "pipeline 7 took over"):
                self.mod.check_owner(self.build)
            with contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(self.mod.main(command), 2)

    def test_save_without_restore_writes_nothing(self) -> None:
        self.build.mkdir(parents=True)
        self.assertFalse(self.save())
        self.assertFalse((self.build / self.mod.STAMP).exists())

    def test_never_wipes_a_directory_outside_the_build_slot(self) -> None:
        outside = self.root / "elsewhere"
        outside.mkdir()
        (outside / "keep.txt").write_text("mine", encoding="utf-8")
        with self.assertRaises(self.mod.CacheError):
            _quiet(self.mod.restore, self.repo, outside, "address", ["opts"], [])
        self.assertTrue((outside / "keep.txt").exists())


class BuildJobsTests(unittest.TestCase):
    """The compile job count follows the container's memory limit, not the host's."""

    def cap(self, requested: int, cgroup: dict[str, str] | None) -> int:
        with tempfile.TemporaryDirectory() as tmp:
            env = dict(os.environ, FREECAD_CGROUP_DIR=tmp, FREECAD_BUILD_JOB_KB="1000000")
            for name, text in (cgroup or {}).items():
                Path(tmp, name).write_text(text + "\n", encoding="utf-8")
            proc = subprocess.run(
                ["sh", "-c", '. "$1"; cap_build_jobs "$2"', "sh", str(ROOT / "ci/woodpecker/build-jobs.sh"), str(requested)],
                env=env,
                check=True,
                capture_output=True,
                text=True,
            )
        return int(proc.stdout.strip())

    def test_cgroup_limit_caps_the_job_count(self) -> None:
        gib = 1024**3
        # 8 GiB limit with 2 GiB in use leaves 6 GiB, about 6 jobs of 1 GB.
        self.assertEqual(self.cap(16, {"memory.max": str(8 * gib), "memory.current": str(2 * gib)}), 6)

    def test_a_full_cgroup_still_runs_one_job(self) -> None:
        self.assertEqual(self.cap(16, {"memory.max": "1000", "memory.current": "1000"}), 1)

    def test_an_unlimited_cgroup_never_raises_the_request(self) -> None:
        self.assertLessEqual(self.cap(2, {"memory.max": "max"}), 2)
        self.assertGreaterEqual(self.cap(2, {"memory.max": "max"}), 1)


@unittest.skipUnless(
    shutil.which("ninja") and shutil.which("cmake") and shutil.which("cc"),
    "needs cmake, ninja and a C compiler",
)
class NinjaRebuildTests(unittest.TestCase):
    """A fresh clone plus restore makes Ninja recompile only the edited file."""

    def _run(self, *args: str, cwd: Path) -> str:
        proc = subprocess.run(list(args), cwd=cwd, check=True, capture_output=True, text=True)
        return proc.stdout

    def _planned_compiles(self, build: Path) -> int:
        # A dry run stops after the regeneration step when build.ninja is
        # stale, so CMake has to run first, as it does in the pipeline.
        self._run("cmake", str(build), cwd=build)
        plan = self._run("ninja", "-C", str(build), "-n", cwd=build)
        return sum("Building C object" in line for line in plan.splitlines())

    def test_only_the_changed_translation_unit_is_rebuilt(self) -> None:
        mod = _load()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            origin = root / "origin"
            _init(
                origin,
                {
                    "CMakeLists.txt": "cmake_minimum_required(VERSION 3.16)\nproject(t C)\n"
                    "add_executable(t main.c one.c two.c)\n",
                    "main.c": "int one(void); int two(void);\nint main(void) { return one() + two(); }\n",
                    "one.c": "int one(void) { return 0; }\n",
                    "two.c": "int two(void) { return 0; }\n",
                },
            )
            ws = root / "ws"
            build = ws / "build" / "debug"
            kept = root / "slot"

            def fresh_clone() -> None:
                if (ws / "build").exists():
                    shutil.move(str(ws / "build"), str(kept))
                shutil.rmtree(ws, ignore_errors=True)
                subprocess.run(["git", "clone", "-q", str(origin), str(ws)], check=True)
                if kept.exists():
                    shutil.move(str(kept), str(ws / "build"))

            def pipeline() -> int:
                _quiet(mod.restore, ws, build, "debug", ["-G Ninja"], [])
                self._run("cmake", "-S", str(ws), "-B", str(build), "-G", "Ninja", cwd=ws)
                planned = self._planned_compiles(build)
                self._run("ninja", "-C", str(build), cwd=ws)
                _quiet(mod.save, ws, build)
                return planned

            fresh_clone()
            self.assertEqual(pipeline(), 3)

            (origin / "two.c").write_text("int two(void) { return 2; }\n", encoding="utf-8")
            _commit_all(origin, "edit two")
            fresh_clone()
            # Without restore every source is newer than its object.
            self.assertEqual(self._planned_compiles(build), 3)
            fresh_clone()
            self.assertEqual(pipeline(), 1)

            fresh_clone()
            self.assertEqual(pipeline(), 0)


if __name__ == "__main__":
    unittest.main()

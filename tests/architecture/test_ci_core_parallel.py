# SPDX-License-Identifier: LGPL-2.1-or-later
"""Regression tests for independent native-core shard execution (no FreeCAD)."""

from pathlib import Path
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SHELL_RUNNER = ROOT / "ci/woodpecker/freecad-mcp-freecad-tests.sh"


class ShellRunnerTests(unittest.TestCase):
    def workspace(self, directory):
        root = Path(directory)
        (root / "build/debug/bin").mkdir(parents=True)
        (root / "ci/woodpecker").mkdir(parents=True)
        (root / "tools/mcp/freecad-mcp").mkdir(parents=True)
        addon = root / "tools/mcp/freecad-mcp/addon/FreeCADMCP/Init.py"
        addon.parent.mkdir(parents=True)
        addon.write_text("# private addon fixture\n")
        for name in ("mcp-coin-gate.sh", "ci_coin_error_gate.py", "coin_errors.py", "coin_observer.py"):
            (root / "ci/woodpecker" / name).symlink_to(ROOT / "ci/woodpecker" / name)
        (root / "bin").mkdir()
        (root / "ci/woodpecker/freecad-mcp-core-shards.py").write_text(
            "#!/usr/bin/env python3\nprint('tests/native/test_native_example.py')\n"
        )
        (root / "bin/pip").write_text("#!/bin/sh\nexit 0\n")
        (root / "bin/pip").chmod(0o755)
        freecad = root / "build/debug/bin/FreeCADCmd"
        freecad.write_text(
            "#!/bin/sh\n"
            "sleep 1\n"
            ": > \"$FREECAD_CI_COIN_ERRORS.active\"\n"
            "printf '0' > \"ci_rc_${MARKER}.txt\"\n"
            "printf '<testsuite tests=\"1\"><testcase/></testsuite>' > \"results_${MARKER}.xml\"\n"
            "exit 0\n"
        )
        freecad.chmod(0o755)
        return root

    def spawn_shell(self, root, run_id, shard):
        env = os.environ.copy()
        env.update(PATH=f"{root / 'bin'}:{env['PATH']}", CI_WORKSPACE=str(root),
                   MARKER="core", CORE_SHARD=shard, TEST_RUN_ID=run_id)
        return subprocess.Popen(["sh", str(SHELL_RUNNER)], cwd=root, env=env,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)

    def test_parallel_shell_runs_keep_outputs_separate(self):
        with tempfile.TemporaryDirectory() as temp:
            root = self.workspace(temp)
            first = self.spawn_shell(root, "collab", "collab")
            second = self.spawn_shell(root, "sketch", "sketch")
            first_out, first_err = first.communicate(timeout=30)
            second_out, second_err = second.communicate(timeout=30)
            self.assertEqual(first.returncode, 0, first_out + first_err)
            self.assertEqual(second.returncode, 0, second_out + second_err)
            package = root / "tools/mcp/freecad-mcp"
            self.assertEqual((package / "ci_rc_collab.txt").read_text(), "0")
            self.assertEqual((package / "ci_rc_sketch.txt").read_text(), "0")
            self.assertTrue((package / "results_collab.xml").is_file())
            self.assertTrue((package / "results_sketch.xml").is_file())
            self.assertFalse((package / "ci_rc_core.txt").exists())
            self.assertEqual(list(root.glob(".mcp-core-*")), [])

    def test_shell_rejects_unsafe_run_id_before_running(self):
        with tempfile.TemporaryDirectory() as temp:
            root = self.workspace(temp)
            package = root / "tools/mcp/freecad-mcp"
            original = sorted(path.relative_to(package) for path in package.rglob("*"))
            env = os.environ.copy()
            env.update(PATH=f"{root / 'bin'}:{env['PATH']}", CI_WORKSPACE=str(root),
                       MARKER="core", TEST_RUN_ID="../outside")
            env.pop("CORE_SHARD", None)
            result = subprocess.run(["sh", str(SHELL_RUNNER)], cwd=root, env=env,
                                    capture_output=True, text=True, check=False)
            self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
            self.assertEqual(sorted(path.relative_to(package) for path in package.rglob("*")), original)


if __name__ == "__main__":
    unittest.main()

# SPDX-License-Identifier: LGPL-2.1-or-later
"""Offline tests for live-GUI shard partitioning and its CLI."""

from __future__ import annotations

import importlib.util
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

SCRIPT = Path(__file__).with_name("freecad-mcp-live-gui-shards.py")


def load():
    spec = importlib.util.spec_from_file_location("freecad_mcp_live_gui_shards_edges", SCRIPT)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def fill(root: Path, sizes: dict[str, int]) -> None:
    live = root / "tests" / "live_gui"
    live.mkdir(parents=True)
    for name, size in sizes.items():
        (live / name).write_bytes(b"x" * size)


class LiveGuiShardTests(unittest.TestCase):
    def setUp(self):
        self.mod = load()

    def test_discovery_rejects_a_missing_or_empty_directory(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            with self.assertRaises(SystemExit):
                self.mod.discover_live_gui_files(root)
            fill(root, {})
            with self.assertRaises(SystemExit):
                self.mod.discover_live_gui_files(root)

    def test_partition_rejects_bad_shard_counts_and_balances_by_size(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            fill(root, {"test_a.py": 10, "test_b.py": 40, "test_c.py": 10})
            with self.assertRaises(SystemExit):
                self.mod.partition_files(root, 0)
            with self.assertRaises(SystemExit):
                self.mod.partition_files(root, 4)
            buckets = self.mod.partition_files(root, 2)
            self.assertEqual(len(buckets), 2)
            self.assertEqual({path.name for bucket in buckets for path in bucket}, {"test_a.py", "test_b.py", "test_c.py"})
            heavy = [path.name for path in buckets[0]]
            self.assertIn("test_b.py", heavy)
            self.assertEqual(self.mod.partition_files(root, 1), [sorted(root.joinpath("tests/live_gui").glob("test_*.py"))])

    def test_check_ignore_and_list_modes(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            fill(root, {"test_a.py": 3, "test_b.py": 9})
            self.assertEqual(self.mod.main(["--root", str(root), "--check", "--total", "2"]), 0)
            self.assertEqual(self.mod.main(["--root", str(root), "--shard", "1", "--total", "2"]), 0)
            self.assertEqual(
                self.mod.main(["--root", str(root), "--shard", "2", "--total", "2", "--ignore-args"]),
                0,
            )
            with self.assertRaises(SystemExit):
                self.mod.main(["--root", str(root), "--total", "2"])
            with self.assertRaises(SystemExit):
                self.mod.main(["--root", str(root), "--shard", "0", "--total", "2"])
            with self.assertRaises(SystemExit):
                self.mod.main(["--root", str(root), "--shard", "3", "--total", "2"])

    def test_check_fails_closed_on_an_empty_or_overlapping_shard(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            fill(root, {"test_a.py": 1, "test_b.py": 1})
            shared = root / "tests" / "live_gui" / "test_a.py"
            with mock.patch.object(self.mod, "partition_files", return_value=[[shared], []]):
                self.assertEqual(self.mod.main(["--root", str(root), "--check", "--total", "2"]), 1)
            with mock.patch.object(self.mod, "partition_files", return_value=[[shared], [shared]]):
                self.assertEqual(self.mod.main(["--root", str(root), "--check", "--total", "2"]), 1)

    def test_program_entry_point(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            fill(root, {"test_a.py": 4, "test_b.py": 8})
            result = subprocess.run(
                [sys.executable, str(SCRIPT), "--root", str(root), "--check", "--total", "2"],
                capture_output=True,
                text=True,
                check=False,
                env=dict(os.environ, PYTHONDONTWRITEBYTECODE="1"),
            )
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("total: 2 files", result.stdout)

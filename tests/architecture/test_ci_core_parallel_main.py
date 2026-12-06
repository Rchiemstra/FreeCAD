# SPDX-License-Identifier: LGPL-2.1-or-later
"""Execute the core-parallel test module as a program so its main guard runs."""

import os
from pathlib import Path
import subprocess
import sys
import unittest

SCRIPT = Path(__file__).with_name("test_ci_core_parallel.py")


class CoreParallelMainTests(unittest.TestCase):
    def test_module_main_guard_runs_the_suite(self):
        env = os.environ.copy()
        env["PYTHONDONTWRITEBYTECODE"] = "1"
        result = subprocess.run(
            [sys.executable, str(SCRIPT)],
            env=env,
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("OK", result.stderr + result.stdout)

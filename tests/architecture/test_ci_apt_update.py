# SPDX-License-Identifier: LGPL-2.1-or-later
"""One failing package list must not stop a CI step before its install."""

from pathlib import Path
import subprocess
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parents[2] / "ci/woodpecker/apt-update.sh"

# The step scripts run under "set -e": update the lists, then install.
STEP = """
set -e
. "$SCRIPT_UNDER_TEST"
apt_update
apt-get install
echo "step continues"
"""

STAND_INS = {
    "id": 'echo "$FAKE_UID"',
    "timeout": "exit 0",
    "apt-get": """echo "apt-get $1"
case "$1" in
  update) exit "$UPDATE_RESULT" ;;
  install) exit "$INSTALL_RESULT" ;;
esac""",
}


class AptUpdateTests(unittest.TestCase):
    def run_step(self, update=0, install=0, uid=0):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            (root / "etc/apt/apt.conf.d").mkdir(parents=True)
            for name, body in STAND_INS.items():
                program = root / "bin" / name
                program.parent.mkdir(exist_ok=True)
                program.write_text(f"#!/bin/sh\n{body}\n")
                program.chmod(0o755)
            script = root / "apt-update.sh"
            # Keep the settings file of the script inside the test directory.
            script.write_text(SCRIPT.read_text().replace("/etc/apt/", f"{root}/etc/apt/"))
            return subprocess.run(
                ["sh", "-c", STEP],
                env={
                    "PATH": f"{root}/bin:/usr/bin:/bin",
                    "FAKE_UID": str(uid),
                    "UPDATE_RESULT": str(update),
                    "INSTALL_RESULT": str(install),
                    "SCRIPT_UNDER_TEST": str(script),
                },
                capture_output=True,
                text=True,
                timeout=30,
            )

    def test_good_update_is_quiet(self):
        result = self.run_step()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("step continues", result.stdout)
        self.assertEqual(result.stderr, "")

    def test_failing_list_still_reaches_the_install(self):
        result = self.run_step(update=100)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("apt-get install\nstep continues", result.stdout)
        self.assertIn("apt-get update reported errors", result.stderr)

    def test_missing_package_still_stops_the_step(self):
        result = self.run_step(update=100, install=100)
        self.assertEqual(result.returncode, 100)
        self.assertNotIn("step continues", result.stdout)

    def test_update_without_root_still_stops_the_step(self):
        result = self.run_step(uid=1000)
        self.assertEqual(result.returncode, 1)
        self.assertIn("needs root", result.stderr)
        self.assertNotIn("apt-get", result.stdout)

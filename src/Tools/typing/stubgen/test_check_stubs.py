# SPDX-License-Identifier: LGPL-2.1-or-later

import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


@unittest.skipUnless(os.name == "posix" and shutil.which("bash"), "requires POSIX Bash")
class CheckStubsTests(unittest.TestCase):
    def test_runs_both_checks_and_propagates_failures(self):
        script = Path(__file__).resolve().parents[1] / "check-stubs.sh"
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            log = path / "calls"
            python = path / "python3"
            python.write_text(
                '#!/bin/sh\n'
                'printf "%s\\n" "$*" >> "$CALL_LOG"\n'
                'case "$1" in\n'
                '    -m) exit "$UNIT_STATUS" ;;\n'
                '    *) exit "$CHECK_STATUS" ;;\n'
                'esac\n',
                encoding="utf-8",
            )
            python.chmod(0o755)
            for unit_status, check_status, expected in ((0, 0, 0), (3, 0, 3), (3, 4, 4)):
                with self.subTest(unit_status=unit_status, check_status=check_status):
                    log.write_text("", encoding="utf-8")
                    env = {
                        **os.environ,
                        "PATH": f"{path}{os.pathsep}{os.environ['PATH']}",
                        "CALL_LOG": str(log),
                        "UNIT_STATUS": str(unit_status),
                        "CHECK_STATUS": str(check_status),
                    }
                    result = subprocess.run(["bash", str(script)], env=env, check=False)
                    self.assertEqual(expected, result.returncode)
                    self.assertEqual(
                        [
                            "-m unittest discover -s src/Tools/typing/stubgen -t src/Tools/typing",
                            "src/Tools/typing/generate_stubs.py check --root . "
                            "--out-dir src/Tools/typing/generated",
                        ],
                        log.read_text(encoding="utf-8").splitlines(),
                    )

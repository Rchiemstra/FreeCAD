# SPDX-License-Identifier: LGPL-2.1-or-later
"""Regression controls for visible, captured, capped, and deleted native logs."""

import os
import io
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

CI = Path(__file__).resolve().parent
sys.path.insert(0, str(CI))
import coin_errors
import coin_observer


class CoinErrorTests(unittest.TestCase):
    def test_pipe_protocol_and_stream_boundaries(self):
        with tempfile.TemporaryDirectory() as temporary:
            marker = Path(temporary) / "errors.log"
            observer = coin_observer.OutputObserver(marker)
            observer.observe("Coin error")
            observer.observe("s are mentioned here\n")
            observer.observe("", final=True)
            self.assertFalse(marker.exists())
            for prefix in ("Coin error", "Coin read error"):
                observer = coin_observer.OutputObserver(marker)
                observer.observe(prefix + "\n")
                observer.observe("x" * 128)
                observer.observe("", final=True)
                self.assertIn(prefix, marker.read_text())
            for method in ("read", "read1", "readinto", "readinto1", "readlines", "iteration"):
                observer = coin_observer.OutputObserver(marker)
                with coin_observer.ObservedPipe(io.BytesIO(b"Coin error: streamed\n"), observer) as pipe:
                    self.assertFalse(pipe.closed)
                    if method in {"readinto", "readinto1"}:
                        buffer = bytearray(100)
                        self.assertGreater(getattr(pipe, method)(buffer), 0)
                        self.assertEqual(getattr(pipe, method)(buffer), 0)
                    elif method in {"iteration", "readlines"}:
                        lines = list(pipe) if method == "iteration" else pipe.readlines()
                        self.assertEqual(lines, [b"Coin error: streamed\n"])
                    else:
                        self.assertIn(b"Coin error", getattr(pipe, method)())
                        self.assertEqual(getattr(pipe, method)(), b"")
                self.assertIn("Coin error: streamed", marker.read_text())
            with mock.patch.object(subprocess, "Popen", subprocess.Popen):
                coin_observer.install(marker)
                self.assertEqual(subprocess.run(Path("/usr/bin/true")).returncode, 0)
                directory = Path(temporary) / "quote's path"
                directory.mkdir()
                (directory / "true").symlink_to("/usr/bin/true")
                self.assertEqual(subprocess.run(directory / "true").returncode, 0)
                self.assertEqual(subprocess.run("true", shell=True).returncode, 0)
                self.assertNotEqual(subprocess.run("'", shell=True, capture_output=True).returncode, 0)
    def test_only_runtime_and_read_errors_fail(self):
        for text in ("", "Coin warning: known warning", "Coin errors are mentioned here"):
            coin_errors.require_clean(text)
        for text in ("Coin error: bad child", "prefixCoin read error: corrupt scene"):
            with self.assertRaisesRegex(ValueError, "Coin error is never allowed"):
                coin_errors.require_clean(text)

    def test_cli_checks_all_gui_logs_and_fails_closed(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            self.assertEqual(coin_errors.main([]), 1)
            self.assertEqual(coin_errors.main([str(root / "absent")]), 1)
            self.assertEqual(coin_errors.main(["--gui-logs", str(root)]), 1)
            directory = root / "live_gui0"
            directory.mkdir()
            launcher = directory / "freecad_output.log"
            native = directory / "freecad.log"
            launcher.write_text("clean\n")
            self.assertEqual(coin_errors.main(["--gui-logs", str(root)]), 1)
            native.write_text("Coin warning: known warning\n")
            self.assertEqual(coin_errors.main(["--gui-logs", str(root)]), 0)
            native.write_text("Coin error: just one\n")
            self.assertEqual(coin_errors.main(["--gui-logs", str(root)]), 1)
            result = subprocess.run([sys.executable, str(CI / "coin_errors.py"), str(native)],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 1)
            self.assertIn("Coin error: just one", result.stderr)

    def test_native_children_are_observed_before_output_cap_and_deletion(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            executable = root / "FreeCADCmd"
            executable.write_text(
                f"#!{sys.executable}\nimport os\n"
                "os.write(1, b'x' * (2 * 1024 * 1024))\n"
                "os.write(1, b'Coin error: after cap\\n')\n"
            )
            executable.chmod(0o755)
            marker = root / "errors.log"
            with mock.patch.object(subprocess, "Popen", subprocess.Popen):
                coin_observer.install(marker)
                first = subprocess.Popen
                coin_observer.install(marker)
                self.assertIs(subprocess.Popen, first)
                process = subprocess.Popen([str(executable)], stdout=subprocess.PIPE)
                retained = bytearray()
                while True:
                    chunk = process.stdout.read(7)
                    if not chunk:
                        break
                    if len(retained) < 20:
                        retained.extend(chunk)
                process.stdout.close()
                self.assertEqual(process.wait(), 0)
            self.assertNotIn(b"Coin error", retained)
            self.assertIn("Coin error: after", marker.read_text())
            observer = coin_observer.OutputObserver(marker)
            observer.observe("Coin read ")
            observer.observe(b"error: split prefix\n")
            self.assertIn("Coin read error: split prefix", marker.read_text())

    def test_communicate_checks_both_pipes_without_changing_results(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            executable = root / "FreeCAD"
            executable.write_text(f"#!{sys.executable}\nimport sys\nprint('okay')\n"
                                  "sys.stderr.write('Coin read error: captured\\n')\n")
            executable.chmod(0o755)
            marker = root / "errors.log"
            with mock.patch.object(subprocess, "Popen", subprocess.Popen):
                coin_observer.install(marker)
                result = subprocess.run([str(executable)], capture_output=True, text=True)
                self.assertEqual(result.returncode, 0)
                self.assertEqual(result.stdout, "okay\n")
                self.assertEqual(result.stderr, "Coin read error: captured\n")
                # The single-pipe path also delegates fileno/close correctly.
                result = subprocess.run(str(executable), stdout=subprocess.PIPE,
                                        stderr=subprocess.STDOUT)
                self.assertIn(b"captured", result.stdout)
                subprocess.run([sys.executable, "-c", "print('Coin error: fixture text')"],
                               capture_output=True, check=True)
                subprocess.run([str(executable)], stdout=subprocess.DEVNULL,
                               stderr=subprocess.DEVNULL, check=True)
            text = marker.read_text()
            self.assertIn("Coin read error: captured", text)
            self.assertNotIn("fixture text", text)
            marker.unlink()
            executable.write_text(f"#!{sys.executable}\nprint('error is a word; Coin ', end='')\n")
            with mock.patch.object(subprocess, "Popen", subprocess.Popen):
                coin_observer.install(marker)
                result = subprocess.run([str(executable)], stdout=subprocess.PIPE, text=True)
                self.assertEqual(result.stdout, "error is a word; Coin ")
            self.assertFalse(marker.exists())

    def test_pytest_checks_deleted_native_logs_and_preserves_failures(self):
        for fixture, diagnostic, fail in (("live_gui", "", False),
                                          ("throwaway_profile", "Coin error: shutdown", False),
                                          ("live_gui", "Coin read error: deleted", True)):
            with self.subTest(fixture=fixture, diagnostic=diagnostic), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                marker = root / "errors.log"
                marker.touch()
                test = root / "test_native.py"
                test.write_text(
                    "from pathlib import Path\nfrom types import SimpleNamespace\nimport pytest\n"
                    f"@pytest.fixture\ndef {fixture}(tmp_path):\n"
                    "    path = tmp_path / 'launcher.log'\n    path.write_text('clean\\n')\n"
                    + ("    yield SimpleNamespace(logs=[path])\n" if fixture == "live_gui"
                       else "    yield {'debug_dir': tmp_path}\n")
                    + f"    with path.open('a') as output: output.write({diagnostic!r})\n"
                    "    path.unlink()\n"
                    f"def test_native({fixture}):\n    assert {not fail!r}\n"
                    "@pytest.fixture\ndef broken():\n    pytest.skip('setup did not finish')\n"
                    "def test_broken(broken): pass\n"
                )
                env = dict(os.environ, FREECAD_CI_COIN_ERRORS=str(marker),
                           PYTHONPATH=str(CI) + os.pathsep + os.environ.get("PYTHONPATH", ""))
                result = subprocess.run([sys.executable, "-m", "pytest", "-q", "-p", "no:cacheprovider",
                                         "-p", "ci_coin_error_gate", str(test)],
                                        cwd=root, env=env, capture_output=True, text=True)
                self.assertEqual(result.returncode, 1 if diagnostic or fail else 0,
                                 result.stdout + result.stderr)
                if diagnostic:
                    self.assertIn(diagnostic, result.stdout)

    def test_mcp_prepare_changes_only_private_addon_and_loads_observer(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            private = root / "private MCP"
            addon = private / "addon/FreeCADMCP/Init.py"
            addon.parent.mkdir(parents=True)
            addon.write_text("# private addon\n")
            env = dict(os.environ, CI_WORKSPACE=str(CI.parents[1]), run_root=str(private))
            result = subprocess.run(["sh", "-c", '. "$CI_WORKSPACE/ci/woodpecker/mcp-coin-gate.sh"\n'
                                     'python3 "$run_root/addon/FreeCADMCP/Init.py"'],
                                    env=env, capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertTrue((private / "ci_coin_error_gate.py").is_file())
            self.assertEqual((private / ".ci-coin-errors.log").read_text(), "")

    def test_mcp_wrappers_enforce_markers_and_preserve_process_failures(self):
        for gui in (False, True):
            with self.subTest(gui=gui), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                (root / "ci").symlink_to(CI.parent)
                package = root / "tools/mcp/freecad-mcp"
                addon = package / "addon/FreeCADMCP/Init.py"
                addon.parent.mkdir(parents=True)
                addon.write_text("# untouched package\n")
                stubs = root / "stubs"
                stubs.mkdir()
                for name in ("pip", "gdb"):
                    path = stubs / name
                    path.write_text("#!/bin/sh\nexit 0\n")
                    path.chmod(0o755)
                body = '''#!/bin/sh
if [ "$MODE" != missing_policy ]; then
  : > "$FREECAD_CI_COIN_ERRORS.active"
fi
if [ "$MODE" = marker ]; then
  printf 'Coin error: captured worker output\n' >> "$FREECAD_CI_COIN_ERRORS"
fi
if [ "$MODE" = native ]; then
  printf 'Coin read error: native output\n'
fi
'''
                if gui:
                    runner = package / "scripts/run_live_gui_tests.sh"
                    runner.parent.mkdir()
                    body += '''for arg do
  case "$arg" in --basetemp=*) logs=${arg#--basetemp=};; esac
done
mkdir -p "$logs/live_gui0"
: > "$logs/live_gui0/freecad_output.log"
: > "$logs/live_gui0/freecad.log"
if [ "$MODE" = native ]; then
  printf 'Coin read error: native output\n' > "$logs/live_gui0/freecad.log"
fi
printf '<testsuite tests="1"/>' > "$LIVE_GUI_JUNIT"
'''
                    script = CI / "freecad-mcp-live-gui.sh"
                else:
                    runner = root / "build/debug/bin/FreeCADCmd"
                    runner.parent.mkdir(parents=True)
                    body += "printf '0\\n' > ci_rc_core.txt\n"
                    script = CI / "freecad-mcp-freecad-tests.sh"
                runner.write_text(body + 'exit "$PROCESS_RC"\n')
                runner.chmod(0o755)
                for mode, process_rc, expected in (("pass", 0, 0), ("marker", 0, 1),
                                                   ("native", 0, 1), ("missing_policy", 0, 1),
                                                   ("pass", 17, 17)):
                    with self.subTest(mode=mode, process_rc=process_rc):
                        env = dict(os.environ, CI_WORKSPACE=str(root), MARKER="core",
                                   MODE=mode, PROCESS_RC=str(process_rc),
                                   PATH=str(stubs) + os.pathsep + os.environ["PATH"])
                        result = subprocess.run(["sh", str(script)], cwd=root, env=env,
                                                capture_output=True, text=True)
                        self.assertEqual(result.returncode, expected, result.stdout + result.stderr)
                        self.assertEqual(addon.read_text(), "# untouched package\n")
                        self.assertFalse(list(root.glob(".mcp-*")))


if __name__ == "__main__":
    unittest.main()

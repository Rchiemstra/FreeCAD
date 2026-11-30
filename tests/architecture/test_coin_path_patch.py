# SPDX-License-Identifier: LGPL-2.1-or-later
"""The bundled Coin path list must not downcast a plain SoPath to SoFullPath."""

from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
COIN = ROOT / "src/3rdParty/coin"
PATCH = ROOT / "ci/woodpecker/patches/coin-so-compact-path-list.patch"


class CoinPathPatchTests(unittest.TestCase):
    def test_patch_matches_a_downcast_free_path_list(self):
        clean = subprocess.check_output(
            ["git", "-C", str(COIN), "show", "HEAD:src/misc/SoCompactPathList.cpp"]
        )
        self.assertIn(b"((SoFullPath *) list[i])", clean)
        with tempfile.TemporaryDirectory() as tmp:
            dest = Path(tmp) / "src/misc"
            dest.mkdir(parents=True)
            (dest / "SoCompactPathList.cpp").write_bytes(clean)
            subprocess.check_call(
                ["patch", "-d", tmp, "-p1", "--forward", "--input", str(PATCH)]
            )
            patched = (dest / "SoCompactPathList.cpp").read_text(encoding="utf-8")
        self.assertNotIn("((SoFullPath *) list[i])", patched)
        self.assertIn("getFullLength()", patched)
        self.assertIn("PATH_AT(list, i)", patched)

    def test_build_scripts_apply_the_patch_before_compiling(self):
        for name in (
            "freecad-configure-debug.sh",
            "freecad-sanitizer-build-test.sh",
            "freecad-valgrind.sh",
            "freecad-release-linux.sh",
        ):
            text = (ROOT / "ci/woodpecker" / name).read_text(encoding="utf-8")
            self.assertIn("apply-coin-path-patch.sh", text, name)


if __name__ == "__main__":
    unittest.main()

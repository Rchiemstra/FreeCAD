# SPDX-License-Identifier: LGPL-2.1-or-later
"""The bundled Coin path list must not downcast a plain SoPath to SoFullPath."""

from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
COIN = ROOT / "src/3rdParty/coin"
PATCH = ROOT / "cMake/patches/coin-so-compact-path-list.patch"


class CoinPathPatchTests(unittest.TestCase):
    def test_patch_matches_a_downcast_free_path_list(self):
        files = (
            "include/Inventor/SoPath.h",
            "src/misc/SoCompactPathList.cpp",
        )
        with tempfile.TemporaryDirectory() as tmp:
            for rel in files:
                clean = subprocess.check_output(
                    ["git", "-C", str(COIN), "show", f"HEAD:{rel}"]
                )
                dest = Path(tmp) / rel
                dest.parent.mkdir(parents=True, exist_ok=True)
                dest.write_bytes(clean)
            self.assertIn(
                b"((SoFullPath *) list[i])",
                (Path(tmp) / "src/misc/SoCompactPathList.cpp").read_bytes(),
            )
            subprocess.check_call(
                ["patch", "-d", tmp, "-p1", "--forward", "--input", str(PATCH)]
            )
            header = (Path(tmp) / "include/Inventor/SoPath.h").read_text(encoding="utf-8")
            patched = (Path(tmp) / "src/misc/SoCompactPathList.cpp").read_text(encoding="utf-8")
        self.assertIn("friend class SoCompactPathList;", header)
        self.assertNotIn("((SoFullPath *) list[i])", patched)
        self.assertIn("getFullLength()", patched)
        self.assertIn("PATH_AT(list, i)", patched)

    def test_configure_applies_the_patch_for_every_bundled_build(self):
        cmake = (ROOT / "cMake/FreeCAD_Helpers/SetupCoin3D.cmake").read_text(encoding="utf-8")
        self.assertIn("cMake/patches/coin-so-compact-path-list.patch", cmake)
        self.assertIn("add_subdirectory", cmake)
        patch_at = cmake.index("coin-so-compact-path-list.patch")
        subdir_at = cmake.index(
            'add_subdirectory("${CMAKE_SOURCE_DIR}/src/3rdParty/coin"',
            patch_at,
        )
        self.assertLess(patch_at, subdir_at)
        for name in (
            "freecad-configure-debug.sh",
            "freecad-sanitizer-build-test.sh",
            "freecad-valgrind.sh",
            "freecad-release-linux.sh",
        ):
            text = (ROOT / "ci/woodpecker" / name).read_text(encoding="utf-8")
            self.assertNotIn("apply-coin-path-patch.sh", text, name)


if __name__ == "__main__":
    unittest.main()

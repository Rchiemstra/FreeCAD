# SPDX-License-Identifier: LGPL-2.1-or-later
"""The bundled Coin path list must not downcast a plain SoPath to SoFullPath."""

from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
COIN = ROOT / "src/3rdParty/coin"
PATCH = ROOT / "cMake/patches/coin-so-compact-path-list.patch"


FILES = (
    "include/Inventor/SoPath.h",
    "src/misc/SoCompactPathList.cpp",
)
DOWNCAST = b"((SoFullPath *) list[i])"


def materialise_pristine(coin, dest):
    """Write the unpatched Coin files into dest.

    The submodule's own Git metadata is preferred. Where it is missing (source
    views, some CI lanes) git exits 128, and the checked-out files are used
    instead. A checkout that configure already patched is unpatched again with
    the reverse patch, so the test still starts from the pristine text.
    """
    from_checkout = False
    for rel in FILES:
        try:
            data = subprocess.check_output(
                ["git", "-C", str(coin), "show", f"HEAD:{rel}"],
                stderr=subprocess.DEVNULL,
            )
        except subprocess.CalledProcessError:
            data = (Path(coin) / rel).read_bytes()
            from_checkout = True
        target = Path(dest) / rel
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(data)
    cpp = Path(dest) / FILES[1]
    if from_checkout and DOWNCAST not in cpp.read_bytes():
        subprocess.check_call(
            ["patch", "-d", str(dest), "-p1", "--reverse", "--input", str(PATCH)],
            stdout=subprocess.DEVNULL,
        )


class CoinPathPatchTests(unittest.TestCase):
    def test_patch_matches_a_downcast_free_path_list(self):
        with tempfile.TemporaryDirectory() as tmp:
            materialise_pristine(COIN, tmp)
            self.assertIn(
                DOWNCAST,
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

    def test_pristine_text_without_a_submodule_gitdir(self):
        with tempfile.TemporaryDirectory() as tmp:
            reference = Path(tmp) / "reference"
            materialise_pristine(COIN, reference)
            for patched in (False, True):
                with self.subTest(already_patched=patched):
                    coin = Path(tmp) / f"coin-{patched}"
                    for rel in FILES:
                        (coin / rel).parent.mkdir(parents=True, exist_ok=True)
                        (coin / rel).write_bytes((reference / rel).read_bytes())
                    if patched:
                        subprocess.check_call(
                            ["patch", "-d", str(coin), "-p1", "--forward", "--input", str(PATCH)],
                            stdout=subprocess.DEVNULL,
                        )
                    self.assertFalse((coin / ".git").exists())
                    with self.assertRaises(subprocess.CalledProcessError) as raised:
                        subprocess.check_output(
                            ["git", "-C", str(coin), "show", f"HEAD:{FILES[0]}"],
                            stderr=subprocess.DEVNULL,
                        )
                    self.assertEqual(raised.exception.returncode, 128)
                    out = Path(tmp) / f"out-{patched}"
                    materialise_pristine(coin, out)
                    for rel in FILES:
                        self.assertEqual((out / rel).read_bytes(), (reference / rel).read_bytes())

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

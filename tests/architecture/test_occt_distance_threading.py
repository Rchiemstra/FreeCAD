# SPDX-License-Identifier: LGPL-2.1-or-later
"""BRepExtrema_DistShapeShape must stay on OCCT's sequential path.

OCCT 7.9 DistanceMapMap passes !myIsMultiThread to OSD_Parallel::For. Parallel
mode races Standard_MMgrRaw::Allocate against free. Sequential mode merges
solutions by task index, so the minimum distance does not change.
"""

from __future__ import annotations

from pathlib import Path
import unittest


ROOT = Path(__file__).resolve().parents[2]
CALL_SITES = (
    Path("src/Mod/Part/App/InterferenceDetection.cpp"),
    Path("src/Mod/Assembly/App/InterferenceScan.cpp"),
    Path("src/Mod/Part/App/TopoShapePyImp.cpp"),
)


class OcctDistanceThreadingTests(unittest.TestCase):
    def test_distance_queries_stay_sequential(self):
        for path in CALL_SITES:
            text = (ROOT / path).read_text(encoding="utf-8")
            self.assertIn("SetMultiThread(false)", text, path)
            self.assertNotIn("SetMultiThread(true)", text, path)

    def test_no_parallel_brep_extrema_opt_in(self):
        offenders = []
        for path in (ROOT / "src").rglob("*.cpp"):
            if "3rdParty" in path.parts:
                continue
            text = path.read_text(encoding="utf-8", errors="replace")
            if "SetMultiThread(true)" in text:
                offenders.append(str(path.relative_to(ROOT)))
        self.assertEqual(offenders, [])


if __name__ == "__main__":
    unittest.main()

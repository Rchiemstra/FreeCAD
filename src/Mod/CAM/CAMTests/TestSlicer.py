# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileCopyrightText: 2026 David Kaufman
# SPDX-FileNotice: Part of the FreeCAD project.

################################################################################
#                                                                              #
#   FreeCAD is free software: you can redistribute it and/or modify            #
#   it under the terms of the GNU Lesser General Public License as             #
#   published by the Free Software Foundation, either version 2.1              #
#   of the License, or (at your option) any later version.                     #
#                                                                              #
#   FreeCAD is distributed in the hope that it will be useful,                 #
#   but WITHOUT ANY WARRANTY; without even the implied warranty                #
#   of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.                    #
#   See the GNU Lesser General Public License for more details.                #
#                                                                              #
#   You should have received a copy of the GNU Lesser General Public           #
#   License along with FreeCAD. If not, see https://www.gnu.org/licenses       #
#                                                                              #
################################################################################

"""Tests for slicing operations."""

import pathlib
import unittest

import FreeCAD
import Part
import Path

FIXTURE_PATH = pathlib.Path(__file__).parent / "Fixtures"


def _get_z_depths(obj, z_max=0):
    """Return sorted list of unique Z values <= z_max from a CAM path object."""
    zs = []
    for cmd in obj.Path.Commands:
        z = cmd.Parameters.get("Z", z_max + 1)
        if z <= z_max and not any(Path.Geom.isRoughly(z, _) for _ in zs):
            zs.append(z)
    return sorted(zs)


class TestSlicer(unittest.TestCase):
    """Tests for Path.Area slicing through complex geometry."""

    def test_17748_cam_profile(self):
        """
        Tests for regressions on issue #17748. In that issue, the pocket and mill face
        operations do not generate the final/deepest slice. This test asserts that
        each operation generates the expected number of layers.
        """
        doc = FreeCAD.openDocument(str(FIXTURE_PATH / "test_17748_cam_profile.FCStd"))
        try:
            pocket = doc.getObject("Pocket_Shape")
            pocket.recompute()
            self.assertEqual(len(_get_z_depths(pocket)), 4)

            millface = doc.getObject("MillFace")
            millface.recompute()
            self.assertEqual(len(_get_z_depths(millface)), 2)
        finally:
            FreeCAD.closeDocument(doc.Name)

    def test_28534_truncated_pocket(self):
        """
        Tests for regressions on issue #28534. In that issue, the pocket operation does
        not generate the final/deepest slice. This test asserts that exactly 3 layers
        are present in the recomputed toolpath.
        """
        doc = FreeCAD.openDocument(str(FIXTURE_PATH / "test_28534_truncated_pocket.FCStd"))
        try:
            obj = doc.getObject("Pocket_Shape")
            obj.recompute()
            zs = _get_z_depths(obj)
            self.assertEqual(len(zs), 3)
        finally:
            FreeCAD.closeDocument(doc.Name)

    def _section_zs(self, sections):
        zs = []
        for section in sections:
            bb = section.getShape().BoundBox
            self.assertAlmostEqual(bb.ZMin, bb.ZMax, places=5)
            zs.append(0.5 * (bb.ZMin + bb.ZMax))
        return zs

    def test_make_sections_deduplicates_top_boundary_heights(self):
        """
        Verify Area.makeSections sets hitMax so duplicate heights at or above zMax
        emit only one top section while preserving bottom deduplication and interior heights.
        """
        box = Part.makeBox(10.0, 10.0, 10.0)
        area = Path.Area()
        area.add(box)
        tol = area.getParams()["SectionTolerance"]

        top_dup = area.makeSections(mode=0, heights=[10.0, 10.0])
        self.assertEqual(len(top_dup), 1)
        self.assertAlmostEqual(self._section_zs(top_dup)[0], 10.0 - tol, places=5)

        top_multi = area.makeSections(mode=0, heights=[15.0, 12.0, 10.0, 10.0 - tol * 0.5])
        self.assertEqual(len(top_multi), 1)
        self.assertAlmostEqual(self._section_zs(top_multi)[0], 10.0 - tol, places=5)

        bottom_dup = area.makeSections(mode=0, heights=[0.0, 0.0, -5.0])
        self.assertEqual(len(bottom_dup), 1)
        self.assertAlmostEqual(self._section_zs(bottom_dup)[0], tol, places=5)

        interior = area.makeSections(mode=0, heights=[8.0, 5.0, 2.0])
        self.assertEqual(len(interior), 3)
        for actual, expected in zip(self._section_zs(interior), (8.0, 5.0, 2.0)):
            self.assertAlmostEqual(actual, expected, places=5)

        mixed = area.makeSections(mode=0, heights=[12.0, 10.0, 7.0, 3.0, 0.0, -2.0])
        self.assertEqual(len(mixed), 4)
        for actual, expected in zip(self._section_zs(mixed), (10.0 - tol, 7.0, 3.0, tol)):
            self.assertAlmostEqual(actual, expected, places=5)

    def test_make_sections_deduplicates_top_across_modes_and_projection(self):
        """
        Verify top-boundary deduplication across BoundBox, Workplane, and projected modes.
        """
        box = Part.makeBox(10.0, 10.0, 10.0)
        area = Path.Area()
        area.add(box)
        tol = area.getParams()["SectionTolerance"]

        boundbox_sections = area.makeSections(mode=1, heights=[-2.0, 0.0, 5.0, 10.0, 12.0])
        self.assertEqual(len(boundbox_sections), 3)
        for actual, expected in zip(self._section_zs(boundbox_sections), (10.0 - tol, 5.0, tol)):
            self.assertAlmostEqual(actual, expected, places=5)

        top_plane = Part.makePlane(10.0, 10.0, FreeCAD.Vector(0.0, 0.0, 10.0))
        workplane_sections = area.makeSections(
            mode=2, heights=[-2.0, 0.0, 5.0, 10.0, 12.0], plane=top_plane
        )
        self.assertEqual(len(workplane_sections), 3)
        for actual, expected in zip(self._section_zs(workplane_sections), (10.0 - tol, 5.0, tol)):
            self.assertAlmostEqual(actual, expected, places=5)

        projected_sections = area.makeSections(mode=0, project=True, heights=[12.0, 10.0])
        self.assertEqual(len(projected_sections), 1)
        self.assertAlmostEqual(self._section_zs(projected_sections)[0], 10.0 - tol, places=5)


if __name__ == "__main__":
    unittest.main()

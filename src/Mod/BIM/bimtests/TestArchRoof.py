# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileCopyrightText: 2013 Yorik van Havre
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

# Unit tests for the Arch wall module

import math
import os
import Arch
import Draft
import Part
import FreeCAD as App
from bimtests import TestArchBase
from draftutils.messages import _msg


class TestArchRoof(TestArchBase.TestArchBase):

    def testRoof(self):
        operation = "Checking Arch Roof..."
        self.printTestMessage(operation)

        r = Draft.make_rectangle(length=2, height=-1)
        r.recompute()  # required before calling Arch.makeRoof
        ro = Arch.makeRoof(r)
        self.assertTrue(ro, "Arch Roof failed")

    def testRoof81Permutations(self):
        """Create 81 roofs using a range of arguments."""
        operation = "Arch Roof testRoof81Permutations"
        self.printTestMessage(operation)

        pts = [
            App.Vector(0, 0, 0),
            App.Vector(2000, 0, 0),
            App.Vector(4000, 0, 0),
            App.Vector(4000, 4000, 0),
            App.Vector(0, 4000, 0),
        ]
        ptsMod = [App.Vector(2000, 0, 0), App.Vector(2000, -1000, 0), App.Vector(2000, 1000, 0)]
        angsMod = [[60, 60], [30, 60], [60, 30]]
        runsMod = [[500, 500], [400, 500], [500, 400]]
        overhangsMod = [[100, 100], [100, 200], [200, 100]]
        delta = 6000
        pla = App.Placement()
        for iY in range(9):
            for iX in range(9):
                pts[1] = ptsMod[iY % 3]  # to get different edge angles
                angsLst = angsMod[iY // 3] + [90, 90, 90]
                runsLst = runsMod[iX % 3] + [0, 0, 0]
                overhangsLst = overhangsMod[iX // 3] + [0, 0, 0]
                pla.Base = App.Vector(iX * delta, iY * delta, 0)
                wire = Draft.make_wire(pts, closed=True)
                wire.MakeFace = False
                wire.Placement = pla
                wire.recompute()  # required before calling Arch.makeRoof
                roof = Arch.makeRoof(wire, angles=angsLst, run=runsLst, overhang=overhangsLst)
                roof.recompute()
                self.assertFalse(roof.Shape.isNull(), "'{}' failed".format(operation))
                self.assertTrue(roof.Shape.isValid(), "'{}' failed".format(operation))

    def testRoofAllAngles90(self):
        """Create a roof with the angles of all segments set at 90 degrees.
        This corner case results in a flat roof.
        """
        operation = "Arch Roof testRoofAllAngles90"
        self.printTestMessage(operation)

        pts = [
            App.Vector(0, 0, 0),
            App.Vector(2000, 0, 0),
            App.Vector(2000, 2000, 0),
            App.Vector(0, 2000, 0),
        ]

        wire = Draft.make_wire(pts, closed=True)
        wire.MakeFace = False
        wire.recompute()  # required before calling Arch.makeRoof
        roof = Arch.makeRoof(wire, angles=[90, 90, 90, 90])
        roof.recompute()
        self.assertFalse(roof.Shape.isNull(), "'{}' failed".format(operation))
        self.assertTrue(roof.Shape.isValid(), "'{}' failed".format(operation))

    def testRoofApex(self):
        """Create a hipped roof that relies on apex calculation. The roof has
        2 triangular segments with a single apex point.
        """
        operation = "Arch Roof testRoofApex"
        self.printTestMessage(operation)

        rec = Draft.make_rectangle(length=4000, height=3000, face=False)
        rec.recompute()  # required before calling Arch.makeRoof
        roof = Arch.makeRoof(
            rec,
            angles=[30, 40, 50, 60],
            run=[2000, 0, 2000, 0],
            idrel=[-1, 0, -1, 0],
            thickness=[50.0],
            overhang=[100.0],
        )
        roof.recompute()
        self.assertFalse(roof.Shape.isNull(), "'{}' failed".format(operation))
        self.assertTrue(roof.Shape.isValid(), "'{}' failed".format(operation))

    def testRoofSingleEavePoint(self):
        """Create a roof with a single triangular segment that has a single
        eave point.
        """
        operation = "Arch Roof testRoofSingleEavePoint"
        self.printTestMessage(operation)

        pts = [
            App.Vector(0, 0, 0),
            App.Vector(2000, 0, 0),
            App.Vector(4000, 2000, 0),
            App.Vector(-2000, 2000, 0),
        ]
        wire = Draft.make_wire(pts, closed=True)
        wire.MakeFace = False
        wire.recompute()  # required before calling Arch.makeRoof
        roof = Arch.makeRoof(
            wire, angles=[45, 90, 90, 90], run=[1000, 0, 0, 0], overhang=[1000, 0, 0, 0]
        )
        roof.recompute()
        self.assertFalse(roof.Shape.isNull(), "'{}' failed".format(operation))
        self.assertTrue(roof.Shape.isValid(), "'{}' failed".format(operation))

    def test_makeRoof(self):
        """Test the makeRoof function."""
        operation = "Testing makeRoof function"
        self.printTestMessage(operation)

        roof = Arch.makeRoof(name="TestRoof")
        self.assertIsNotNone(roof, "makeRoof failed to create a roof object.")
        self.assertEqual(roof.Label, "TestRoof", "Roof label is incorrect.")

    def test_roof_subtraction(self):
        """Test the ArchRoof getSubVolume function."""
        operation = "Arch Roof subtraction (roof brep has small inaccuracies)"
        self.printTestMessage(operation)

        brep_file = os.path.join(os.path.dirname(__file__), "test_roof_subtraction.brep")
        shp = Part.Shape()
        shp.importBrep(brep_file)
        obj = Part.show(shp)
        roof = Arch.makeRoof(obj)

        points = [App.Vector(-5000, 5000, 0), App.Vector(15000, 5000, 0)]
        line = Draft.make_wire(points)
        wall = Arch.makeWall(line, height=3000)

        App.ActiveDocument.recompute()
        vol = wall.Shape.Volume
        wall.Subtractions = [roof]
        App.ActiveDocument.recompute()
        vol_new = wall.Shape.Volume
        self.assertNotEqual(vol, vol_new, "Roof sub volume is incorrect")

    def testRoofHexagonApex(self):
        """Verify apex auto-truncation on a regular hexagonal roof."""
        operation = "Arch Roof testRoofHexagonApex"
        self.printTestMessage(operation)

        side = 1000.0
        pts = [
            App.Vector(
                side * math.cos(k * math.pi / 3.0),
                side * math.sin(k * math.pi / 3.0),
                0.0,
            )
            for k in range(6)
        ]
        wire = Draft.make_wire(pts, closed=True)
        wire.MakeFace = False
        wire.recompute()

        roof = Arch.makeRoof(wire, angles=[45], run=[1000])
        roof.recompute()

        expected_height = side * math.sqrt(3.0) / 2.0
        self.assertFalse(roof.Shape.isNull(), "'{}' failed".format(operation))
        self.assertTrue(roof.Shape.isValid(), "'{}' failed".format(operation))
        self.assertEqual(len(roof.Heights), 6)
        for idx, height in enumerate(roof.Heights):
            self.assertAlmostEqual(
                height,
                expected_height,
                places=3,
                msg=f"Hexagon segment {idx} height was not truncated to apex",
            )
        expected_zmax = expected_height + roof.Thickness[0] / math.cos(math.radians(45.0))
        self.assertAlmostEqual(roof.Shape.BoundBox.ZMax, expected_zmax, places=2)

        # Verify flipped edge winding still finds opposite edges and produces a valid roof.
        roof.Flip = True
        roof.recompute()
        self.assertFalse(roof.Shape.isNull(), "'{}' (Flip=True) failed".format(operation))
        self.assertTrue(roof.Shape.isValid(), "'{}' (Flip=True) failed".format(operation))
        for idx, height in enumerate(roof.Heights):
            self.assertAlmostEqual(height, expected_height, places=3)

    def testRoofHexagonApexUnequalAnglesAndExclusions(self):
        """Verify opposite-edge apex calculation with unequal slopes, gable, and idrel."""
        operation = "Arch Roof testRoofHexagonApexUnequalAnglesAndExclusions"
        self.printTestMessage(operation)

        side = 1000.0
        pts = [
            App.Vector(
                side * math.cos(k * math.pi / 3.0),
                side * math.sin(k * math.pi / 3.0),
                0.0,
            )
            for k in range(6)
        ]
        wire = Draft.make_wire(pts, closed=True)
        wire.MakeFace = False
        wire.recompute()

        expected_45 = side * math.sqrt(3.0) / 2.0

        # Unequal opposite slopes (30 deg vs 60 deg) meet at the same apex height (750 mm).
        roof_unequal = Arch.makeRoof(wire, angles=[30, 45, 45, 60, 45, 45], run=[1000])
        roof_unequal.recompute()
        self.assertFalse(roof_unequal.Shape.isNull())
        self.assertTrue(roof_unequal.Shape.isValid())
        self.assertAlmostEqual(roof_unequal.Heights[0], 750.0, places=3)
        self.assertAlmostEqual(roof_unequal.Heights[3], 750.0, places=3)
        for idx in (1, 2, 4, 5):
            self.assertAlmostEqual(roof_unequal.Heights[idx], expected_45, places=3)

        # A gable (90 deg) opposite edge must not truncate segment 0.
        roof_gable = Arch.makeRoof(wire, angles=[45, 45, 45, 90, 45, 45], run=[1000])
        roof_gable.recompute()
        self.assertFalse(roof_gable.Shape.isNull())
        self.assertTrue(roof_gable.Shape.isValid())
        self.assertAlmostEqual(roof_gable.Heights[0], 1000.0, places=3)
        for idx in (1, 2, 4, 5):
            self.assertAlmostEqual(roof_gable.Heights[idx], expected_45, places=3)

        # An opposite edge controlled by idrel must not truncate segment 0.
        roof_idrel = Arch.makeRoof(
            wire,
            angles=[45, 45, 45, 45, 45, 45],
            run=[1000, 1000, 1000, 0, 1000, 1000],
            idrel=[-1, -1, -1, 0, -1, -1],
        )
        roof_idrel.recompute()
        self.assertFalse(roof_idrel.Shape.isNull())
        self.assertTrue(roof_idrel.Shape.isValid())
        self.assertAlmostEqual(roof_idrel.Heights[0], 1000.0, places=3)
        self.assertAlmostEqual(roof_idrel.Heights[3], 1000.0, places=3)
        for idx in (1, 2, 4, 5):
            self.assertAlmostEqual(roof_idrel.Heights[idx], expected_45, places=3)

    def testRoofOctagonAndMultipleOppositeEdgesApex(self):
        """Verify apex truncation on an octagon and minimum run across multiple opposite edges."""
        operation = "Arch Roof testRoofOctagonAndMultipleOppositeEdgesApex"
        self.printTestMessage(operation)

        # Regular octagon with side 1000 mm (opposite edges at i+4).
        side = 1000.0
        radius = side / (2.0 * math.sin(math.pi / 8.0))
        oct_pts = [
            App.Vector(
                radius * math.cos(k * math.pi / 4.0),
                radius * math.sin(k * math.pi / 4.0),
                0.0,
            )
            for k in range(8)
        ]
        oct_wire = Draft.make_wire(oct_pts, closed=True)
        oct_wire.MakeFace = False
        oct_wire.recompute()

        roof_oct = Arch.makeRoof(oct_wire, angles=[45], run=[1500])
        roof_oct.recompute()
        expected_oct = side / (2.0 * math.tan(math.pi / 8.0))
        self.assertFalse(roof_oct.Shape.isNull())
        self.assertTrue(roof_oct.Shape.isValid())
        self.assertEqual(len(roof_oct.Heights), 8)
        for idx, height in enumerate(roof_oct.Heights):
            self.assertAlmostEqual(
                height,
                expected_oct,
                places=3,
                msg=f"Octagon segment {idx} height was not truncated to apex",
            )

        # 8-edge contour where edge 0 (y=0, +X) has two opposite (-X) edges at i+3 (y=2500)
        # and i+5 (y=1500), neither at i+/-2. Edge 0 must pick the smallest apex run (750 mm).
        multi_pts = [
            App.Vector(0, 0, 0),
            App.Vector(6000, 0, 0),
            App.Vector(6000, 1500, 0),
            App.Vector(5000, 2500, 0),
            App.Vector(3500, 2500, 0),
            App.Vector(3000, 1500, 0),
            App.Vector(1000, 1500, 0),
            App.Vector(0, 1000, 0),
        ]
        multi_wire = Draft.make_wire(multi_pts, closed=True)
        multi_wire.MakeFace = False
        multi_wire.recompute()

        roof_multi = Arch.makeRoof(multi_wire, angles=[45], run=[2000])
        roof_multi.recompute()
        self.assertFalse(roof_multi.Shape.isNull())
        self.assertTrue(roof_multi.Shape.isValid())
        self.assertAlmostEqual(roof_multi.Heights[0], 750.0, places=3)

    def testRoofZContourApex(self):
        """Verify apex calculation ignores face-away, non-overlapping, and collinear edges."""
        operation = "Arch Roof testRoofZContourApex"
        self.printTestMessage(operation)

        # Z-shaped 8-edge contour with non-overlapping opposite edges (0/4, 2/6)
        # and collinear opposite edges (1/5). Only edges facing each other and
        # overlapping along the edge direction may truncate the run.
        z_pts = [
            App.Vector(0, 0, 0),
            App.Vector(2000, 0, 0),
            App.Vector(2000, 1000, 0),
            App.Vector(4000, 1000, 0),
            App.Vector(4000, 5000, 0),
            App.Vector(2000, 5000, 0),
            App.Vector(2000, 2000, 0),
            App.Vector(0, 2000, 0),
        ]
        z_wire = Draft.make_wire(z_pts, closed=True)
        z_wire.MakeFace = False
        z_wire.recompute()

        z_roof = Arch.makeRoof(z_wire, angles=[45], run=[2000])
        z_roof.recompute()
        self.assertFalse(z_roof.Shape.isNull(), "'{}' failed".format(operation))
        self.assertTrue(z_roof.Shape.isValid(), "'{}' failed".format(operation))
        expected_z = [1000, 1000, 2000, 1000, 2000, 1000, 1000, 1000]
        self.assertEqual(len(z_roof.Heights), len(expected_z))
        for idx, height in enumerate(expected_z):
            self.assertAlmostEqual(
                z_roof.Heights[idx],
                height,
                places=3,
                msg=f"Z contour segment {idx} height was wrong",
            )

        # Notched contour where the +X edge at y=2000 faces away from the -X edge
        # at y=1000 across the notch while overlapping it. Its valid opposite edge
        # is at y=6000, so the run must stay at 2000 instead of truncating to 500.
        notch_pts = [
            App.Vector(0, 0, 0),
            App.Vector(6000, 0, 0),
            App.Vector(6000, 1000, 0),
            App.Vector(3000, 1000, 0),
            App.Vector(2000, 1500, 0),
            App.Vector(2000, 2000, 0),
            App.Vector(6000, 2000, 0),
            App.Vector(6000, 6000, 0),
            App.Vector(0, 6000, 0),
        ]
        notch_wire = Draft.make_wire(notch_pts, closed=True)
        notch_wire.MakeFace = False
        notch_wire.recompute()

        notch_roof = Arch.makeRoof(notch_wire, angles=[45], run=[2000])
        notch_roof.recompute()
        self.assertFalse(notch_roof.Shape.isNull(), "'{}' failed".format(operation))
        self.assertAlmostEqual(notch_roof.Heights[5], 2000.0, places=3)

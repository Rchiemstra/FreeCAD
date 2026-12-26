# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileNotice: Part of the FreeCAD project.

"""GUI unit tests for ArchRoof."""

import math

import Arch
import Draft
import FreeCAD as App
from Test.GuiRecompute import recompute_document
from bimtests.TestArchBaseGui import TestArchBaseGui


class TestArchRoofGui(TestArchBaseGui):

    def testRoofHexagonApexGui(self):
        """Verify opposite-edge apex truncation for hexagonal and octagonal roofs in GUI mode."""
        self.printTestMessage("Arch Roof testRoofHexagonApexGui")

        side = 1000.0
        hex_pts = [
            App.Vector(
                side * math.cos(k * math.pi / 3.0),
                side * math.sin(k * math.pi / 3.0),
                0.0,
            )
            for k in range(6)
        ]
        hex_wire = Draft.make_wire(hex_pts, closed=True)
        hex_wire.MakeFace = False
        recompute_document(self.document)

        expected_hex = side * math.sqrt(3.0) / 2.0
        roof = Arch.makeRoof(hex_wire, angles=[45], run=[1000])
        recompute_document(self.document)
        roof.Proxy.execute(roof)
        self.assertFalse(roof.Shape.isNull())
        self.assertTrue(roof.Shape.isValid())
        self.assertEqual(len(roof.Heights), 6)
        for height in roof.Heights:
            self.assertAlmostEqual(height, expected_hex, places=3)

        # Verify gable and idrel exclusions alongside opposite-edge truncation.
        roof_gable = Arch.makeRoof(hex_wire, angles=[45, 45, 45, 90, 45, 45], run=[1000])
        recompute_document(self.document)
        roof_gable.Proxy.execute(roof_gable)
        self.assertTrue(roof_gable.Shape.isValid())
        self.assertAlmostEqual(roof_gable.Heights[0], 1000.0, places=3)
        self.assertAlmostEqual(roof_gable.Heights[1], expected_hex, places=3)

        roof_idrel = Arch.makeRoof(
            hex_wire,
            angles=[45, 45, 45, 45, 45, 45],
            run=[1000, 1000, 1000, 0, 1000, 1000],
            idrel=[-1, -1, -1, 0, -1, -1],
        )
        recompute_document(self.document)
        roof_idrel.Proxy.execute(roof_idrel)
        self.assertTrue(roof_idrel.Shape.isValid())
        self.assertAlmostEqual(roof_idrel.Heights[0], 1000.0, places=3)
        self.assertAlmostEqual(roof_idrel.Heights[1], expected_hex, places=3)

        # Verify regular octagon (opposite edges at i+4).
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
        recompute_document(self.document)

        expected_oct = side / (2.0 * math.tan(math.pi / 8.0))
        roof_oct = Arch.makeRoof(oct_wire, angles=[45], run=[1500])
        recompute_document(self.document)
        roof_oct.Proxy.execute(roof_oct)
        self.assertTrue(roof_oct.Shape.isValid())
        for height in roof_oct.Heights:
            self.assertAlmostEqual(height, expected_oct, places=3)

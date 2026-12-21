# SPDX-License-Identifier: LGPL-2.1-or-later

import unittest

import FreeCAD
import FreeCADGui
import Mesh


class ComponentSegmentationTest(unittest.TestCase):
    def test_separates_disconnected_mesh_components(self):
        import ReverseEngineeringGui

        doc = FreeCAD.newDocument("ComponentSegmentation")
        try:
            first = Mesh.createBox(1.0, 2.0, 3.0)
            second = Mesh.createBox(1.0, 2.0, 3.0)
            second.translate(10, 0, 0)
            first.addMesh(second)
            source = doc.addObject("Mesh::Feature", "Source")
            source.Mesh = first
            doc.recompute()
            FreeCADGui.Selection.clearSelection()
            FreeCADGui.Selection.addSelection(source)
            FreeCADGui.runCommand("Reen_SegmentationFromComponents")

            group = doc.getObject("Segments_Source")
            self.assertIsNotNone(group)
            self.assertEqual(len(group.Group), 2)
            self.assertEqual(source.Mesh.CountFacets, 24)
            for segment in group.Group:
                self.assertEqual(segment.Mesh.CountFacets, 12)
                self.assertTrue(segment.Mesh.isSolid())
            bounds = sorted(segment.Mesh.BoundBox.XMin for segment in group.Group)
            self.assertAlmostEqual(bounds[1] - bounds[0], 10.0)
        finally:
            FreeCADGui.Selection.clearSelection()
            FreeCAD.closeDocument(doc.Name)

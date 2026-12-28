# SPDX-License-Identifier: LGPL-2.1-or-later

import unittest

import FreeCAD
import FreeCADGui
import Part
import Fem
import FemGui


class TestFemConstraintFluidBoundaryGui(unittest.TestCase):
    def test_set_edit_uses_linked_part_shape(self):
        doc = FreeCAD.newDocument("FemFluidBoundaryGui")
        try:
            box = doc.addObject("Part::Box", "Box")
            box.recompute()
            analysis = doc.addObject("Fem::FemAnalysis", "Analysis")
            mesh = doc.addObject("Fem::FemMeshShapeObject", "Mesh")
            mesh.Shape = box
            analysis.addObject(mesh)
            constraint = doc.addObject("Fem::ConstraintFluidBoundary", "ConstraintFluidBoundary")
            analysis.addObject(constraint)
            FemGui.setActiveAnalysis(analysis)

            FreeCADGui.ActiveDocument.setEdit(constraint, 0)
            self.assertIsNotNone(FreeCADGui.Control.activeDialog())
            self.assertIsNotNone(FreeCADGui.ActiveDocument)
        finally:
            FreeCADGui.Control.closeDialog()
            FreeCADGui.ActiveDocument.resetEdit()
            FreeCAD.closeDocument(doc.Name)

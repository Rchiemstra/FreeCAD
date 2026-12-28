#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
# -*- coding: utf-8 -*-


import FreeCAD
import FreeCADGui
import unittest
from PySide import QtCore


class TechDrawTaskTest(unittest.TestCase):
    def setUp(self):
        self.doc = FreeCAD.newDocument()

    def tearDown(self):
        FreeCAD.closeDocument(self.doc.Name)

    def testDrawProjGroup(self):
        obj = self.doc.addObject("TechDraw::DrawProjGroup")
        with self.assertRaises(RuntimeError):
            obj.ViewObject.doubleClicked()

    def testDrawViewSection(self):
        obj = self.doc.addObject("TechDraw::DrawViewSection")
        with self.assertRaises(RuntimeError):
            obj.ViewObject.doubleClicked()

    def testDrawComplexSection(self):
        obj = self.doc.addObject("TechDraw::DrawComplexSection")
        with self.assertRaises(RuntimeError):
            obj.ViewObject.doubleClicked()

    def testDrawRichAnno(self):
        obj = self.doc.addObject("TechDraw::DrawRichAnno")
        with self.assertRaises(RuntimeError):
            obj.ViewObject.doubleClicked()

    def testDrawLeaderLine(self):
        obj = self.doc.addObject("TechDraw::DrawLeaderLine")
        with self.assertRaises(RuntimeError):
            obj.ViewObject.doubleClicked()

    def testDrawViewDetail(self):
        obj = self.doc.addObject("TechDraw::DrawViewDetail")
        with self.assertRaises(RuntimeError):
            obj.ViewObject.doubleClicked()

    def testGeometricHatchSmallScale(self):
        view = self.doc.addObject("TechDraw::DrawViewPart", "View")
        hatch = self.doc.addObject("TechDraw::DrawGeomHatch", "Hatch")
        hatch.Source = (view, ["Face1"])
        self.doc.recompute()

        hatch.ViewObject.doubleClicked()
        try:
            dialog = FreeCADGui.Control.activeTaskDialog()
            self.assertIsNotNone(dialog)
            scales = []
            for content in dialog.getDialogContent():
                for candidate in content.findChildren(QtCore.QObject, "sbScale"):
                    parent = candidate.parent()
                    while parent is not None and parent != content:
                        if parent.metaObject().className() == "TechDrawGui::TaskGeomHatch":
                            scales.append((candidate, content))
                            break
                        parent = parent.parent()
            self.assertEqual(len(scales), 1)
            scale, content = scales[0]
            self.assertTrue(scale.isVisibleTo(content))
            self.assertLessEqual(scale.property("minimum"), 0.01)
            scale.setProperty("rawValue", 0.01)
            self.assertAlmostEqual(scale.property("rawValue"), 0.01)
            self.assertAlmostEqual(hatch.ScalePattern, 0.01)
        finally:
            FreeCADGui.Control.closeDialog()

# SPDX-License-Identifier: LGPL-2.1-or-later
"""The FreeCAD smoke test of the Valgrind gate.

One short pass through the life of a document: create it, model a solid,
recompute, change and undo, save, reload, and close. It runs in FreeCADCmd and,
with a view of the document, in FreeCAD.
"""

import os
import shutil
import tempfile
import unittest

import FreeCAD as App
import Part


class FreeCADSmoke(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.mkdtemp(prefix="freecad-smoke-")
        self.addCleanup(shutil.rmtree, self.directory, ignore_errors=True)
        self.addCleanup(self._close_documents)

    @staticmethod
    def _close_documents():
        for name in list(App.listDocuments()):
            App.closeDocument(name)

    def _show(self, document):
        """Draw the document; does nothing without a GUI."""
        if not App.GuiUp:
            return
        import FreeCADGui as Gui

        view = Gui.getDocument(document.Name).ActiveView
        self.assertIsNotNone(view)
        view.viewIsometric()
        view.fitAll()
        Gui.updateGui()
        self.assertTrue(document.Cut.ViewObject.isVisible())

    def test_document_life_cycle(self):
        document = App.newDocument("Smoke")
        document.UndoMode = 1
        box = document.addObject("Part::Box", "Box")
        box.Length, box.Width, box.Height = 10, 20, 30
        hole = document.addObject("Part::Cylinder", "Hole")
        hole.Radius, hole.Height = 2, 30
        hole.Placement.Base = App.Vector(5, 10, 0)
        cut = document.addObject("Part::Cut", "Cut")
        cut.Base, cut.Tool = box, hole
        document.recompute()
        self.assertTrue(cut.isValid(), cut.getStatusString())
        self.assertTrue(cut.Shape.isValid())
        volume = cut.Shape.Volume
        self.assertAlmostEqual(volume, 6000 - 120 * 3.141592653589793, places=3)
        self._show(document)

        document.openTransaction("Resize")
        box.Height = 40
        document.recompute()
        document.commitTransaction()
        self.assertGreater(cut.Shape.Volume, volume)
        document.undo()
        document.recompute()
        self.assertAlmostEqual(cut.Shape.Volume, volume, places=3)

        path = os.path.join(self.directory, "smoke.FCStd")
        document.saveAs(path)
        App.closeDocument(document.Name)
        self.assertEqual(App.listDocuments(), {})

        document = App.openDocument(path)
        self.assertEqual([item.Name for item in document.Objects], ["Box", "Hole", "Cut"])
        self.assertAlmostEqual(document.Cut.Shape.Volume, volume, places=3)
        self._show(document)

        step = os.path.join(self.directory, "smoke.step")
        document.Cut.Shape.exportStep(step)
        self.assertAlmostEqual(Part.read(step).Volume, volume, places=3)

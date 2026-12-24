# SPDX-License-Identifier: LGPL-2.1-or-later

import unittest

import FreeCAD
import FreeCADGui
import Mesh
import MeshPartGui  # noqa: F401 - registers the command
from PySide import QtCore, QtWidgets
from Test.GuiRecompute import close_document


class TrimByPlaneTest(unittest.TestCase):
    def setUp(self):
        self.doc = FreeCAD.newDocument("TrimByPlane")
        self.addCleanup(self.close_document)
        self.plane = self.doc.addObject("Part::Plane", "Plane")
        self.mesh = self.doc.addObject("Mesh::Feature", "Mesh")
        self.mesh.Mesh = Mesh.Mesh([
            [(-1, -1, -1), (1, -1, -1), (0, 1, -1)],
            [(-1, -1, 1), (0, 1, 1), (1, -1, 1)],
        ])
        self.doc.recompute()
        FreeCADGui.Selection.clearSelection()
        FreeCADGui.Selection.addSelection(self.mesh)
        FreeCADGui.Selection.addSelection(self.plane)

    def close_document(self):
        FreeCADGui.Selection.clearSelection()
        close_document(self.doc)

    def trim(self, button_index):
        clicked = []
        dialog_errors = []

        def choose_side():
            dialog = QtWidgets.QApplication.activeModalWidget()
            if not isinstance(dialog, QtWidgets.QMessageBox):
                return
            buttons = [button for button in dialog.buttons()
                       if dialog.buttonRole(button) == QtWidgets.QMessageBox.ActionRole]
            poll.stop()
            try:
                self.assertEqual(len(buttons), 3, "unexpected action button count")
            except AssertionError as error:
                dialog_errors.append(str(error))
                dialog.reject()
                return
            clicked.append(button_index)
            buttons[button_index].click()

        poll = QtCore.QTimer()
        watchdog = QtCore.QTimer()
        watchdog.setSingleShot(True)

        def reject_unanswered_dialog():
            dialog = QtWidgets.QApplication.activeModalWidget()
            if isinstance(dialog, QtWidgets.QDialog):
                dialog.reject()

        poll.timeout.connect(choose_side)
        watchdog.timeout.connect(reject_unanswered_dialog)
        poll.start(10)
        watchdog.start(15000)
        try:
            FreeCADGui.runCommand("MeshPart_TrimByPlane")
        finally:
            poll.stop()
            watchdog.stop()
        self.assertEqual(dialog_errors, [])
        self.assertEqual(clicked, [button_index])

    def test_trim_below(self):
        self.trim(0)
        self.assertEqual(self.mesh.Mesh.CountFacets, 1)
        self.assertLess(self.mesh.Mesh.BoundBox.ZMax, 0)

    def test_trim_above(self):
        self.trim(1)
        self.assertEqual(self.mesh.Mesh.CountFacets, 1)
        self.assertGreater(self.mesh.Mesh.BoundBox.ZMin, 0)

    def test_split(self):
        self.trim(2)
        pieces = [obj for obj in self.doc.Objects if obj.isDerivedFrom("Mesh::Feature")]
        self.assertEqual(len(pieces), 2)
        self.assertEqual(sorted(piece.Mesh.CountFacets for piece in pieces), [1, 1])
        self.assertEqual(sorted(round(piece.Mesh.BoundBox.ZMin) for piece in pieces), [-1, 1])

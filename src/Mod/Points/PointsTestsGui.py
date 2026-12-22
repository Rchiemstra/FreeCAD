# SPDX-License-Identifier: LGPL-2.1-or-later

import unittest
import tempfile
from pathlib import Path

from PySide import QtCore, QtWidgets

import FreeCAD as App
import FreeCADGui as Gui
import Points

from Test.GuiRecompute import close_document


class PointsCommandTests(unittest.TestCase):
    def setUp(self):
        Gui.activateWorkbench("PointsWorkbench")
        self.doc = App.newDocument("PointsCommandTest")

    def tearDown(self):
        Gui.Selection.clearSelection()
        close_document(self.doc)

    def make_cloud(self, name, coordinates, structured=False):
        kind = "Points::Structured" if structured else "Points::Feature"
        obj = self.doc.addObject(kind, name)
        cloud = Points.Points()
        cloud.addPoints([App.Vector(*coordinate) for coordinate in coordinates])
        obj.Points = cloud
        if structured:
            obj.Width = 2
            obj.Height = 2
        return obj

    def run_for(self, command, *objects):
        before = {obj.Name for obj in self.doc.Objects}
        Gui.Selection.clearSelection()
        for obj in objects:
            Gui.Selection.addSelection(obj)
        Gui.runCommand(command)
        added = [obj for obj in self.doc.Objects if obj.Name not in before]
        self.assertEqual(len(added), 1)
        return added[0]

    def coordinates(self, obj):
        return [(p.x, p.y, p.z) for p in obj.Points.Points]

    def test_merge_point_clouds(self):
        first = self.make_cloud("First", [(0, 0, 0), (1, 0, 0)])
        second = self.make_cloud("Second", [(0, 1, 0), (1, 1, 0)])
        result = self.run_for("Points_Merge", first, second)
        self.assertEqual(self.coordinates(result),
                         [(0, 0, 0), (1, 0, 0), (0, 1, 0), (1, 1, 0)])
        self.assertEqual(self.coordinates(first), [(0, 0, 0), (1, 0, 0)])

    def test_structure_unstructured_grid(self):
        source = self.make_cloud("Unordered", [(1, 1, 0), (0, 0, 0), (1, 0, 0), (0, 1, 0)])
        result = self.run_for("Points_Structure", source)
        self.assertEqual((result.Width, result.Height), (2, 2))
        self.assertEqual(self.coordinates(result),
                         [(0, 0, 0), (1, 0, 0), (0, 1, 0), (1, 1, 0)])

    def test_structure_preserves_structured_grid(self):
        grid = [(0, 0, 1), (1, 0, 2), (0, 1, 3), (1, 1, 4)]
        source = self.make_cloud("Grid", grid, structured=True)
        result = self.run_for("Points_Structure", source)
        self.assertEqual((result.Width, result.Height), (2, 2))
        self.assertEqual(self.coordinates(result), grid)

    def test_import_off_origin_and_center(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "cloud.asc"
            path.write_text("10 20 30\n12 22 32\n", encoding="utf-8")
            responded = {"file": False, "center": False}
            dialog_errors = []
            timer = QtCore.QTimer()
            watchdog = QtCore.QTimer()
            watchdog.setSingleShot(True)

            def answer_dialogs():
                for widget in QtWidgets.QApplication.topLevelWidgets():
                    if isinstance(widget, QtWidgets.QFileDialog) and widget.isVisible():
                        edit = widget.findChild(QtWidgets.QLineEdit, "fileNameEdit")
                        box = widget.findChild(QtWidgets.QDialogButtonBox)
                        try:
                            self.assertIsNotNone(edit, "file name control missing")
                            self.assertIsNotNone(box, "file dialog buttons missing")
                            button = box.button(QtWidgets.QDialogButtonBox.Open)
                            self.assertIsNotNone(button, "file dialog Open button missing")
                        except AssertionError as error:
                            dialog_errors.append(str(error))
                            widget.reject()
                            return
                        edit.setText(str(path))
                        responded["file"] = True
                        button.click()
                    elif isinstance(widget, QtWidgets.QMessageBox) and widget.isVisible():
                        button = widget.button(QtWidgets.QMessageBox.Yes)
                        try:
                            self.assertIsNotNone(button, "center confirmation Yes button missing")
                        except AssertionError as error:
                            dialog_errors.append(str(error))
                            widget.reject()
                            return
                        responded["center"] = True
                        button.click()

            def reject_unanswered_dialog():
                timer.stop()
                dialog = QtWidgets.QApplication.activeModalWidget()
                if isinstance(dialog, QtWidgets.QDialog):
                    dialog.reject()
                watchdog.start(50)

            timer.timeout.connect(answer_dialogs)
            watchdog.timeout.connect(reject_unanswered_dialog)
            timer.start(50)
            watchdog.start(15000)
            try:
                before = {obj.Name for obj in self.doc.Objects}
                Gui.runCommand("Points_Import")
            finally:
                timer.stop()
                watchdog.stop()
            self.assertEqual(dialog_errors, [])
            self.assertEqual(responded, {"file": True, "center": True})
            added = [obj for obj in self.doc.Objects if obj.Name not in before]
            self.assertEqual(len(added), 1)
            self.assertEqual(self.coordinates(added[0]), [(-1, -1, -1), (1, 1, 1)])

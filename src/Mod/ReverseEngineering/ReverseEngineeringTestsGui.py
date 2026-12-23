# SPDX-License-Identifier: LGPL-2.1-or-later

import unittest

import FreeCAD
import FreeCADGui
import Mesh
from Test.GuiRecompute import close_document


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
            close_document(doc)


class TaskSegmentationTest(unittest.TestCase):
    def setUp(self):
        import ReverseEngineeringGui
        from PySide import QtWidgets

        self.QtWidgets = QtWidgets
        self.doc = FreeCAD.newDocument("SegmentationTask")
        self.source = self.doc.addObject("Mesh::Feature", "Source")
        self.source.Mesh = Mesh.createBox(1.0, 2.0, 3.0)
        self.doc.recompute()
        FreeCADGui.Selection.clearSelection()
        FreeCADGui.Selection.addSelection(self.source)

    def tearDown(self):
        FreeCADGui.Control.closeDialog(FreeCADGui.getDocument(self.doc.Name))
        FreeCADGui.Selection.clearSelection()
        close_document(self.doc)

    def control(self, cls, name):
        from PySide import QtCore, QtWidgets

        def find_control():
            found = FreeCADGui.getMainWindow().findChildren(cls, name)
            if FreeCADGui.Control.activeDialog() and len(found) == 1:
                return found[0]
            return None

        FreeCADGui.updateGui()
        result = find_control()
        if result is not None:
            return result

        loop = QtCore.QEventLoop()
        check = QtCore.QTimer()
        check.setSingleShot(True)
        deadline = QtCore.QTimer()
        deadline.setSingleShot(True)

        def check_control():
            nonlocal result
            result = find_control()
            if result is not None:
                loop.quit()

        class TaskEvents(QtCore.QObject):
            def eventFilter(self, watched, event):
                if isinstance(watched, QtWidgets.QWidget) and event.type() in (
                    QtCore.QEvent.Show, QtCore.QEvent.ChildAdded, QtCore.QEvent.LayoutRequest,
                ):
                    check.start(0)
                return False

        app = QtWidgets.QApplication.instance()
        watcher = TaskEvents()
        app.installEventFilter(watcher)
        check.timeout.connect(check_control)
        deadline.timeout.connect(loop.quit)
        try:
            deadline.start(5000)
            check.start(0)
            loop.exec()
            self.assertIsNotNone(result, f"Task control not ready: {name} "
                                 f"(active dialog: {bool(FreeCADGui.Control.activeDialog())}, "
                                 f"matches: {len(FreeCADGui.getMainWindow().findChildren(cls, name))})")
            return result
        finally:
            app.removeEventFilter(watcher)
            check.stop()
            deadline.stop()

    def click_ok(self):
        boxes = [
            box
            for box in FreeCADGui.getMainWindow().findChildren(self.QtWidgets.QDialogButtonBox)
            if box.button(self.QtWidgets.QDialogButtonBox.Ok)
        ]
        self.assertEqual(len(boxes), 1)
        boxes[0].button(self.QtWidgets.QDialogButtonBox.Ok).click()

    def test_unused_mesh_from_automatic_segmentation(self):
        FreeCADGui.runCommand("Reen_Segmentation")
        self.control(self.QtWidgets.QGroupBox, "groupBoxPln").setChecked(False)
        self.control(self.QtWidgets.QCheckBox, "createUnused").setChecked(True)
        self.click_ok()
        group = self.doc.getObject("Segments_Source")
        self.assertIsNotNone(group)
        self.assertEqual(len(group.Group), 1)
        self.assertEqual(group.Group[0].Name, "Unused")
        self.assertEqual(group.Group[0].Mesh.CountFacets, 12)
        self.assertTrue(group.Group[0].Mesh.isSolid())
        self.assertEqual(self.source.Mesh.CountFacets, 12)

    def test_manual_cut_selected_mesh(self):
        FreeCADGui.runCommand("Reen_SegmentationManual")
        self.control(self.QtWidgets.QCheckBox, "checkBoxCutSegm").setChecked(True)
        self.control(self.QtWidgets.QPushButton, "selectAll").click()
        self.click_ok()
        segment = self.doc.getObject("Segment")
        self.assertIsNotNone(segment)
        self.assertEqual(segment.Mesh.CountFacets, 12)
        self.assertTrue(segment.Mesh.isSolid())
        self.assertEqual(self.source.Mesh.CountFacets, 0)

    def test_detects_planar_segment(self):
        triangles = []
        for x in range(5):
            for y in range(5):
                triangles.extend(
                    ((x, y, 0), (x + 1, y + 1, 0), (x, y + 1, 0),
                     (x, y, 0), (x + 1, y, 0), (x + 1, y + 1, 0))
                )
        self.source.Mesh = Mesh.Mesh([FreeCAD.Vector(*point) for point in triangles])
        self.doc.recompute()
        FreeCADGui.runCommand("Reen_Segmentation")
        self.control(self.QtWidgets.QGroupBox, "groupBoxPln").setChecked(True)
        self.control(self.QtWidgets.QSpinBox, "numPln").setValue(5)
        self.control(self.QtWidgets.QCheckBox, "createUnused").setChecked(True)
        self.click_ok()
        group = self.doc.getObject("Segments_Source")
        self.assertIsNotNone(group)
        segments = [obj for obj in group.Group if obj.Name.startswith("Segment")]
        self.assertGreater(len(segments), 0)
        self.assertEqual(sum(obj.Mesh.CountFacets for obj in group.Group), 50)
        self.assertEqual(self.source.Mesh.CountFacets, 50)

# SPDX-License-Identifier: LGPL-2.1-or-later

import unittest
import FreeCAD
import FreeCADGui
import Mesh
from pivy import coin

from Test.GuiRecompute import close_document, recompute_document


class PivyTestCases(unittest.TestCase):
    def setUp(self):
        self.planarMesh = []
        FreeCAD.newDocument("MeshTest")
        self.doc = FreeCAD.ActiveDocument

    def _mesh_points(self):
        self.planarMesh.append([-16.097176, -29.891157, 15.987688])
        self.planarMesh.append([-16.176304, -29.859991, 15.947966])
        self.planarMesh.append([-16.071451, -29.900553, 15.912505])
        self.planarMesh.append([-16.092241, -29.893408, 16.020439])
        self.planarMesh.append([-16.007210, -29.926180, 15.967641])
        self.planarMesh.append([-16.064457, -29.904951, 16.090832])
        return Mesh.Mesh(self.planarMesh)

    def _show_mesh(self, mesh_object):
        Mesh.show(mesh_object)
        recompute_document(self.doc)
        FreeCADGui.updateGui()

    def _ray_pick(self, view):
        # Keep the action alive: the picked point belongs to it.
        self._pick_action = coin.SoRayPickAction(view.getSoRenderManager().getViewportRegion())
        self._pick_action.setRay(coin.SbVec3f(-16.05, 16.0, 16.0), coin.SbVec3f(0, -1, 0))
        self._pick_action.apply(view.getSoRenderManager().getSceneGraph())
        return self._pick_action.getPickedPoint()

    def _wait_for_scene(self, node, predicate, timeout_ms=5000):
        from PySide import QtCore

        loop = QtCore.QEventLoop()
        deadline = QtCore.QTimer()
        deadline.setSingleShot(True)
        deadline.timeout.connect(loop.quit)
        result = [None]

        def observe(*_args):
            result[0] = predicate()
            if result[0] and loop.isRunning():
                loop.quit()

        sensor = coin.SoNodeSensor(observe, None)
        sensor.setPriority(0)
        sensor.attach(node)
        try:
            observe()
            if not result[0]:
                deadline.start(timeout_ms)
                loop.exec()
        finally:
            deadline.stop()
            sensor.detach()
        return result[0]

    def _scene_diagnostics(self, view, base_triangles=0):
        feature = self.doc.ActiveObject
        pc = coin.SoGetPrimitiveCountAction()
        pc.apply(view.getSceneGraph())
        triangles = pc.getTriangleCount()
        return {
            "triangles": triangles,
            "meshTriangles": triangles - base_triangles,
            "objects": [obj.Name for obj in self.doc.Objects],
            "mustExecute": self.doc.mustExecute(),
            "readiness": self.doc.getMutationReadiness(),
            "facets": feature.Mesh.CountFacets if feature else None,
            "visible": feature.ViewObject.Visibility if feature else None,
        }

    def testRayPick(self):
        planarMeshObject = self._mesh_points()
        self._show_mesh(planarMeshObject)
        view = FreeCADGui.ActiveDocument.ActiveView.getViewer()
        # Queue a visibility transition to wait on a delayed scene change.
        feature = self.doc.ActiveObject
        feature.ViewObject.Visibility = False
        FreeCADGui.updateGui()
        from PySide import QtCore
        QtCore.QTimer.singleShot(
            0, lambda: setattr(feature.ViewObject, "Visibility", True)
        )
        # Live Coin catches up with a committed recompute on a later event
        # loop pass, so wait for the mesh to become pickable.
        pp = self._wait_for_scene(
            view.getSoRenderManager().getSceneGraph(), lambda: self._ray_pick(view)
        )
        self.assertIsNotNone(pp, self._scene_diagnostics(view))
        det = pp.getDetail()
        self.assertEqual(det.getTypeId(), coin.SoFaceDetail.getClassTypeId())
        det = coin.cast(det, det.getTypeId().getName().getString())
        self.assertEqual(det.getFaceIndex(), 1)

    def testPrimitiveCount(self):
        planarMeshObject = self._mesh_points()

        view = FreeCADGui.ActiveDocument.ActiveView
        view.setAxisCross(False)
        pc = coin.SoGetPrimitiveCountAction()
        pc.apply(view.getSceneGraph())
        pre_mesh_tc = pc.getTriangleCount()
        self._show_mesh(planarMeshObject)

        def mesh_triangles():
            pc.apply(view.getSceneGraph())
            return pc.getTriangleCount() - pre_mesh_tc

        mesh_tc = self._wait_for_scene(view.getSceneGraph(), mesh_triangles)
        self.assertEqual(mesh_tc, 2, self._scene_diagnostics(view, pre_mesh_tc))

    def test_merge_mesh_command(self):
        import MeshGui  # noqa: F401 - register the Mesh commands.

        first = self.doc.addObject("Mesh::Feature", "First")
        second = self.doc.addObject("Mesh::Feature", "Second")
        first.Mesh = Mesh.createBox(1, 1, 1)
        second.Mesh = Mesh.createBox(1, 1, 1)
        second.Placement = FreeCAD.Placement(FreeCAD.Vector(2, 0, 0), FreeCAD.Rotation())
        recompute_document(self.doc)

        FreeCADGui.Selection.clearSelection()
        self.addCleanup(FreeCADGui.Selection.clearSelection)
        FreeCADGui.Selection.addSelection(self.doc.Name, first.Name)
        FreeCADGui.Selection.addSelection(self.doc.Name, second.Name)
        previous = {obj.Name for obj in self.doc.Objects}
        FreeCADGui.runCommand("Mesh_Merge")

        merged = [obj for obj in self.doc.Objects if obj.Name not in previous]
        self.assertEqual(len(merged), 1)
        self.assertEqual(
            merged[0].Mesh.CountFacets, first.Mesh.CountFacets + second.Mesh.CountFacets
        )
        self.assertAlmostEqual(merged[0].Mesh.BoundBox.XLength, 3.0)

    def test_evaluate_and_repair_self_intersections(self):
        import MeshGui  # noqa: F401 - register the Mesh commands.
        from PySide import QtWidgets

        # Same geometry as MeshTestsApp.testSelfIntersection.
        triangles = [
            [(0, 0, 10), (0, 10, 10), (10, 0, 10)],
            [(0, 10, 10), (10, 0, 10), (10, 10, 10)],
            [(0, 0, 10), (0, 10, 10), (-10, 10, 10)],
            [(0, 0, 10), (10, 0, 10), (10, -10, 10)],
            [(6, 8, 10), (16, 8, 10), (6, 18, 10)],
        ]
        feature = self.doc.addObject("Mesh::Feature", "Intersecting")
        feature.Mesh = Mesh.Mesh(triangles)
        recompute_document(self.doc)
        self.assertTrue(feature.Mesh.hasSelfIntersections())
        original = feature.Mesh.copy()
        FreeCADGui.Selection.clearSelection()
        self.addCleanup(FreeCADGui.Selection.clearSelection)
        FreeCADGui.Selection.addSelection(self.doc.Name, feature.Name)
        FreeCADGui.runCommand("Mesh_Evaluation")
        FreeCADGui.updateGui()
        analyze = FreeCADGui.getMainWindow().findChild(
            QtWidgets.QPushButton, "analyzeSelfIntersectionButton"
        )
        self.assertIsNotNone(analyze)
        panel = analyze.parentWidget()
        try:
            self.assertEqual(panel.metaObject().className(), "MeshGui::DockEvaluateMeshImp")
            self.assertTrue(analyze.isVisible() and analyze.isEnabled())
            repair = panel.findChild(QtWidgets.QPushButton, "repairSelfIntersectionButton")
            self.assertIsNotNone(repair)
            analyze.click()
            self.assertTrue(repair.isEnabled())
            repair.click()
            self.assertFalse(feature.Mesh.hasSelfIntersections())
            remaining = {
                frozenset(facet.Points)
                for facet in feature.Mesh.Facets
            }
            self.assertIn(frozenset(triangles[0]), remaining)
            self.assertLess(feature.Mesh.CountFacets, original.CountFacets)
            self.assertFalse(repair.isEnabled())
        finally:
            panel.close()
        self.doc.undo()
        self.assertEqual(feature.Mesh.CountFacets, original.CountFacets)
        self.assertTrue(feature.Mesh.hasSelfIntersections())

    def test_scale_mesh_command(self):
        import MeshGui  # noqa: F401 - register the Mesh commands.
        from PySide import QtCore, QtWidgets

        feature = self.doc.addObject("Mesh::Feature", "Scaled")
        feature.Mesh = Mesh.createBox(1, 2, 3)
        recompute_document(self.doc)
        facets = feature.Mesh.CountFacets
        bounds = feature.Mesh.BoundBox

        FreeCADGui.Selection.clearSelection()
        self.addCleanup(FreeCADGui.Selection.clearSelection)
        FreeCADGui.Selection.addSelection(self.doc.Name, feature.Name)

        accepted = []
        poll = QtCore.QTimer()
        watchdog = QtCore.QTimer()
        watchdog.setSingleShot(True)

        def accept_scaling():
            dialog = QtWidgets.QApplication.activeModalWidget()
            if isinstance(dialog, QtWidgets.QInputDialog):
                poll.stop()
                dialog.setDoubleValue(2.0)
                accepted.append(True)
                dialog.accept()

        def reject_unanswered_dialog():
            dialog = QtWidgets.QApplication.activeModalWidget()
            if isinstance(dialog, QtWidgets.QDialog):
                dialog.reject()

        poll.timeout.connect(accept_scaling)
        watchdog.timeout.connect(reject_unanswered_dialog)
        poll.start(10)
        watchdog.start(5000)
        try:
            FreeCADGui.runCommand("Mesh_Scale")
        finally:
            poll.stop()
            watchdog.stop()

        self.assertEqual(accepted, [True])
        self.assertEqual(feature.Mesh.CountFacets, facets)
        self.assertAlmostEqual(feature.Mesh.BoundBox.XLength, 2 * bounds.XLength)
        self.assertAlmostEqual(feature.Mesh.BoundBox.YLength, 2 * bounds.YLength)
        self.assertAlmostEqual(feature.Mesh.BoundBox.ZLength, 2 * bounds.ZLength)

    def tearDown(self):
        if self.doc.Name in FreeCAD.listDocuments():
            close_document(self.doc)


class MeshTaskCommandTests(unittest.TestCase):
    def setUp(self):
        import MeshGui  # noqa: F401 - register the Mesh commands

        self.doc = FreeCAD.newDocument("MeshTaskCommand")
        self.addCleanup(self.close_document)
        self.feature = self.doc.addObject("Mesh::Feature", "Mesh")
        triangles = []
        for x in range(8):
            for y in range(8):
                triangles.extend([
                    [(x, y, 0), (x + 1, y, 0), (x + 1, y + 1, 0)],
                    [(x, y, 0), (x + 1, y + 1, 0), (x, y + 1, 0)],
                ])
        self.feature.Mesh = Mesh.Mesh(triangles)
        recompute_document(self.doc)
        FreeCADGui.Selection.clearSelection()
        FreeCADGui.Selection.addSelection(self.doc.Name, self.feature.Name)

    def close_document(self):
        if FreeCADGui.Control.activeDialog():
            FreeCADGui.Control.closeDialog()
        FreeCADGui.Selection.clearSelection()
        if self.doc.Name in FreeCAD.listDocuments():
            close_document(self.doc)

    def wait_for_task_state(self, predicate, failure):
        from PySide import QtCore, QtWidgets

        result = predicate()
        if result:
            return result

        loop = QtCore.QEventLoop()
        check = QtCore.QTimer()
        check.setSingleShot(True)
        deadline = QtCore.QTimer()
        deadline.setSingleShot(True)

        def check_state():
            if predicate():
                loop.quit()

        class TaskEvents(QtCore.QObject):
            def eventFilter(self, watched, event):
                if isinstance(watched, QtWidgets.QWidget) and event.type() in (
                    QtCore.QEvent.Show, QtCore.QEvent.Hide, QtCore.QEvent.ChildAdded,
                    QtCore.QEvent.ChildRemoved, QtCore.QEvent.DeferredDelete,
                ):
                    check.start(0)
                return False

        watcher = TaskEvents()
        app = QtWidgets.QApplication.instance()
        app.installEventFilter(watcher)
        check.timeout.connect(check_state)
        deadline.timeout.connect(loop.quit)
        try:
            deadline.start(5000)
            loop.exec()
            result = predicate()
            self.assertTrue(result, failure)
            return result
        finally:
            app.removeEventFilter(watcher)
            check.stop()
            deadline.stop()

    def accept_task(self, command, configure=None):
        from PySide import QtWidgets

        FreeCADGui.runCommand(command)
        control_name = {
            "Mesh_Smoothing": "checkBoxSelection",
            "Mesh_Segmentation": "numPln",
            "Mesh_SegmentationBestFit": "numPln",
        }[command]
        def ready_box():
            window = FreeCADGui.getMainWindow()
            controls = window.findChildren(QtWidgets.QWidget, control_name)
            boxes = window.findChildren(QtWidgets.QDialogButtonBox)
            box = next((b for b in boxes if b.isVisible()
                        and b.button(QtWidgets.QDialogButtonBox.Ok)), None)
            if any(w.isVisible() for w in controls) and box and FreeCADGui.Control.activeDialog():
                return box
            return None

        box = self.wait_for_task_state(ready_box, "Task dialog did not open: " + command)
        if configure:
            configure()
        box.button(QtWidgets.QDialogButtonBox.Ok).click()
        self.wait_for_task_state(lambda: not FreeCADGui.Control.activeDialog(),
                                 "Task dialog did not close: " + command)

    def test_smoothing_task(self):
        facets = self.feature.Mesh.CountFacets
        self.accept_task("Mesh_Smoothing")
        self.assertEqual(self.feature.Mesh.CountFacets, facets)

    def configure_planar_segmentation(self):
        from PySide import QtWidgets

        window = FreeCADGui.getMainWindow()
        for name in ("groupBoxPln", "groupBoxCyl", "groupBoxSph", "groupBoxFree"):
            widget = window.findChild(QtWidgets.QGroupBox, name)
            if widget and widget.isVisible():
                widget.setChecked(name == "groupBoxPln")
        controls = [w for w in window.findChildren(QtWidgets.QSpinBox, "numPln") if w.isVisible()]
        self.assertEqual(len(controls), 1)
        controls[0].setValue(5)

    def check_planar_segmentation(self, command):
        self.accept_task(command, self.configure_planar_segmentation)
        group = self.doc.getObject("Segments_Mesh")
        self.assertIsNotNone(group)
        self.assertGreater(len(group.Group), 0)
        self.assertGreater(sum(item.Mesh.CountFacets for item in group.Group), 0)

    def test_segmentation_task(self):
        self.check_planar_segmentation("Mesh_Segmentation")

    def test_best_fit_segmentation_task(self):
        self.check_planar_segmentation("Mesh_SegmentationBestFit")

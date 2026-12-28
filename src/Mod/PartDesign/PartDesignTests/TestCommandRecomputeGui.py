# SPDX-License-Identifier: LGPL-2.1-or-later
"""Feature creation commands and their document recompute admission."""

import math
import os
import sys
import tempfile
import threading
import unittest

import FreeCAD as App
import FreeCADGui as Gui
import Part
from PySide import QtCore, QtGui
from Test.GuiRecompute import (
    _left_commit,
    _pump_gui_until,
    _settle_presentation,
    close_document,
    recompute_document,
    scaled_timeout,
)


def _rectangle(xmin, ymin, xmax, ymax):
    return [
        Part.LineSegment(App.Vector(xmin, ymax, 0), App.Vector(xmax, ymax, 0)),
        Part.LineSegment(App.Vector(xmax, ymax, 0), App.Vector(xmax, ymin, 0)),
        Part.LineSegment(App.Vector(xmax, ymin, 0), App.Vector(xmin, ymin, 0)),
        Part.LineSegment(App.Vector(xmin, ymin, 0), App.Vector(xmin, ymax, 0)),
    ]


class TestCommandRecomputeGui(unittest.TestCase):
    def setUp(self):
        Gui.activateWorkbench("PartDesignWorkbench")

    def tearDown(self):
        Gui.Selection.clearSelection()

    def testPocketCommandWithPartDatumPlane(self):
        doc, body = self._new_body("PocketPartDatumPlane")
        try:
            box = body.newObject("PartDesign::AdditiveBox", "Box")
            box.Length = box.Width = box.Height = 10
            plane = doc.addObject("Part::DatumPlane", "DatumPlane")
            plane.Placement.Base = App.Vector(0, 0, 5)
            body.addObject(plane)
            doc.recompute()

            Gui.Selection.clearSelection()
            Gui.Selection.addSelection(plane)
            Gui.runCommand("PartDesign_Pocket")

            pocket = doc.getObject("Pocket")
            self.assertIsNotNone(pocket, "Pocket command did not create a feature")
            self.assertEqual(pocket.Profile[0], plane)
            self.assertIn(pocket, body.Group)
        finally:
            if Gui.Control.activeDialog():
                Gui.Control.closeDialog(Gui.getDocument(doc.Name))
            Gui.Selection.clearSelection()
            App.closeDocument(doc.Name)

    def testPocketCommandRejectsPartDatumLine(self):
        doc, body = self._new_body("PocketPartDatumLine")
        try:
            box = body.newObject("PartDesign::AdditiveBox", "Box")
            box.Length = box.Width = box.Height = 10
            line = doc.addObject("Part::DatumLine", "DatumLine")
            body.addObject(line)
            doc.recompute()

            Gui.Selection.clearSelection()
            Gui.Selection.addSelection(line)
            Gui.runCommand("PartDesign_Pocket")

            self.assertIsNone(doc.getObject("Pocket"))
            self.assertFalse(Gui.Control.activeDialog())
        finally:
            if Gui.Control.activeDialog():
                Gui.Control.closeDialog(Gui.getDocument(doc.Name))
            Gui.Selection.clearSelection()
            App.closeDocument(doc.Name)

    def _new_body(self, name):
        doc = App.newDocument(name)
        doc.UndoMode = 1
        body = doc.addObject("PartDesign::Body", "Body")
        Gui.activeDocument().activeView().setActiveObject("pdbody", body)
        return doc, body

    def _close_document(self, doc):
        if doc is None:
            return
        try:
            if doc.Name not in App.listDocuments():
                return
            App.setActiveDocument(doc.Name)
            gui_doc = Gui.getDocument(doc.Name)
            if Gui.Control.activeDialog():
                Gui.Control.closeDialog(gui_doc)
            if gui_doc:
                gui_doc.resetEdit()
            if doc.HasPendingTransaction:
                doc.abortTransaction()
            close_document(doc)
        except ReferenceError:
            pass
        finally:
            Gui.Selection.clearSelection()

    def _add_sketch(self, doc, body, name, geometry, z=0.0):
        sketch = doc.addObject("Sketcher::SketchObject", name)
        body.addObject(sketch)
        if z:
            sketch.Placement.Base = App.Vector(0, 0, z)
        for item in geometry:
            sketch.addGeometry(item, False)
        return sketch

    def _wait_feature_computed(self, doc, feature):
        _pump_gui_until(
            lambda: feature is not None and "Touched" not in feature.State and _left_commit(doc),
            30,
            lambda: [(o.Name, o.State) for o in doc.Objects],
        )
        _settle_presentation(doc, 30)

    def _assert_feature(self, doc, body, feature, expected_volume=None):
        self.assertIsNotNone(feature)
        self.assertIn(feature, body.Group)
        self.assertNotIn("Invalid", feature.State, feature.getStatusString())
        self.assertTrue(feature.Shape.isValid())
        if expected_volume is not None:
            self.assertAlmostEqual(feature.Shape.Volume, expected_volume, places=3)

    def _run_command(self, doc, body, command, feature_name, selections):
        errors = []
        timer = QtCore.QTimer()

        def dismiss_error_dialog():
            widget = QtGui.QApplication.activeModalWidget()
            if isinstance(widget, QtGui.QMessageBox):
                errors.append(widget.text())
                widget.accept()

        timer.timeout.connect(dismiss_error_dialog)
        timer.start(0)
        try:
            Gui.Selection.clearSelection()
            for item in selections:
                Gui.Selection.addSelection(item)
            Gui.runCommand(command)
        finally:
            timer.stop()
            timer.deleteLater()
        self.assertEqual(errors, [], f"{command} reported: {errors}")
        feature = doc.getObject(feature_name)
        self._wait_feature_computed(doc, feature)
        self.assertTrue(Gui.Control.activeDialog(), f"{command} did not open its edit dialog")
        return feature

    def testAutomaticDatumPlaneExtents(self):
        from pivy import coin

        doc, body = self._new_body("AutomaticDatumPlaneExtents")
        try:
            box = body.newObject("PartDesign::AdditiveBox", "Box")
            box.Length = box.Width = box.Height = 10
            recompute_document(doc)
            box.ViewObject.show()

            plane = body.newObject("PartDesign::Plane", "Plane")
            plane.AttachmentSupport = (box, ["Face1"])
            plane.MapMode = "InertialCS"
            for offset in (False, True):
                with self.subTest(offset=offset):
                    box.Placement = App.Placement(
                        App.Vector() if offset else App.Vector(-5, -5, -5), App.Rotation()
                    )
                    plane.AttachmentOffset = App.Placement(
                        App.Vector(2, 3, 0) if offset else App.Vector(), App.Rotation()
                    )
                    recompute_document(doc)

                    self.assertNotIn("Invalid", plane.State, plane.getStatusString())
                    self.assertAlmostEqual(plane.Length.Value, 12.0, places=4)
                    self.assertAlmostEqual(plane.Width.Value, 12.0, places=4)

                    search = coin.SoSearchAction()
                    search.setType(coin.SoType.fromName("SoCoordinate3"))
                    search.setInterest(coin.SoSearchAction.ALL)
                    search.setSearchingAll(True)
                    search.apply(plane.ViewObject.RootNode)
                    nodes = [path.getTail() for path in search.getPaths()]
                    self.assertEqual(len(nodes), 1)
                    corners = [App.Vector(*point.getValue()) for point in nodes[0].point.getValues()]
                    self.assertEqual(len(corners), 4)
                    self.assertAlmostEqual(
                        max(p.x for p in corners) - min(p.x for p in corners), 12, places=4
                    )
                    self.assertAlmostEqual(
                        max(p.y for p in corners) - min(p.y for p in corners), 12, places=4
                    )
                    center = sum(corners, App.Vector()) * 0.25
                    expected = plane.Placement.inverse().multVec(
                        box.Placement.multVec(App.Vector(5, 5, 5))
                    )
                    if offset:
                        self.assertGreater(math.hypot(expected.x, expected.y), 1)
                    else:
                        self.assertAlmostEqual(expected.x, 0, places=4)
                        self.assertAlmostEqual(expected.y, 0, places=4)
                    self.assertAlmostEqual(center.x, expected.x, places=4)
                    self.assertAlmostEqual(center.y, expected.y, places=4)
                    self.assertAlmostEqual(center.z, 0, places=4)
        finally:
            self._close_document(doc)

    def testCommandsCreateValidFeatures(self):
        cases = (
            "Pad",
            "Pocket",
            "AdditivePipe",
            "SubtractivePipe",
            "AdditiveLoft",
            "SubtractiveLoft",
            "AdditiveHelix",
            "SubtractiveHelix",
            "Mirrored",
            "Boolean",
        )
        for case in cases:
            with self.subTest(command=case):
                doc, body = self._new_body("Command" + case)
                try:
                    self._check_command(doc, body, case)
                finally:
                    self._close_document(doc)

    def _assert_primitive_actions_enabled(self, enabled):
        main_window = Gui.getMainWindow()
        QtCore.QMetaObject.invokeMethod(
            main_window, "_updateActions", QtCore.Qt.DirectConnection
        )
        for command in (
            "PartDesign_CompPrimitiveAdditive",
            "PartDesign_CompPrimitiveSubtractive",
        ):
            actions = main_window.findChildren(QtGui.QAction, command)
            self.assertTrue(actions, f"No toolbar action found for {command}")
            for action in actions:
                self.assertEqual(action.isEnabled(), enabled, f"Unexpected state for {command}")

    def testPrimitiveActionsDuringDisplayProperties(self):
        doc, body = self._new_body("PrimitiveDisplayProperties")
        try:
            primitive = body.newObject("PartDesign::AdditiveBox", "Box")
            recompute_document(doc)
            Gui.Selection.clearSelection()
            Gui.Selection.addSelection(primitive)
            main_window = Gui.getMainWindow()
            # Clear any deferred action update before opening the dialog.
            QtCore.QMetaObject.invokeMethod(
                main_window, "_updateActions", QtCore.Qt.DirectConnection
            )
            Gui.runCommand("Std_SetAppearance")
            self.assertTrue(Gui.Control.activeDialog(), "Display properties did not open")

            self._assert_primitive_actions_enabled(True)
        finally:
            self._close_document(doc)

    def testPrimitiveActionsDuringPadEdit(self):
        doc, body = self._new_body("PrimitivePadEdit")
        try:
            self._check_command(doc, body, "Pad")
            self._assert_primitive_actions_enabled(False)
        finally:
            self._close_document(doc)

    def _check_command(self, doc, body, case):
        if case == "Pad":
            sketch = self._add_sketch(
                doc,
                body,
                "Profile",
                [Part.Circle(App.Vector(), App.Vector(0, 0, 1), 5)],
            )
            recompute_document(doc)
            feature = self._run_command(doc, body, "PartDesign_Pad", "Pad", [sketch])
            self._assert_feature(doc, body, feature, math.pi * 25 * 10)
        elif case == "Pocket":
            base = body.newObject("PartDesign::AdditiveBox", "Base")
            base.Length = base.Width = 20
            base.Height = 10
            base.Placement.Base = App.Vector(-10, -10, -10)
            sketch = self._add_sketch(
                doc,
                body,
                "Profile",
                [Part.Circle(App.Vector(), App.Vector(0, 0, 1), 5)],
            )
            body.Group = [base, sketch]
            body.Tip = base
            recompute_document(doc)
            feature = self._run_command(doc, body, "PartDesign_Pocket", "Pocket", [sketch])
            self._assert_feature(doc, body, feature, 4000 - math.pi * 25 * 5)
        elif case == "AdditivePipe":
            profile = self._add_sketch(
                doc,
                body,
                "Profile",
                [Part.Circle(App.Vector(), App.Vector(0, 0, 1), 1)],
            )
            recompute_document(doc)
            spine = doc.addObject("Sketcher::SketchObject", "Spine")
            body.addObject(spine)
            spine.MapMode = "FlatFace"
            spine.AttachmentSupport = (doc.XZ_Plane, [""])
            recompute_document(doc)
            spine.addGeometry(Part.LineSegment(App.Vector(0, 0, 0), App.Vector(0, 1, 0)), False)
            recompute_document(doc)
            feature = self._run_command(
                doc,
                body,
                "PartDesign_AdditivePipe",
                "AdditivePipe",
                [profile, spine],
            )
            self._assert_feature(doc, body, feature, math.pi)
        elif case == "SubtractivePipe":
            profile = self._add_sketch(
                doc,
                body,
                "Profile",
                [Part.Circle(App.Vector(), App.Vector(0, 0, 1), 1)],
            )
            recompute_document(doc)
            spine = doc.addObject("Sketcher::SketchObject", "Spine")
            body.addObject(spine)
            spine.MapMode = "FlatFace"
            spine.AttachmentSupport = (doc.XZ_Plane, [""])
            recompute_document(doc)
            spine.addGeometry(Part.LineSegment(App.Vector(0, 0, 0), App.Vector(0, 1, 0)), False)
            pad_sketch = self._add_sketch(doc, body, "PadSketch", _rectangle(-5, -5, 5, 5))
            pad = body.newObject("PartDesign::Pad", "Pad")
            pad.Profile = pad_sketch
            pad.Length = 1.0
            body.Group = [pad_sketch, pad, profile, spine]
            body.Tip = pad
            recompute_document(doc)
            feature = self._run_command(
                doc,
                body,
                "PartDesign_SubtractivePipe",
                "SubtractivePipe",
                [profile, spine],
            )
            self._assert_feature(doc, body, feature, 100 - math.pi)
        elif case == "AdditiveLoft":
            profile = self._add_sketch(doc, body, "Profile", _rectangle(0, 0, 1, 1))
            section = self._add_sketch(doc, body, "Section", _rectangle(0, 0, 1, 1), z=1)
            recompute_document(doc)
            feature = self._run_command(
                doc,
                body,
                "PartDesign_AdditiveLoft",
                "AdditiveLoft",
                [profile, section],
            )
            self._assert_feature(doc, body, feature, 1.0)
        elif case == "SubtractiveLoft":
            pad_sketch = self._add_sketch(doc, body, "PadSketch", _rectangle(-5, -5, 5, 5))
            pad = body.newObject("PartDesign::Pad", "Pad")
            pad.Profile = pad_sketch
            pad.Length = 10.0
            profile = self._add_sketch(doc, body, "Profile", _rectangle(0, 0, 2, 2))
            section = self._add_sketch(doc, body, "Section", _rectangle(0, 0, 2, 2), z=10)
            body.Group = [pad_sketch, pad, profile, section]
            body.Tip = pad
            recompute_document(doc)
            feature = self._run_command(
                doc,
                body,
                "PartDesign_SubtractiveLoft",
                "SubtractiveLoft",
                [profile, section],
            )
            self._assert_feature(doc, body, feature, 1000 - 40)
        elif case == "AdditiveHelix":
            profile = self._add_sketch(
                doc,
                body,
                "Profile",
                [Part.Circle(App.Vector(5, 0, 0), App.Vector(0, 0, 1), 1)],
            )
            recompute_document(doc)
            feature = self._run_command(
                doc,
                body,
                "PartDesign_AdditiveHelix",
                "AdditiveHelix",
                [profile],
            )
            self._assert_feature(doc, body, feature)
            self.assertGreater(feature.Shape.Volume, 0)
        elif case == "SubtractiveHelix":
            base = body.newObject("PartDesign::AdditiveBox", "Base")
            base.Length = 20
            base.Width = 40
            base.Height = 20
            base.Placement.Base = App.Vector(-10, -5, -10)
            profile = self._add_sketch(
                doc,
                body,
                "Profile",
                [Part.Circle(App.Vector(5, 0, 0), App.Vector(0, 0, 1), 1)],
            )
            body.Group = [base, profile]
            body.Tip = base
            recompute_document(doc)
            feature = self._run_command(
                doc,
                body,
                "PartDesign_SubtractiveHelix",
                "SubtractiveHelix",
                [profile],
            )
            self._assert_feature(doc, body, feature)
            self.assertLess(feature.Shape.Volume, 16000)
            self.assertGreater(feature.Shape.Volume, 0)
        elif case == "Mirrored":
            base = body.newObject("PartDesign::AdditiveBox", "Base")
            base.Length = base.Width = base.Height = 10
            recompute_document(doc)
            feature = self._run_command(
                doc,
                body,
                "PartDesign_Mirrored",
                "Mirrored",
                [base],
            )
            self._assert_feature(doc, body, feature, 2000)
        elif case == "Boolean":
            feature = self._run_command(
                doc,
                body,
                "PartDesign_Boolean",
                "Boolean",
                [],
            )
            self.assertIsNotNone(feature)
            self.assertIn(feature, body.Group)
            self.assertNotIn("Invalid", feature.State, feature.getStatusString())

    def testDirectMirrorPlaneSelection(self):
        foreign_doc, foreign_body = self._new_body("ForeignMirrorPlane")
        self.addCleanup(self._close_document, foreign_doc)
        foreign_plane = next(
            obj for obj in foreign_body.Origin.OriginFeatures if obj.TypeId == "App::Plane"
        )
        recompute_document(foreign_doc)
        doc, body = self._new_body("DirectMirrorPlane")
        settled = False
        try:
            base = body.newObject("PartDesign::AdditiveBox", "Base")
            base.Length = base.Width = base.Height = 10
            recompute_document(doc)
            feature = self._run_command(doc, body, "PartDesign_Mirrored", "Mirrored", [base])
            self._assert_feature(doc, body, feature, 2000)

            default_plane = feature.MirrorPlane[0]
            planes = [obj for obj in body.Origin.OriginFeatures if obj.TypeId == "App::Plane"]
            plane = next(obj for obj in planes if obj.Name == "XZ_Plane")
            if plane == default_plane:
                plane = next(obj for obj in planes if obj.Name == "YZ_Plane")
            unrelated = next(obj for obj in body.Origin.OriginFeatures if obj.TypeId == "App::Line")
            self.assertTrue(plane.ViewObject.isVisible())
            self.assertNotEqual(plane, default_plane)

            Gui.Selection.clearSelection()
            Gui.Selection.addSelection(unrelated)
            self.assertIn(unrelated, Gui.Selection.getSelection())
            self.assertEqual(feature.MirrorPlane[0], default_plane)
            self.assertTrue(all(not sub for sub in feature.MirrorPlane[1]))

            Gui.Selection.clearSelection()
            Gui.Selection.addSelection(foreign_plane)
            self.assertIn(foreign_plane, Gui.Selection.getSelection(foreign_doc.Name))
            self.assertEqual(feature.MirrorPlane[0], default_plane)
            self.assertTrue(all(not sub for sub in feature.MirrorPlane[1]))

            loop = QtCore.QEventLoop()
            timeout = QtCore.QTimer()
            timeout.setSingleShot(True)
            timeout.timeout.connect(loop.quit)
            recomputed = threading.Event()

            class RecomputeObserver:
                def slotRecomputedObject(self, obj):
                    if obj == feature:
                        recomputed.set()
                        loop.quit()

            observer = RecomputeObserver()
            App.addDocumentObserver(observer)
            try:
                Gui.Selection.clearSelection()
                Gui.Selection.addSelection(plane)
                self.assertIn(plane, Gui.Selection.getSelection())
                self.assertEqual(feature.MirrorPlane[0], plane)
                self.assertTrue(all(not sub for sub in feature.MirrorPlane[1]))
                if not recomputed.is_set():
                    timeout.start(10000)
                    loop.exec_()
                self.assertTrue(recomputed.is_set(), "mirror preview did not recompute")
            finally:
                timeout.stop()
                App.removeDocumentObserver(observer)

            self._assert_feature(doc, body, feature, 2000)
            bounds = feature.Shape.BoundBox
            if plane.Name == "XZ_Plane":
                self.assertAlmostEqual(bounds.YMin, -10)
                self.assertAlmostEqual(bounds.XMin, 0)
            else:
                self.assertAlmostEqual(bounds.XMin, -10)
                self.assertAlmostEqual(bounds.YMin, 0)

            self._wait_feature_computed(doc, feature)
            self.assertTrue(default_plane.ViewObject.isVisible())
            update_view = Gui.getMainWindow().findChild(QtGui.QCheckBox, "checkBoxUpdateView")
            self.assertIsNotNone(update_view)
            update_view.setChecked(False)
            self.assertFalse(update_view.isChecked())
            combo = Gui.getMainWindow().findChild(QtGui.QComboBox, "comboPlane")
            self.assertIsNotNone(combo)
            previous_index = combo.currentIndex()
            previous_shape = feature.Shape
            recomputed.clear()
            App.addDocumentObserver(observer)
            try:
                Gui.Selection.clearSelection()
                Gui.Selection.addSelection(default_plane)
                self.assertIn(default_plane, Gui.Selection.getSelection())
                self.assertEqual(feature.MirrorPlane[0], default_plane)
                self.assertTrue(all(not sub for sub in feature.MirrorPlane[1]))
                self.assertNotEqual(combo.currentIndex(), previous_index)
                self.assertTrue(feature.Shape.isEqual(previous_shape))
                self.assertFalse(recomputed.is_set())
                Gui.Control.activeTaskDialog().accept()
                if not recomputed.is_set():
                    timeout.start(10000)
                    loop.exec_()
                self.assertTrue(recomputed.is_set(), "accepted mirror did not recompute")
            finally:
                timeout.stop()
                App.removeDocumentObserver(observer)
            _settle_presentation(doc, 30)
            settled = True
            self.assertEqual(feature.MirrorPlane[0], default_plane)
            self.assertTrue(all(not sub for sub in feature.MirrorPlane[1]))
            self._assert_feature(doc, body, feature, 2000)
            self.assertFalse(feature.Shape.isEqual(previous_shape))
        finally:
            if not settled:
                _settle_presentation(doc, 30)
            self._close_document(doc)

        doc, body = self._new_body("MirrorUnrelatedSelection")
        try:
            base = body.newObject("PartDesign::AdditiveBox", "Base")
            base.Length = base.Width = base.Height = 10
            recompute_document(doc)
            feature = self._run_command(doc, body, "PartDesign_Mirrored", "Mirrored", [base])
            default_plane = feature.MirrorPlane[0]
            plane = next(
                obj for obj in body.Origin.OriginFeatures
                if obj.TypeId == "App::Plane" and obj != default_plane
            )
            unrelated = next(obj for obj in body.Origin.OriginFeatures if obj.TypeId == "App::Line")

            Gui.Selection.clearSelection()
            Gui.Selection.addSelection(unrelated)
            self.assertIn(unrelated, Gui.Selection.getSelection())
            self.assertEqual(feature.MirrorPlane[0], default_plane)
            self.assertTrue(all(not sub for sub in feature.MirrorPlane[1]))

            add_button = Gui.getMainWindow().findChild(QtGui.QPushButton, "buttonAddFeature")
            self.assertIsNotNone(add_button)
            self.assertTrue(add_button.isEnabled())
            add_button.click()
            self.assertTrue(add_button.isChecked())

            loop = QtCore.QEventLoop()
            timeout = QtCore.QTimer()
            timeout.setSingleShot(True)
            timeout.timeout.connect(loop.quit)
            recomputed = threading.Event()

            class RecomputeObserver:
                def slotRecomputedObject(self, obj):
                    if obj == feature:
                        recomputed.set()
                        loop.quit()

            observer = RecomputeObserver()
            App.addDocumentObserver(observer)
            try:
                Gui.Selection.addSelection(plane)
                self.assertIn(plane, Gui.Selection.getSelection())
                self.assertEqual(feature.MirrorPlane[0], plane)
                self.assertTrue(all(not sub for sub in feature.MirrorPlane[1]))
                self.assertFalse(add_button.isChecked())
                if not recomputed.is_set():
                    timeout.start(10000)
                    loop.exec_()
                self.assertTrue(recomputed.is_set(), "mirror preview did not recompute")
            finally:
                timeout.stop()
                App.removeDocumentObserver(observer)
        finally:
            self._close_document(doc)

    def testFinishFeatureBusyLaneReportsRecompute(self):
        doc, body = self._new_body("BusyFinishFeature")
        try:
            sketch = self._add_sketch(
                doc,
                body,
                "Profile",
                [Part.Circle(App.Vector(), App.Vector(0, 0, 1), 5)],
            )
            blocker = doc.addObject("App::FeaturePython", "LaneBlocker")
            recompute_document(doc)

            done = threading.Event()
            state = {}

            class BusyObserver:
                def slotRecomputedObject(self, obj):
                    if obj.Name != "LaneBlocker":
                        return
                    try:
                        Gui.Selection.clearSelection()
                        Gui.Selection.addSelection(sketch)
                        sys.stderr.flush()
                        captured = tempfile.TemporaryFile(mode="w+b")
                        stderr_copy = os.dup(2)
                        os.dup2(captured.fileno(), 2)
                        try:
                            Gui.runCommand("PartDesign_Pad")
                        finally:
                            sys.stderr.flush()
                            os.dup2(stderr_copy, 2)
                            os.close(stderr_copy)
                        captured.seek(0)
                        state["warnings"] = captured.read().decode("utf-8", errors="replace")
                        captured.close()
                        state["feature"] = doc.getObject("Pad")
                    except BaseException as exc:
                        state["error"] = exc
                    finally:
                        done.set()

            observer = BusyObserver()
            App.addDocumentObserver(observer)
            blocker.touch()
            handle = doc.recomputeAsync([blocker])
            try:
                _pump_gui_until(done.is_set, 10)
                if "error" in state:
                    raise state["error"]
                self.assertIn(
                    "Document recompute is already in progress",
                    state["warnings"],
                )
                feature = state["feature"]
                self.assertIsNotNone(feature)
                self.assertIn(feature, body.Group)
                self.assertIs(feature.Profile[0], sketch)
                self.assertTrue(handle.wait(5.0)["terminal"])
            finally:
                App.removeDocumentObserver(observer)
                _settle_presentation(doc, 10)
        finally:
            self._close_document(doc)

    def testMultiTransformUpdateView(self):
        def shape_signature(shape):
            box = shape.BoundBox
            return (
                round(shape.Volume, 6),
                round(box.XMin, 6),
                round(box.YMin, 6),
                round(box.ZMin, 6),
                round(box.XMax, 6),
                round(box.YMax, 6),
                round(box.ZMax, 6),
            )

        class RecomputeObserver:
            def __init__(self, doc_name):
                self.doc_name = doc_name
                self.submitted = 0
                self.recomputed = 0
                self.on_event = None

            def slotBeforeRecomputeDocument(self, doc):
                if doc.Name != self.doc_name:
                    return
                self.submitted += 1
                if self.on_event is not None:
                    self.on_event()

            def slotRecomputedDocument(self, doc):
                if doc.Name != self.doc_name:
                    return
                self.recomputed += 1
                if self.on_event is not None:
                    self.on_event()

        def failure_timer(loop):
            timer = QtCore.QTimer()
            timer.setSingleShot(True)
            timer.timeout.connect(loop.quit)
            timer.start(max(1, int(scaled_timeout(30.0) * 1000)))
            return timer

        def wait_for_observer_event(observer, counter, baseline, trigger, message):
            loop = QtCore.QEventLoop()

            def on_event():
                if getattr(observer, counter) > baseline:
                    loop.quit()

            observer.on_event = on_event
            timeout = failure_timer(loop)
            try:
                trigger()
                if getattr(observer, counter) <= baseline:
                    loop.exec()
            finally:
                timeout.stop()
                timeout.deleteLater()
                observer.on_event = None
            if getattr(observer, counter) <= baseline:
                self.fail(message)

        def check_update_view(disable_before_open, scaled=False):
            doc = None
            try:
                doc, body = self._new_body("MultiTransformUpdateView")
                sketch = self._add_sketch(doc, body, "Profile", _rectangle(0, 0, 10, 10))
                recompute_document(doc)
                pad = body.newObject("PartDesign::Pad", "Pad")
                pad.Profile = sketch
                pad.Length = 1.0
                recompute_document(doc)
                if scaled:
                    child = body.newObject("PartDesign::Scaled", "Scale")
                else:
                    child = body.newObject("PartDesign::LinearPattern", "Pattern")
                    child.Direction = (sketch, ["H_Axis"])
                    child.Length = 30.0
                    child.Occurrences = 2
                multi = body.newObject("PartDesign::MultiTransform", "MultiTransform")
                multi.Originals = [pad]
                multi.Transformations = [child]
                body.Tip = multi
                recompute_document(doc)
                self.assertTrue(multi.Shape.isValid())
                self.assertAlmostEqual(multi.Shape.Volume, 800.0 if scaled else 200.0, places=3)
                before_signature = shape_signature(multi.Shape)

                Gui.Selection.clearSelection()
                Gui.activeDocument().setEdit(multi.Name)
                self.assertTrue(Gui.Control.activeDialog())
                task = next(
                    widget
                    for widget in Gui.Control.activeTaskDialog().getDialogContent()
                    if widget.findChild(QtGui.QCheckBox, "checkBoxUpdateView") is not None
                )
                update = task.findChild(QtGui.QCheckBox, "checkBoxUpdateView")
                self.assertIsNotNone(update)
                self.assertTrue(update.isChecked())
                features = task.findChild(QtGui.QListWidget, "listTransformFeatures")
                self.assertIsNotNone(features)
                if disable_before_open:
                    update.setChecked(False)
                features.setCurrentRow(0)
                features.activated.emit(features.model().index(0, 0))
                sub = task.findChild(QtGui.QWidget, "subFeatureWidget")
                self.assertIsNotNone(sub)
                placeholder = (
                    sub if scaled else sub.findChild(QtGui.QWidget, "parametersWidgetPlaceholder")
                )
                self.assertIsNotNone(placeholder)
                spin = placeholder.findChild(QtGui.QSpinBox, "spinOccurrences")
                self.assertIsNotNone(spin)
                if scaled:
                    factor = placeholder.findChild(QtGui.QWidget, "spinFactor")
                    self.assertIsNotNone(factor)
                    observer = RecomputeObserver(doc.Name)
                    App.addDocumentObserver(observer)
                    try:
                        self.assertTrue(factor.setProperty("rawValue", 3.0))
                        self.assertAlmostEqual(factor.property("rawValue"), 3.0)
                        self.assertEqual(spin.text(), "2")
                        spin.stepUp()
                        self.assertEqual(spin.text(), "3")
                        self.assertEqual(observer.submitted, 0)
                        self.assertEqual(observer.recomputed, 0)
                        self.assertEqual(shape_signature(multi.Shape), before_signature)
                        self.assertAlmostEqual(child.Factor, 3.0)
                        self.assertEqual(child.Occurrences, 3)
                        wait_for_observer_event(
                            observer,
                            "recomputed",
                            observer.recomputed,
                            lambda: Gui.Control.activeTaskDialog().accept(),
                            "timed out waiting for the accepted scale recompute",
                        )
                        self.assertAlmostEqual(child.Factor, 3.0)
                        self.assertEqual(child.Occurrences, 3)
                        self.assertTrue(multi.Shape.isValid())
                        self.assertAlmostEqual(multi.Shape.Volume, 2700.0, places=3)
                    finally:
                        App.removeDocumentObserver(observer)
                    return
                timers = [
                    candidate
                    for candidate in task.findChildren(QtCore.QTimer)
                    if candidate.isSingleShot()
                    and "TaskPatternParameters"
                    in candidate.parent().metaObject().className()
                ]
                self.assertEqual(len(timers), 1)
                timer = timers[0]
                self.assertGreater(timer.interval(), 0)
                observer = RecomputeObserver(doc.Name)
                App.addDocumentObserver(observer)
                try:
                    submitted_before = observer.submitted
                    if not disable_before_open:
                        spin.stepUp()
                        self.assertTrue(timer.isActive(), "enabled edit did not schedule a preview")
                        update.setChecked(False)
                        self.assertFalse(
                            timer.isActive(), "disabling updates did not cancel preview"
                        )
                    self.assertFalse(update.isChecked())
                    spin.stepUp()
                    expected_occurrences = 3 if disable_before_open else 4
                    self.assertEqual(child.Occurrences, expected_occurrences)
                    self.assertFalse(timer.isActive(), "blocked edit scheduled a preview")
                    self.assertEqual(
                        observer.submitted,
                        submitted_before,
                        "child recompute was submitted while Update view was off",
                    )
                    self.assertEqual(observer.recomputed, 0)
                    self.assertEqual(shape_signature(multi.Shape), before_signature)

                    recomputed_before = observer.recomputed
                    wait_for_observer_event(
                        observer,
                        "recomputed",
                        recomputed_before,
                        lambda: update.setChecked(True),
                        "timed out waiting for the document recompute",
                    )
                    self.assertEqual(observer.submitted, submitted_before + 1)
                    self.assertEqual(observer.recomputed, recomputed_before + 1)
                    self.assertTrue(update.isChecked())
                    self.assertTrue(multi.Shape.isValid())
                    self.assertNotEqual(shape_signature(multi.Shape), before_signature)
                    self.assertAlmostEqual(
                        multi.Shape.Volume, expected_occurrences * 100.0, places=3
                    )
                finally:
                    App.removeDocumentObserver(observer)
            finally:
                if doc is not None:
                    _settle_presentation(doc, 30)
                    if Gui.Control.activeDialog():
                        Gui.Control.closeDialog(Gui.getDocument(doc.Name))
                        _settle_presentation(doc, 30)
                self._close_document(doc)

        for disable_before_open in (True, False):
            with self.subTest(disable_before_open=disable_before_open):
                check_update_view(disable_before_open)

        with self.subTest(transform="scale", disable_before_open=True):
            check_update_view(True, scaled=True)

        def check_reference_selection(kind):
            doc = None
            try:
                doc, body = self._new_body("MultiTransformReference")
                sketch = self._add_sketch(doc, body, "Profile", _rectangle(0, 0, 10, 10))
                recompute_document(doc)
                pad = body.newObject("PartDesign::Pad", "Pad")
                pad.Profile = sketch
                pad.Length = 1.0
                recompute_document(doc)
                if kind == "pattern":
                    child = body.newObject("PartDesign::LinearPattern", "Pattern")
                    child.Direction = (sketch, ["H_Axis"])
                    child.Length = 30.0
                    child.Occurrences = 2
                    combo_name, element = "comboDirection", "Edge1"
                else:
                    child = body.newObject("PartDesign::Mirrored", "Mirror")
                    child.MirrorPlane = (sketch, ["V_Axis"])
                    combo_name, element = "comboPlane", "Face1"
                multi = body.newObject("PartDesign::MultiTransform", "MultiTransform")
                multi.Originals = [pad]
                multi.Transformations = [child]
                body.Tip = multi
                recompute_document(doc)

                Gui.Selection.clearSelection()
                Gui.activeDocument().setEdit(multi.Name)
                task = next(
                    widget
                    for widget in Gui.Control.activeTaskDialog().getDialogContent()
                    if widget.findChild(QtGui.QCheckBox, "checkBoxUpdateView") is not None
                )
                update = task.findChild(QtGui.QCheckBox, "checkBoxUpdateView")
                features = task.findChild(QtGui.QListWidget, "listTransformFeatures")
                observer = RecomputeObserver(doc.Name)
                App.addDocumentObserver(observer)
                try:
                    # Cover re-enabling with no child task open.
                    update.setChecked(False)
                    multi.touch()
                    wait_for_observer_event(
                        observer,
                        "recomputed",
                        observer.recomputed,
                        lambda: update.setChecked(True),
                        "timed out waiting for the parent preview",
                    )
                    features.setCurrentRow(0)
                    features.activated.emit(features.model().index(0, 0))
                    sub = task.findChild(QtGui.QWidget, "subFeatureWidget")
                    combo = sub.findChild(QtGui.QComboBox, combo_name)
                    self.assertIsNotNone(combo)
                    # ComboLinks uses -3 for the explicit Select reference action.
                    reference_index = combo.findData(-3)
                    self.assertGreaterEqual(reference_index, 0)

                    def request_reference():
                        combo.setCurrentIndex(reference_index)
                        combo.activated[int].emit(reference_index)

                    def select_reference(subname):
                        Gui.Selection.addSelection(doc.Name, pad.Name, subname)

                    def enter_reference_selection():
                        if kind == "mirror":
                            # Entering mirror selection requests a preview. Touch the
                            # parent so this is a real recompute even on the baseline.
                            multi.touch()
                            wait_for_observer_event(
                                observer,
                                "recomputed",
                                observer.recomputed,
                                request_reference,
                                "timed out entering mirror reference selection",
                            )
                        else:
                            request_reference()

                    enter_reference_selection()
                    multi.touch()
                    wait_for_observer_event(
                        observer,
                        "recomputed",
                        observer.recomputed,
                        lambda: select_reference(element),
                        "timed out waiting for the reference preview",
                    )
                    selected = child.Direction if kind == "pattern" else child.MirrorPlane
                    self.assertEqual(selected[0], pad)
                    self.assertIn(element, selected[1])

                    if kind == "mirror":
                        submitted_before = observer.submitted
                        recomputed_before = observer.recomputed
                        update.setChecked(False)
                        request_reference()
                    else:
                        enter_reference_selection()
                        update.setChecked(False)
                    next_element = "Edge2" if kind == "pattern" else "Face2"
                    select_reference(next_element)
                    selected = child.Direction if kind == "pattern" else child.MirrorPlane
                    self.assertEqual(selected[0], pad)
                    self.assertIn(next_element, selected[1])

                    if kind == "mirror":
                        self.assertEqual(observer.submitted, submitted_before)
                        self.assertEqual(observer.recomputed, recomputed_before)

                        # Leave the chooser on its empty Select reference entry.
                        saved_reference = (selected[0], tuple(selected[1]))
                        request_reference()
                        self.assertEqual(combo.itemData(combo.currentIndex()), -3)
                        self.assertEqual(observer.submitted, submitted_before)
                        self.assertEqual(observer.recomputed, recomputed_before)

                        def enable_with_empty_reference():
                            update.setChecked(True)
                            current = child.MirrorPlane
                            self.assertEqual((current[0], tuple(current[1])), saved_reference)

                        wait_for_observer_event(
                            observer,
                            "recomputed",
                            recomputed_before,
                            enable_with_empty_reference,
                            "timed out re-enabling the mirror preview",
                        )
                        self.assertEqual(observer.submitted, submitted_before + 1)
                        self.assertEqual(observer.recomputed, recomputed_before + 1)
                finally:
                    App.removeDocumentObserver(observer)
            finally:
                if doc is not None:
                    _settle_presentation(doc, 30)
                    if Gui.Control.activeDialog():
                        Gui.Control.closeDialog(Gui.getDocument(doc.Name))
                        _settle_presentation(doc, 30)
                self._close_document(doc)

        for kind in ("pattern", "mirror"):
            with self.subTest(reference_kind=kind):
                check_reference_selection(kind)

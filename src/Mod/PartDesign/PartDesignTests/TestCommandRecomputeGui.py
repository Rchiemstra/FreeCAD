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

# SPDX-License-Identifier: LGPL-2.1-or-later
"""**************************************************************************
*                                                                          *
*   Copyright (c) 2024 Ondsel <development@ondsel.com>                     *
*                                                                          *
*   This file is part of FreeCAD.                                          *
*                                                                          *
*   FreeCAD is free software: you can redistribute it and/or modify it     *
*   under the terms of the GNU Lesser General Public License as            *
*   published by the Free Software Foundation, either version 2.1 of the   *
*   License, or (at your option) any later version.                        *
*                                                                          *
*   FreeCAD is distributed in the hope that it will be useful, but         *
*   WITHOUT ANY WARRANTY; without even the implied warranty of             *
*   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU       *
*   Lesser General Public License for more details.                        *
*                                                                          *
*   You should have received a copy of the GNU Lesser General Public       *
*   License along with FreeCAD. If not, see                                *
*   <https://www.gnu.org/licenses/>.                                       *
*                                                                          *
***************************************************************************/"""

import os
import tempfile
import threading
import time
import unittest
import warnings
import zipfile

import FreeCAD
import FreeCADGui
from PySide6 import QtCore, QtWidgets

from Test.GuiRecompute import (
    close_document,
    recompute_document,
    save_document_as,
    scaled_timeout,
    touch_on_owner_thread,
    undo_document,
    wait_for_mutation_ready,
    write_recovery_snapshot,
)

# ---------------------------------------------------------------------------
# define the functions to test the FreeCAD Gui Document code
# ---------------------------------------------------------------------------


class _WorkerFinishedSignal(QtCore.QObject):
    finished = QtCore.Signal()


class TestGuiDocument(unittest.TestCase):
    def setUp(self):
        # Create a new document
        self.doc = FreeCAD.newDocument("TestDoc")

    def tearDown(self):
        # Close the document
        if self.doc is not None and self.doc.Name in FreeCAD.listDocuments():
            close_document(self.doc)

    def testForeignThreadPythonAddRemoveAreRefusedBeforeSideEffects(self):
        target = self.doc.addObject("Part::Feature", "StructuralTarget")
        before = tuple(obj.Name for obj in self.doc.Objects)
        proxy_calls = []

        class Proxy:
            @property
            def __object__(self):
                proxy_calls.append("read __object__")
                return None

            def attach(self, obj):
                proxy_calls.append("attach")

        proxy = Proxy()
        results = []
        finished = threading.Event()

        def worker():
            try:
                for name, action in (
                    ("add", lambda: self.doc.addObject("Part::Feature", "ForeignObject")),
                    ("add-invalid", lambda: self.doc.addObject("NotARegisteredType", "Invalid")),
                    ("add-proxy", lambda: self.doc.addObject(
                        "Part::FeaturePython", "ForeignProxy", proxy, None, True)),
                    ("remove-name", lambda: self.doc.removeObject("StructuralTarget")),
                    ("remove-missing", lambda: self.doc.removeObject("NoSuchObject")),
                    ("remove-object", lambda: self.doc.removeObject(target)),
                ):
                    try:
                        action()
                    except Exception as error:
                        results.append((name, error))
                    else:
                        results.append((name, None))
            finally:
                finished.set()

        thread = threading.Thread(target=worker, daemon=True)
        thread.start()
        self.assertTrue(finished.wait(scaled_timeout(10)), "structural calls did not return")
        thread.join(timeout=scaled_timeout(10))
        self.assertFalse(thread.is_alive())
        self.assertEqual([name for name, _ in results],
                         ["add", "add-invalid", "add-proxy", "remove-name",
                          "remove-missing", "remove-object"])
        for name, error in results:
            with self.subTest(operation=name):
                self.assertIsInstance(error, RuntimeError)
                self.assertIn("foreign thread", str(error))
        self.assertEqual(proxy_calls, [])
        self.assertEqual(tuple(obj.Name for obj in self.doc.Objects), before)
        self.assertIs(self.doc.getObject("StructuralTarget"), target)

    def testForeignThreadStructuralHelpersAreRefusedBeforeSideEffects(self):
        target = self.doc.addObject("Part::Feature", "StructuralHelperTarget")
        group = self.doc.addObject("App::DocumentObjectGroup", "StructuralHelperGroup")
        child = self.doc.addObject("Part::Feature", "StructuralHelperChild")
        group.addObject(child)
        source = FreeCAD.newDocument("StructuralHelperSource")
        try:
            move_source = source.addObject("Part::Feature", "StructuralHelperMoveSource")
            with tempfile.TemporaryDirectory() as directory:
                archive = os.path.join(directory, "StructuralHelperSource.FCStd")
                save_document_as(source, archive)
                objects_before = tuple(obj.Name for obj in self.doc.Objects)
                group_before = tuple(obj.Name for obj in group.Group)
                source_before = tuple(obj.Name for obj in source.Objects)
                results = []
                finished = threading.Event()

                def worker():
                    try:
                        for name, action in (
                            ("merge-project", lambda: self.doc.mergeProject(archive)),
                            ("copy-object", lambda: self.doc.copyObject(target)),
                            ("move-object", lambda: self.doc.moveObject(move_source)),
                            ("group-new-object", lambda: group.newObject(
                                "Part::Feature", "StructuralHelperCreated")),
                            ("group-remove-objects-from-document",
                             group.removeObjectsFromDocument),
                            ("clear-document", self.doc.clearDocument),
                        ):
                            try:
                                action()
                            except Exception as error:
                                results.append((name, error))
                            else:
                                results.append((name, None))
                    finally:
                        finished.set()

                thread = threading.Thread(target=worker, daemon=True)
                thread.start()
                self.assertTrue(
                    finished.wait(scaled_timeout(10)),
                    "structural helper calls did not return",
                )
                thread.join(timeout=scaled_timeout(10))
                self.assertFalse(thread.is_alive())
                self.assertEqual(
                    [name for name, _ in results],
                    [
                        "merge-project",
                        "copy-object",
                        "move-object",
                        "group-new-object",
                        "group-remove-objects-from-document",
                        "clear-document",
                    ],
                )
                for name, error in results:
                    with self.subTest(operation=name):
                        self.assertIsInstance(error, RuntimeError)
                        self.assertIn("foreign thread", str(error))
                self.assertEqual(
                    tuple(obj.Name for obj in self.doc.Objects), objects_before
                )
                self.assertEqual(tuple(obj.Name for obj in group.Group), group_before)
                self.assertIs(self.doc.getObject("StructuralHelperTarget"), target)
                self.assertEqual(
                    tuple(obj.Name for obj in source.Objects), source_before
                )
                self.assertIs(
                    source.getObject("StructuralHelperMoveSource"), move_source
                )
                self.assertIsNone(self.doc.getObject("StructuralHelperMoveSource"))
        finally:
            close_document(source)

    def testForeignThreadImportLinksRestoreLoadAreRefusedBeforeSideEffects(self):
        from Test.GuiRecompute import _pump_gui_until

        target = self.doc.addObject("Part::Feature", "RestoreTarget")
        source = FreeCAD.newDocument("ImportLinksSource")
        other = FreeCAD.newDocument("LoadOtherSource")
        try:
            source_obj = source.addObject("Part::Feature", "LinkedSourceObject")
            other.addObject("Part::Feature", "LoadedOtherObject")
            with tempfile.TemporaryDirectory() as directory:
                source_archive = os.path.join(directory, "ImportLinksSource.FCStd")
                other_archive = os.path.join(directory, "LoadOtherSource.FCStd")
                doc_archive = os.path.join(directory, "RestoreTarget.FCStd")
                save_document_as(source, source_archive)
                save_document_as(other, other_archive)
                close_document(other)
                other = None
                save_document_as(self.doc, doc_archive)

                unsaved = self.doc.addObject("Part::Feature", "UnsavedBeforeRestore")
                link = self.doc.addObject("App::Link", "ExternalLink")
                link.LinkedObject = source_obj
                recompute_document(self.doc)
                recompute_document(source)

                filename_before = self.doc.FileName
                objects_before = tuple(obj.Name for obj in self.doc.Objects)
                source_before = tuple(obj.Name for obj in source.Objects)
                results = []
                finished = threading.Event()

                def worker():
                    try:
                        for name, action in (
                            ("import-links-default", self.doc.importLinks),
                            ("import-links-explicit", lambda: self.doc.importLinks([link])),
                            ("restore", self.doc.restore),
                            ("load", lambda: self.doc.load(other_archive)),
                        ):
                            try:
                                action()
                            except Exception as error:
                                results.append((name, error))
                            else:
                                results.append((name, None))
                    finally:
                        finished.set()

                thread = threading.Thread(target=worker, daemon=True)
                thread.start()
                _pump_gui_until(finished.is_set, 10)
                thread.join(timeout=scaled_timeout(10))
                self.assertFalse(thread.is_alive(), "foreign calls did not return")
                self.assertEqual(
                    [name for name, _ in results],
                    ["import-links-default", "import-links-explicit", "restore", "load"],
                )
                for name, error in results:
                    with self.subTest(operation=name):
                        self.assertIsInstance(error, RuntimeError)
                        self.assertIn("foreign thread", str(error))

                self.assertEqual(self.doc.FileName, filename_before)
                self.assertEqual(
                    tuple(obj.Name for obj in self.doc.Objects), objects_before
                )
                self.assertIs(self.doc.getObject("RestoreTarget"), target)
                self.assertIs(self.doc.getObject("UnsavedBeforeRestore"), unsaved)
                self.assertIs(link.LinkedObject, source_obj)
                self.assertIsNone(self.doc.getObject("LinkedSourceObject"))
                self.assertIsNone(self.doc.getObject("LoadedOtherObject"))
                self.assertEqual(
                    tuple(obj.Name for obj in source.Objects), source_before
                )

                # GUI-thread calls keep working.
                imported = self.doc.importLinks([link])
                self.assertEqual(len(imported), 1)
                self.assertEqual(imported[0].Document, self.doc)
                self.assertEqual(link.LinkedObject.Document, self.doc)

                self.doc.restore()
                self.assertIsNotNone(self.doc.getObject("RestoreTarget"))
                self.assertIsNone(self.doc.getObject("UnsavedBeforeRestore"))
                self.assertIsNone(self.doc.getObject("ExternalLink"))
                self.assertIsNone(self.doc.getObject("LinkedSourceObject"))

                self.doc.load(other_archive)
                self.assertTrue(os.path.samefile(self.doc.FileName, other_archive))
                self.assertIsNotNone(self.doc.getObject("LoadedOtherObject"))
                self.assertIsNone(self.doc.getObject("RestoreTarget"))
                recompute_document(self.doc)
        finally:
            if other is not None and other.Name in FreeCAD.listDocuments():
                close_document(other)
            if source.Name in FreeCAD.listDocuments():
                close_document(source)

    def testGuiPythonAddRemoveAndUndoStillWork(self):
        self.doc.UndoMode = 1
        target = self.doc.addObject("Part::Feature", "GuiStructuralTarget")
        self.doc.clearUndos()
        self.doc.openTransaction("GUI remove")
        self.doc.removeObject(target.Name)
        self.doc.commitTransaction()
        self.assertIsNone(self.doc.getObject("GuiStructuralTarget"))
        undo_document(self.doc)
        self.assertIsNotNone(self.doc.getObject("GuiStructuralTarget"))
        self.doc.openTransaction("GUI add")
        self.doc.addObject("Part::Feature", "GuiStructuralAdded")
        self.doc.commitTransaction()
        self.assertIsNotNone(self.doc.getObject("GuiStructuralAdded"))
        undo_document(self.doc)
        self.assertIsNone(self.doc.getObject("GuiStructuralAdded"))

    def testForeignThreadTransactionControlIsRefused(self):
        self.doc.UndoMode = 1
        target = self.doc.addObject("Part::Feature", "TransactionTarget")
        self.doc.clearUndos()
        self.doc.openTransaction("GUI transaction")
        target.Label = "changed in GUI transaction"
        history_before = (self.doc.UndoCount, self.doc.UndoNames)
        results = []
        finished = threading.Event()

        def worker():
            try:
                for name, action in (
                    ("open", lambda: self.doc.openTransaction("foreign")),
                    ("commit", self.doc.commitTransaction),
                    ("abort", self.doc.abortTransaction),
                ):
                    try:
                        action()
                    except Exception as error:
                        results.append((name, error))
                    else:
                        results.append((name, None))
            finally:
                finished.set()

        thread = threading.Thread(target=worker, daemon=True)
        thread.start()
        self.assertTrue(finished.wait(10), "transaction calls did not return")
        thread.join()
        self.assertEqual([name for name, _ in results], ["open", "commit", "abort"])
        for name, error in results:
            with self.subTest(operation=name):
                self.assertIsInstance(error, RuntimeError)
                self.assertIn("foreign thread", str(error))
        self.assertEqual(target.Label, "changed in GUI transaction")
        self.assertEqual((self.doc.UndoCount, self.doc.UndoNames), history_before)
        self.doc.commitTransaction()
        self.assertEqual(target.Label, "changed in GUI transaction")
        self.assertEqual(self.doc.UndoNames, ["GUI transaction"])
        self.doc.openTransaction("GUI abort")
        target.Label = "temporary change"
        self.doc.abortTransaction()
        self.assertEqual(target.Label, "changed in GUI transaction")
        self.assertEqual(self.doc.UndoNames, ["GUI transaction"])

    def testForeignThreadSetActiveTransactionIsRefused(self):
        from Test.GuiRecompute import _pump_gui_until

        self.doc.UndoMode = 1
        target = self.doc.addObject("Part::Feature", "TransactionTarget")
        initial_label = target.Label
        self.doc.clearUndos()
        FreeCAD.setActiveDocument(self.doc.Name)
        transaction_id = FreeCAD.setActiveTransaction("GUI transaction")
        self.assertIsNotNone(transaction_id)
        before = FreeCAD.getActiveTransaction()
        self.assertEqual(before, ("GUI transaction", transaction_id))
        results = []
        finished = threading.Event()

        def worker():
            try:
                results.append(FreeCAD.setActiveTransaction("foreign"))
            except Exception as error:
                results.append(error)
            finally:
                finished.set()

        try:
            thread = threading.Thread(target=worker, daemon=True)
            thread.start()
            _pump_gui_until(finished.is_set, 10)
            thread.join(timeout=scaled_timeout(10))
            self.assertFalse(thread.is_alive(), "setActiveTransaction did not return")
            self.assertEqual(len(results), 1)
            error = results[0]
            self.assertIsInstance(error, RuntimeError)
            self.assertIn("foreign thread", str(error))
            self.assertEqual(FreeCAD.getActiveTransaction(), before)
            self.assertEqual(self.doc.getBookedTransactionID(), transaction_id)
            self.assertEqual(target.Label, initial_label)
            self.assertEqual(self.doc.UndoCount, 0)
        finally:
            if FreeCAD.getActiveTransaction():
                FreeCAD.closeActiveTransaction(True)

    def testForeignThreadCloseActiveTransactionIsRefused(self):
        from Test.GuiRecompute import _pump_gui_until

        self.doc.UndoMode = 1
        target = self.doc.addObject("Part::Feature", "TransactionTarget")
        initial_label = target.Label
        self.doc.clearUndos()
        FreeCAD.setActiveDocument(self.doc.Name)
        transaction_id = FreeCAD.setActiveTransaction("GUI transaction")
        self.assertIsNotNone(transaction_id)
        target.Label = "changed in GUI transaction"
        before = FreeCAD.getActiveTransaction()
        history_before = (self.doc.UndoCount, self.doc.UndoNames, self.doc.RedoNames)
        results = []
        finished = threading.Event()

        def worker():
            try:
                for name, action in (
                    ("abort", lambda: FreeCAD.closeActiveTransaction(True)),
                    ("commit", lambda: FreeCAD.closeActiveTransaction(False, transaction_id)),
                ):
                    try:
                        action()
                    except Exception as error:
                        results.append((name, error))
                    else:
                        results.append((name, None))
            finally:
                finished.set()

        try:
            thread = threading.Thread(target=worker, daemon=True)
            thread.start()
            _pump_gui_until(finished.is_set, 10)
            thread.join(timeout=scaled_timeout(10))
            self.assertFalse(thread.is_alive(), "closeActiveTransaction did not return")
            self.assertEqual([name for name, _ in results], ["abort", "commit"])
            for name, error in results:
                with self.subTest(operation=name):
                    self.assertIsInstance(error, RuntimeError)
                    self.assertIn("foreign thread", str(error))
            self.assertEqual(FreeCAD.getActiveTransaction(), before)
            self.assertEqual(self.doc.getBookedTransactionID(), transaction_id)
            self.assertEqual(target.Label, "changed in GUI transaction")
            self.assertEqual(
                (self.doc.UndoCount, self.doc.UndoNames, self.doc.RedoNames), history_before)
        finally:
            if FreeCAD.getActiveTransaction():
                FreeCAD.closeActiveTransaction(True)
        self.assertEqual(target.Label, initial_label)

    def testForeignThreadTransactionLoopDuringGuiUpdates(self):
        self.doc.UndoMode = 1
        target = self.doc.addObject("Part::Feature", "LoopTarget")
        objects_before = tuple(obj.Name for obj in self.doc.Objects)
        self.doc.clearUndos()
        self.doc.openTransaction("GUI loop transaction")
        target.Label = "changed in GUI transaction"
        history_before = (self.doc.UndoCount, self.doc.UndoNames, self.doc.RedoNames)
        operations = (
            ("open", lambda: self.doc.openTransaction("foreign loop")),
            ("add", lambda: self.doc.addObject("Part::Feature", "ForeignLoopObject")),
            ("abort", self.doc.abortTransaction),
        )
        loops = 3
        steps = [step for _ in range(loops) for step in operations]
        expected = [name for name, _action in steps]
        barrier = threading.Barrier(2)
        results = []

        def worker():
            try:
                for name, action in steps:
                    barrier.wait(timeout=scaled_timeout(10))
                    try:
                        action()
                    except Exception as error:
                        results.append((name, error))
                    else:
                        results.append((name, None))
                        barrier.abort()
                        return
                    barrier.wait(timeout=scaled_timeout(10))
            except threading.BrokenBarrierError:
                return
            except BaseException as error:
                results.append(("worker", error))
                barrier.abort()

        thread = threading.Thread(target=worker, daemon=True)
        thread.start()
        try:
            for _name, _action in steps:
                barrier.wait(timeout=scaled_timeout(10))
                # Pump GUI work in lockstep with each foreign call.
                FreeCADGui.updateGui()
                barrier.wait(timeout=scaled_timeout(10))
        except threading.BrokenBarrierError:
            pass
        finally:
            barrier.abort()
            thread.join(timeout=scaled_timeout(10))
        self.assertFalse(thread.is_alive(), "foreign loop worker did not stop")
        self.assertFalse(
            [name for name, error in results if error is None],
            f"foreign thread call was unexpectedly accepted: {results}",
        )
        self.assertEqual(
            [name for name, _error in results], expected,
            f"foreign loop stopped before all steps: {results}",
        )
        for name, error in results:
            with self.subTest(operation=name):
                self.assertIsInstance(error, RuntimeError)
                self.assertIn("foreign thread", str(error))
        self.assertEqual(tuple(obj.Name for obj in self.doc.Objects), objects_before)
        self.assertIsNone(self.doc.getObject("ForeignLoopObject"))
        self.assertEqual(target.Label, "changed in GUI transaction")
        self.assertEqual(
            (self.doc.UndoCount, self.doc.UndoNames, self.doc.RedoNames), history_before)
        self.doc.commitTransaction()
        self.assertEqual(self.doc.UndoNames, ["GUI loop transaction"])
        self.assertEqual(target.Label, "changed in GUI transaction")

    def testCloseDocumentReportsFailedCommandImmediately(self):
        from types import SimpleNamespace
        from unittest.mock import patch
        from Test import GuiRecompute

        handle = SimpleNamespace(
            done=lambda: True,
            status=lambda: {"kind": "Close", "state": "Failed",
                            "diagnostic": "close refused by test", "terminal": True},
        )
        fake = SimpleNamespace(closeAsync=lambda: handle)
        waits = []

        def complete_once(predicate, timeout_seconds, describe=None):
            waits.append(describe)
            self.assertTrue(predicate())

        with patch.object(FreeCAD, "getDocument", return_value=fake), \
             patch.object(GuiRecompute, "_pump_gui_until", side_effect=complete_once):
            with self.assertRaisesRegex(RuntimeError, "close refused by test"):
                GuiRecompute.close_document(self.doc)
        self.assertEqual(len(waits), 1)

    def testSaveAsRelabelRunsOnGuiThread(self):
        notifications = []
        document = self.doc
        gui_thread = QtCore.QCoreApplication.instance().thread()

        class Observer:
            def slotRelabelDocument(self, doc):
                if doc == document:
                    notifications.append(QtCore.QThread.currentThread() == gui_thread)

        observer = Observer()
        FreeCAD.addDocumentObserver(observer)
        try:
            with tempfile.TemporaryDirectory() as directory:
                self.doc.saveAs(os.path.join(directory, "Relabeled.FCStd"))
                self.assertEqual(self.doc.Label, "Relabeled")
                self.assertEqual(notifications, [True])
                self.doc.Label = "Renamed after Save As"
                self.assertEqual(notifications, [True, True])
                # A pending Qt dataChanged must never outlive the tree item.
                close_document(self.doc)
                self.doc = None
                QtWidgets.QApplication.processEvents()
        finally:
            FreeCAD.removeDocumentObserver(observer)

    def testSaveAsRelabelRejectsSynchronousClose(self):
        document = self.doc
        errors = []

        class Observer:
            def slotRelabelDocument(self, doc):
                if doc == document:
                    try:
                        FreeCAD.closeDocument(doc.Name)
                    except RuntimeError as exc:
                        errors.append(str(exc))

        observer = Observer()
        FreeCAD.addDocumentObserver(observer)
        try:
            with tempfile.TemporaryDirectory() as directory:
                path = os.path.join(directory, "Relabeled.FCStd")
                save_document_as(document, path)
                self.assertEqual(len(errors), 1)
                self.assertIn("blocking document notification", errors[0])
                self.assertIn("closeAsync", errors[0])
                self.assertEqual(FreeCAD.getDocument(document.Name), document)
                self.assertTrue(os.path.isfile(path))
                self.assertFalse(document.hasPendingFileChanges())
        finally:
            FreeCAD.removeDocumentObserver(observer)

    def testTextRunnerDrainsDeferredDeletesBetweenCases(self):
        import TestApp
        import shiboken6
        from unittest.mock import patch

        objects = []
        callbacks = []

        class ScheduleDelete(unittest.TestCase):
            def runTest(self):
                obj = QtCore.QObject()
                objects.append(obj)
                obj.deleteLater()
                QtCore.QTimer.singleShot(0, lambda: callbacks.append(True))

        class CheckDeleted(unittest.TestCase):
            def runTest(self):
                self.assertFalse(shiboken6.isValid(objects[0]))
                self.assertEqual(callbacks, [True])

        suite = unittest.TestSuite([ScheduleDelete(), CheckDeleted()])
        with patch.object(
            unittest.defaultTestLoader, "loadTestsFromName", return_value=suite
        ), patch.object(TestApp, "_drain_gui_after_tests"):
            result = TestApp.TestText("DeferredDeleteProbe")
        self.assertTrue(result.wasSuccessful())

    def _findAutoSaver(self):
        app = QtWidgets.QApplication.instance()
        self.assertIsNotNone(app)

        for child in app.children():
            meta_object = child.metaObject() if hasattr(child, "metaObject") else None
            if meta_object and meta_object.className() == "Gui::AutoSaver":
                return child

        raise self.failureException("Gui::AutoSaver was not found in the QApplication object tree")

    def _recoveryArchive(self):
        return os.path.join(self.doc.TransientDir, "fc_recovery_file.fcstd")

    def _removeRecoveryArchive(self):
        archive = self._recoveryArchive()
        if os.path.exists(archive):
            os.remove(archive)

    def _invokeAutoSaverFlush(self):
        invoked = QtCore.QMetaObject.invokeMethod(
            self._findAutoSaver(),
            "flushPendingSave",
            QtCore.Qt.ConnectionType.DirectConnection,
            QtCore.Q_ARG(str, self.doc.Name),
        )
        self.assertTrue(invoked)

    def _processEventsUntil(self, predicate, timeout=3.0):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            QtWidgets.QApplication.processEvents(QtCore.QEventLoop.ProcessEventsFlag.AllEvents, 50)
            if predicate():
                return True
            time.sleep(0.01)

        return predicate()

    def _assertRecoveryArchiveContains(self, expected_label=None):
        archive = self._recoveryArchive()
        self.assertTrue(os.path.isfile(archive))

        with zipfile.ZipFile(archive) as recovery:
            self.assertIn("Document.xml", recovery.namelist())
            self.assertIn("GuiDocument.xml", recovery.namelist())

            if expected_label is not None:
                document_xml = recovery.read("Document.xml").decode("utf-8", errors="replace")
                self.assertIn(expected_label, document_xml)

    def _writeArchiveWithoutGuiDocument(self, source_path, target_path):
        with zipfile.ZipFile(source_path, "r") as source:
            self.assertIn("Document.xml", source.namelist())
            self.assertIn("GuiDocument.xml", source.namelist())

            with zipfile.ZipFile(target_path, "w") as target:
                for item in source.infolist():
                    if item.filename == "GuiDocument.xml":
                        continue

                    target.writestr(item, source.read(item.filename))

        with zipfile.ZipFile(target_path, "r") as target:
            self.assertIn("Document.xml", target.namelist())
            self.assertNotIn("GuiDocument.xml", target.namelist())

    def testPropertyEditorSelectsQuotedEnum(self):
        obj = self.doc.addObject("App::VarSet", "QuoteTest")
        obj.addProperty("App::PropertyEnumeration", "Size", "Example")
        sizes = ["1/4 in", '3/8"', 'Ø 1/2"', "5/8 in"]
        obj.Size = sizes
        FreeCADGui.Selection.addSelection(obj)

        editor = FreeCADGui.getMainWindow().findChild(QtWidgets.QTreeView, "propertyEditorData")
        self.assertIsNotNone(editor)
        model = editor.model()
        role = QtCore.Qt.ItemDataRole.EditRole

        # Find the initial value independently of the translated property name.
        def sizeIndexes():
            return model.match(
                model.index(0, 1), role, sizes[0], 1, QtCore.Qt.MatchFlag.MatchRecursive
            )

        self.assertTrue(self._processEventsUntil(sizeIndexes))
        index = sizeIndexes()[0]
        for size in sizes[1:]:
            with self.subTest(size=size):
                # The editor refuses a new value while the document finishes the last one.
                self.assertTrue(
                    self._processEventsUntil(lambda: model.setData(index, size, role))
                )
                self._processEventsUntil(lambda: obj.Size == size)
                self.assertEqual(obj.Size, size)

    def _waitForCameraFit(self, view, timeout=3.0):
        from pivy import coin

        loop = QtCore.QEventLoop()
        deadline = QtCore.QTimer()
        deadline.setSingleShot(True)
        deadline.timeout.connect(loop.quit)
        fitted = [False]

        def cameraChanged(*_args):
            position = view.getCameraNode().position.getValue().getValue()
            if sum(abs(component) for component in position) > 10.0:
                fitted[0] = True
                if loop.isRunning():
                    loop.quit()

        sensor = coin.SoNodeSensor(cameraChanged, None)
        sensor.setPriority(0)
        sensor.attach(view.getCameraNode())
        try:
            cameraChanged()
            if not fitted[0]:
                deadline.start(int(scaled_timeout(timeout) * 1000))
                loop.exec()
        finally:
            deadline.stop()
            sensor.detach()
        return fitted[0]

    def testGetTreeRootObject(self):
        # Create objects at the root level
        group1 = self.doc.addObject("App::DocumentObjectGroup", "Group1")
        group2 = self.doc.addObject("App::DocumentObjectGroup", "Group2")
        obj1 = self.doc.addObject("App::FeaturePython", "RootObject1")
        part1 = self.doc.addObject("App::Part", "Part1")

        # Create App::Parts and groups with objects in them
        part1_obj = part1.newObject("App::FeaturePython", "Part1_Object")
        group3 = group2.newObject("App::DocumentObjectGroup", "Group1")
        group1_obj = group3.newObject("App::FeaturePython", "Group1_Object")

        # Fetch the root objects using getTreeRootObjects
        root_objects = FreeCADGui.getDocument("TestDoc").TreeRootObjects

        # Check if the new function returns the correct root objects
        expected_root_objects = [group1, group2, obj1, part1]
        self.assertEqual(set(root_objects), set(expected_root_objects))

    def testIssue30418(self):
        class ViewProvider:
            def __init__(self, vobj):
                vobj.Proxy = self

            def attach(self, vobj):
                self.ViewObject = vobj
                self.Object = vobj.Object

            def setEdit(self, vobj, mode):
                return True

            def unsetEdit(self, vobj, mode):
                obj = vobj.Object
                doc = obj.Document
                doc.removeObject(obj.Name)
                return True

        gui = FreeCADGui.getDocument(self.doc)

        self.doc.openTransaction("Add object")
        obj = self.doc.addObject("App::FeaturePython", "Object")
        ViewProvider(obj.ViewObject)
        self.doc.commitTransaction()
        gui.setEdit(obj, 0)
        undo_document(self.doc)

        self._processEventsUntil(lambda: self.doc.getObject("Object") is None, timeout=5.0)

        self.assertTrue(True)

    def testIssue33181(self):
        self.doc.addObject("App::FeaturePython", "Object")

        with tempfile.TemporaryDirectory() as temp_dir:
            path = os.path.join(temp_dir, "hidden.FCStd")
            self.doc.saveCopy(path)
            hidden_doc = FreeCAD.openDocument(path, hidden=True, temporary=True)
            try:
                FreeCAD.setActiveDocument(self.doc.Name)
                hidden_doc.restore()

                gui = FreeCADGui.getDocument(hidden_doc.Name)
                self.assertEqual(gui.mdiViewsOfType("Gui::View3DInventor"), [])
                self.assertEqual(FreeCAD.ActiveDocument, self.doc)
            finally:
                FreeCAD.closeDocument(hidden_doc.Name)

    def testViewObjectRequiresMainThread(self):
        obj = self.doc.addObject("App::FeaturePython", "ThreadGuard")

        result = {}

        def access_view_object():
            try:
                _ = obj.ViewObject
            except Exception as exc:  # pragma: no cover - exercised through assertion below
                result["exception"] = exc

        worker = threading.Thread(target=access_view_object)
        worker.start()
        worker.join()

        self.assertIn("exception", result)
        self.assertIsInstance(result["exception"], RuntimeError)
        self.assertIn("main thread", str(result["exception"]).lower())

    def _commit_on_worker(self, document, callback, **kwargs):
        from Test.GuiRecompute import _pump_gui_until

        done = {}

        def worker():
            try:
                done["result"] = document.commitCompatibilityMutation(callback, **kwargs)
            except BaseException as exc:  # pragma: no cover - asserted by the caller
                done["error"] = exc

        thread = threading.Thread(target=worker, name="compat-commit")
        thread.start()
        _pump_gui_until(lambda: not thread.is_alive(), 30)
        thread.join(timeout=1.0)
        self.assertFalse(thread.is_alive())
        return done

    @staticmethod
    def _coin_address(node):
        # SoNode::getNodeId() is a touch stamp and changes when the node is
        # edited. The SWIG pointer is the C++ address and stays with the node.
        return int(node.this)

    def _selection_root_ids(self, view):
        # Importing pivy loads the Coin SWIG wrappers getSceneGraph() requires.
        from pivy import coin  # noqa: F401

        found = []
        seen = set()

        def visit(node):
            if node is None:
                return
            try:
                key = self._coin_address(node)
            except Exception:
                key = id(node)
            if key in seen:
                return
            seen.add(key)
            try:
                name = str(node.getTypeId().getName())
            except Exception:
                name = ""
            if name == "SoFCSelectionRoot":
                found.append(key)
            try:
                count = int(node.getNumChildren())
            except Exception:
                return
            for index in range(count):
                visit(node.getChild(index))

        if view is not None and hasattr(view, "getSceneGraph"):
            visit(view.getSceneGraph())
        return found

    def _active_view(self, document):
        gui = FreeCADGui.getDocument(document.Name)
        self.assertIsNotNone(gui)
        FreeCADGui.setActiveDocument(document.Name)
        view = gui.ActiveView
        self.assertIsNotNone(view)
        return view

    def _provider_root_id(self, document, name):
        provider = FreeCADGui.getDocument(document.Name).getObject(name)
        self.assertIsNotNone(provider)
        return provider, self._coin_address(provider.RootNode)

    def testNonStructuralCompatibilityUndoKeepsViewProvider(self):
        from Test.GuiRecompute import _pump_gui_until, undo_document

        box = self.doc.addObject("Part::Box", "PropertyBox")
        _pump_gui_until(
            lambda: FreeCADGui.getDocument(self.doc.Name).getObject("PropertyBox") is not None,
            10,
        )
        view = self._active_view(self.doc)
        before_ids = self._selection_root_ids(view)
        provider, root_id = self._provider_root_id(self.doc, "PropertyBox")
        self.assertIn(root_id, before_ids)

        original_length = float(box.Length)

        def edit():
            box.Length = original_length + 5

        done = self._commit_on_worker(self.doc, edit, structural=False, recompute=False)
        self.assertNotIn("error", done)
        self.assertTrue(done["result"]["committed"], done["result"])
        undo_document(self.doc)
        restored, restored_root = self._provider_root_id(self.doc, "PropertyBox")
        self.assertIs(restored, provider)
        self.assertEqual(restored_root, root_id)
        self.assertIn(restored_root, self._selection_root_ids(self._active_view(self.doc)))
        self.assertEqual(len(self._selection_root_ids(self._active_view(self.doc))), len(before_ids))
        self.assertAlmostEqual(float(box.Length), original_length)

    def testStructuralCompatibilityRemovalUndoKeepsOneViewProvider(self):
        from Test.GuiRecompute import _pump_gui_until, redo_document, undo_document, close_document

        box = self.doc.addObject("Part::Box", "Box")
        _pump_gui_until(
            lambda: FreeCADGui.getDocument(self.doc.Name).getObject("Box") is not None, 10
        )
        view = self._active_view(self.doc)
        with_box = self._selection_root_ids(view)
        provider, root_id = self._provider_root_id(self.doc, "Box")
        self.assertIn(root_id, with_box)

        def remove_box():
            self.doc.removeObject("Box")

        done = self._commit_on_worker(self.doc, remove_box, structural=True, recompute=False)
        self.assertNotIn("error", done, getattr(done.get("error"), "args", None))
        self.assertTrue(done["result"]["committed"], done["result"])
        _pump_gui_until(lambda: self.doc.getObject("Box") is None, 10)
        without_box = self._selection_root_ids(self._active_view(self.doc))
        self.assertLess(len(without_box), len(with_box))

        undo_document(self.doc)
        _pump_gui_until(lambda: self.doc.getObject("Box") is not None, 10)
        restored, restored_root = self._provider_root_id(self.doc, "Box")
        scene_after_undo = self._selection_root_ids(self._active_view(self.doc))
        # The deferred removal signal used to append the provider after the
        # document object. Undo then created a second provider, left the first
        # root out of the scene, and leaked a SoFCSelectionRoot.
        self.assertIs(restored, provider)
        self.assertEqual(restored_root, root_id)
        self.assertIn(restored_root, scene_after_undo)
        self.assertEqual(len(scene_after_undo), len(with_box))

        redo_document(self.doc)
        _pump_gui_until(lambda: self.doc.getObject("Box") is None, 10)
        self.assertEqual(
            len(self._selection_root_ids(self._active_view(self.doc))), len(without_box)
        )

        undo_document(self.doc)
        _pump_gui_until(lambda: self.doc.getObject("Box") is not None, 10)
        restored_again, restored_again_root = self._provider_root_id(self.doc, "Box")
        scene_after_second_undo = self._selection_root_ids(self._active_view(self.doc))
        self.assertIs(restored_again, provider)
        self.assertEqual(restored_again_root, root_id)
        self.assertIn(restored_again_root, scene_after_second_undo)
        self.assertEqual(len(scene_after_second_undo), len(with_box))

        other = FreeCAD.newDocument("VpUndoNext")
        try:
            FreeCADGui.setActiveDocument(other.Name)
            _pump_gui_until(lambda: FreeCADGui.getDocument(other.Name) is not None, 10)
            other.addObject("Part::Box", "Marker")
            _pump_gui_until(
                lambda: FreeCADGui.getDocument(other.Name).getObject("Marker") is not None, 10
            )
            marker, marker_root = self._provider_root_id(other, "Marker")
            self.assertIs(
                FreeCADGui.getDocument(other.Name).getObject("Marker"), marker
            )
            self.assertIn(marker_root, self._selection_root_ids(self._active_view(other)))
            FreeCADGui.setActiveDocument(self.doc.Name)
            back, back_root = self._provider_root_id(self.doc, "Box")
            self.assertIs(back, provider)
            self.assertEqual(back_root, root_id)
            self.assertIn(back_root, self._selection_root_ids(self._active_view(self.doc)))
        finally:
            close_document(other)

    def testFailedStructuralCompatibilityRemovalKeepsViewProvider(self):
        from Test.GuiRecompute import _pump_gui_until

        box = self.doc.addObject("Part::Box", "RollbackBox")
        _pump_gui_until(
            lambda: FreeCADGui.getDocument(self.doc.Name).getObject("RollbackBox") is not None,
            10,
        )
        view = self._active_view(self.doc)
        before_ids = self._selection_root_ids(view)
        provider, root_id = self._provider_root_id(self.doc, "RollbackBox")

        def remove_and_fail():
            self.doc.removeObject("RollbackBox")
            raise ValueError("rollback view provider")

        done = self._commit_on_worker(
            self.doc, remove_and_fail, structural=True, recompute=False
        )
        self.assertIn("error", done)
        self.assertIsInstance(done["error"], ValueError)
        _pump_gui_until(lambda: self.doc.getObject("RollbackBox") is not None, 10)
        restored, restored_root = self._provider_root_id(self.doc, "RollbackBox")
        self.assertIs(restored, provider)
        self.assertIs(self.doc.getObject("RollbackBox"), box)
        self.assertEqual(restored_root, root_id)
        current_ids = self._selection_root_ids(self._active_view(self.doc))
        self.assertEqual(len(current_ids), len(before_ids))
        # The original root must still be in the scene now, not just have been there before.
        self.assertIn(restored_root, current_ids)

    def _queuedPresentationWhileBusy(self, *, failing=False, from_owner=False):
        from Test.GuiRecompute import _pump_gui_until
        from draftutils import gui_utils

        obj = self.doc.addObject("App::FeaturePython", "QueuedPresentation")
        entered, release = threading.Event(), threading.Event()
        errors, calls = [], []
        main_thread = threading.get_ident()

        def hold_lane():
            if from_owner:
                gui_utils.run_gui_setup(obj, lambda: record("A"))
                gui_utils.run_gui_setup(obj, lambda: record("B"))
            entered.set()
            if not release.wait(10):
                raise RuntimeError("presentation test did not release owner")

        def worker():
            try:
                self.doc.commitCompatibilityMutation(hold_lane, structural=False, recompute=False)
            except BaseException as exc:
                errors.append(exc)

        def record(value):
            calls.append((value, threading.get_ident()))
            if failing and value == "A":
                raise ValueError("queued presentation failure")

        thread = threading.Thread(target=worker)
        thread.start()
        try:
            _pump_gui_until(entered.is_set, 5)
            # The real public Draft entry point must queue even on the GUI thread.
            if not from_owner:
                gui_utils.run_gui_setup(obj, lambda: record("A"))
                gui_utils.run_gui_setup(obj, lambda: record("B"))
            self.assertEqual(calls, [])
        finally:
            release.set()
            _pump_gui_until(lambda: not thread.is_alive(), 10)
            thread.join()
        if errors:
            raise errors[0]
        # B is already queued when C arrives after release: C cannot overtake it.
        gui_utils.run_gui_setup(obj, lambda: record("C"))
        _pump_gui_until(lambda: not gui_utils._pending_gui_setups, 5)
        expected = [(v, main_thread) for v in "ABC"]
        self.assertEqual(calls, expected)
        for _ in range(5):
            QtCore.QCoreApplication.processEvents()
        self.assertEqual(calls, expected)  # no duplicate timer or wake delivery

    def testPresentationCallbackWaitsForDocumentLane(self):
        self._queuedPresentationWhileBusy()

    def testQueuedPresentationFromOwnerRunsInOrderOnce(self):
        self._queuedPresentationWhileBusy(from_owner=True)

    def testDelayedSelectionReadersWaitForDocumentLane(self):
        # The tree and Quick Measure resolve each selected sub-element through
        # getSubObject() on a timer after the selection changes. For a sketch
        # that reads the geometry the document lane may be replacing, so these
        # delayed readers must wait for the lane.
        from Test.GuiRecompute import _pump_gui_until

        lane_busy = threading.Event()
        lookups = []

        class Probe:
            def getSubObject(self, obj, subname, retType, matrix, transform, depth):
                # The tree looks up one path level at a time.
                if subname == "Child.":
                    lookups.append(lane_busy.is_set())
                return False

        group = self.doc.addObject("App::DocumentObjectGroupPython", "Probe")
        group.Proxy = Probe()
        group.addObject(self.doc.addObject("Part::Box", "Child"))
        recompute_document(self.doc)

        entered, release = threading.Event(), threading.Event()
        errors = []

        def hold_lane():
            entered.set()
            if not release.wait(10):
                raise RuntimeError("tree selection test did not release the lane")

        def worker():
            try:
                self.doc.commitCompatibilityMutation(hold_lane, structural=False, recompute=False)
            except BaseException as exc:
                errors.append(exc)

        thread = threading.Thread(target=worker)
        thread.start()
        try:
            _pump_gui_until(entered.is_set, 5)
            # addSelection() resolves the sub-element itself, on this thread and
            # before it returns. Only the delayed readers are under test.
            FreeCADGui.Selection.addSelection(self.doc.Name, "Probe", "Child.Edge1")
            lookups.clear()
            lane_busy.set()
            # Run well past the selection timeout (100 ms by default).
            deadline = time.monotonic() + 1.0
            while time.monotonic() < deadline:
                QtCore.QCoreApplication.processEvents()
                time.sleep(0.01)
            self.assertEqual(lookups, [], "a delayed selection reader read live objects while the lane was busy")
        finally:
            lane_busy.clear()
            release.set()
            _pump_gui_until(lambda: not thread.is_alive(), 10)
            thread.join()
        try:
            if errors:
                raise errors[0]
            # The delayed readers still run once the lane is idle.
            _pump_gui_until(lambda: False in lookups, 5)
        finally:
            FreeCADGui.Selection.clearSelection()

    def testQueuedPresentationCannotOvertakeDeferredCallback(self):
        from Test.GuiRecompute import _pump_gui_until
        from draftutils import gui_utils
        from unittest.mock import patch

        obj = self.doc.addObject("App::FeaturePython", "OrderedPresentation")
        calls, rejected = [], []
        main_thread = threading.get_ident()
        def record(value):
            calls.append((value, threading.get_ident()))
        # Inject one admission refusal at the native boundary. Delivery and
        # retry use the real Qt queue; the test never retries a callback itself.
        with patch.object(FreeCADGui, "tryRunPresentationCallback",
                          side_effect=lambda *_: rejected.append(True) or False):
            thread = threading.Thread(target=lambda: gui_utils.run_gui_setup(
                obj, lambda: record("A")))
            thread.start()
            thread.join()
            _pump_gui_until(lambda: bool(rejected), 5)
        gui_utils.run_gui_setup(obj, lambda: record("B"))
        _pump_gui_until(lambda: not gui_utils._pending_gui_setups, 5)
        self.assertEqual(calls, [(value, main_thread) for value in "AB"])

    def testQueuedPresentationDropsClosedDocument(self):
        from Test.GuiRecompute import _pump_gui_until
        from draftutils import gui_utils

        obj = self.doc.addObject("App::FeaturePython", "ClosingPresentation")
        calls = []
        thread = threading.Thread(target=lambda: gui_utils.run_gui_setup(
            obj, lambda: calls.append(True)))
        thread.start()
        thread.join()
        # Admit Close before delivering the queued Qt wake. This is the real
        # document lifecycle, with no manual retry of the presentation callback.
        close_document(self.doc)
        self.doc = None
        _pump_gui_until(lambda: not gui_utils._pending_gui_setups, 5)
        self.assertEqual(calls, [])

    def testQueuedPresentationCallbackFailureRunsOnce(self):
        self._queuedPresentationWhileBusy(failing=True)

    def testQueuedPresentationDropsFailedOwner(self):
        from Test.GuiRecompute import _pump_gui_until
        from draftutils import gui_utils
        from types import SimpleNamespace
        from unittest.mock import patch

        calls = []
        # Inject the terminal readiness reported after an owner rollback fails.
        failed = SimpleNamespace(getMutationReadiness=lambda: {"poisoned": True})
        obj = SimpleNamespace(Document=failed, Name="FailedOwnerObject")
        thread = threading.Thread(target=lambda: gui_utils.run_gui_setup(
            obj, lambda: calls.append(threading.get_ident())))
        with patch.object(gui_utils, "_err"):
            thread.start()
            thread.join()
            _pump_gui_until(lambda: not gui_utils._pending_gui_setups, 5)
        self.assertEqual(calls, [])

    def testPresentationCallbackRejectsDeletedDocument(self):
        closed = FreeCAD.newDocument("ClosedPresentationTarget")
        close_document(closed)
        callbacks = []
        with self.assertRaises(ReferenceError):
            FreeCADGui.tryRunPresentationCallback(lambda: callbacks.append(True), closed)
        self.assertFalse(callbacks)

    def testRefreshRunsUnoptedFeaturePythonOnTheOwnerThread(self):
        """An un-opted scripted feature recomputes, on the owner thread.

        A FeaturePython proxy only opts into worker execution when it
        implements supportsAsyncRecompute(); its execute() otherwise lives in a
        proxy the archive cannot carry, so a detached process cannot reproduce
        it. Refusing the job instead would leave the feature permanently
        touched and invalid -- Draft, Arch, FEM, Assembly's joints and every
        user macro included -- so the coordinator runs execute() on the owner
        thread inside its commit boundary.

        What has to hold is that the refresh command does not *block* on it and
        that the proxy runs on the document owner thread, not that the feature
        is left unrecomputed.
        """

        class RefreshProxy:
            def __init__(self):
                self.executed_thread_id = None
                self.execute_count = 0

            def execute(self, obj):
                self.execute_count += 1
                self.executed_thread_id = threading.get_ident()
                time.sleep(0.05)
                obj.Result = 42

        proxy = RefreshProxy()
        obj = self.doc.addObject("App::FeaturePython", "PythonFeature")
        obj.addProperty("App::PropertyInteger", "Result")
        obj.Result = -1
        obj.Proxy = proxy
        touch_on_owner_thread(self.doc, obj)

        main_thread_id = threading.get_ident()
        start = time.monotonic()
        FreeCADGui.runCommand("Std_Refresh", 0)
        elapsed = time.monotonic() - start

        deadline = time.monotonic() + 5.0
        while "Up-to-date" not in obj.State and time.monotonic() < deadline:
            QtCore.QCoreApplication.processEvents(QtCore.QEventLoop.AllEvents, 50)
            FreeCADGui.updateGui()
            time.sleep(0.005)

        # Object state can settle before commit finalization and notification
        # replay finish. Wait for the document before reading live results.
        wait_for_mutation_ready(self.doc, timeout_seconds=5.0)

        # Dispatched, not run inline: the proxy sleeps 50ms and the command
        # still returns immediately.
        self.assertLess(elapsed, 0.033)
        # Executed exactly once on the document owner thread (never a worker).
        self.assertEqual(proxy.execute_count, 1)
        self.assertIsNotNone(proxy.executed_thread_id)
        self.assertNotEqual(proxy.executed_thread_id, main_thread_id)
        # The recompute actually landed rather than failing the node.
        self.assertEqual(obj.Result, 42)
        self.assertIn("Up-to-date", obj.State)
        self.assertNotIn("Invalid", obj.State)
        self.assertNotIn("Touched", obj.State)


    def testSaveCommandDoesNotUseDeprecatedAPI(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            save_document_as(self.doc, os.path.join(temp_dir, "TestDoc.FCStd"))
            self.doc.addObject("App::FeaturePython", "ModifiedObject")

            with warnings.catch_warnings(record=True) as caught_warnings:
                warnings.simplefilter("always", DeprecationWarning)
                FreeCADGui.runCommand("Std_Save", 0)

            deprecations = [
                warning
                for warning in caught_warnings
                if issubclass(warning.category, DeprecationWarning)
            ]
            self.assertEqual(deprecations, [])

    def testRecoverySnapshotIncludesGuiDocument(self):
        self.doc.addObject("App::FeaturePython", "RecoveryGuiObject")

        self.assertTrue(
            write_recovery_snapshot(self.doc, save_thumbnail=False)
        )
        self._processEventsUntil(lambda: os.path.isfile(self._recoveryArchive()))

        self._assertRecoveryArchiveContains()

    def testRestoreWithoutGuiDocumentFitsViewAndRestoresVisibility(self):
        try:
            from pivy import coin  # noqa: F401
        except ImportError as exc:
            raise unittest.SkipTest(f"Coin bindings are unavailable: {exc}") from exc

        try:
            import Part  # noqa: F401
        except ImportError as exc:
            raise unittest.SkipTest(f"Part workbench objects are unavailable: {exc}") from exc

        visible_box = self.doc.addObject("Part::Box", "VisibleBox")
        hidden_cylinder = self.doc.addObject("Part::Cylinder", "HiddenCylinder")

        visible_box.Length = 25
        visible_box.Width = 20
        visible_box.Height = 15
        visible_box.Placement.Base = FreeCAD.Vector(80, 35, 45)
        visible_box.Visibility = True
        visible_box.ViewObject.Visibility = True

        hidden_cylinder.Radius = 5
        hidden_cylinder.Height = 20
        hidden_cylinder.Placement.Base = FreeCAD.Vector(120, 50, 55)
        hidden_cylinder.Visibility = False
        hidden_cylinder.ViewObject.Visibility = False

        recompute_document(self.doc)

        with tempfile.TemporaryDirectory() as temp_dir:
            source_path = os.path.join(temp_dir, "with_gui_document.FCStd")
            target_path = os.path.join(temp_dir, "without_gui_document.FCStd")

            save_document_as(self.doc, source_path)
            self._writeArchiveWithoutGuiDocument(source_path, target_path)

            close_document(self.doc)
            self.doc = None

            restored_doc = FreeCAD.openDocument(target_path)
            self.doc = restored_doc
            try:
                FreeCAD.setActiveDocument(restored_doc.Name)

                view = FreeCADGui.getDocument(restored_doc.Name).ActiveView
                self.assertIsNotNone(view)

                recompute_document(restored_doc)

                self.assertTrue(restored_doc.VisibleBox.ViewObject.Visibility)
                self.assertFalse(restored_doc.HiddenCylinder.Visibility)
                self.assertFalse(restored_doc.HiddenCylinder.ViewObject.Visibility)

                self.assertTrue(
                    self._waitForCameraFit(view),
                    view.getCamera(),
                )
            finally:
                if self.doc is not None and self.doc.Name in FreeCAD.listDocuments():
                    close_document(self.doc)
                self.doc = None

    def testRestoreWithoutGuiDocumentRetriesRefusedViewFit(self):
        try:
            from pivy import coin  # noqa: F401
        except ImportError as exc:
            raise unittest.SkipTest(f"Coin bindings are unavailable: {exc}") from exc

        try:
            import Part  # noqa: F401
        except ImportError as exc:
            raise unittest.SkipTest(f"Part workbench objects are unavailable: {exc}") from exc

        visible_box = self.doc.addObject("Part::Box", "VisibleBox")
        visible_box.Length = 25
        visible_box.Width = 20
        visible_box.Height = 15
        visible_box.Placement.Base = FreeCAD.Vector(80, 35, 45)
        visible_box.Visibility = True
        visible_box.ViewObject.Visibility = True
        recompute_document(self.doc)

        with tempfile.TemporaryDirectory() as temp_dir:
            source_path = os.path.join(temp_dir, "with_gui_document.FCStd")
            target_path = os.path.join(temp_dir, "without_gui_document.FCStd")
            save_document_as(self.doc, source_path)
            self._writeArchiveWithoutGuiDocument(source_path, target_path)
            close_document(self.doc)
            self.doc = None

            restored_doc = FreeCAD.openDocument(target_path)
            self.doc = restored_doc
            try:
                FreeCAD.setActiveDocument(restored_doc.Name)
                view = FreeCADGui.getDocument(restored_doc.Name).ActiveView
                self.assertIsNotNone(view)

                entered, release = threading.Event(), threading.Event()
                errors = []
                worker_signal = _WorkerFinishedSignal()
                worker_done = [False]
                wait_loop = [None]

                def onWorkerDone():
                    worker_done[0] = True
                    if wait_loop[0] is not None and wait_loop[0].isRunning():
                        wait_loop[0].quit()

                worker_signal.finished.connect(
                    onWorkerDone, QtCore.Qt.ConnectionType.QueuedConnection
                )

                def hold_lane():
                    entered.set()
                    if not release.wait(scaled_timeout(10)):
                        raise RuntimeError("restore fit test did not release the lane")

                def worker():
                    try:
                        restored_doc.commitCompatibilityMutation(
                            hold_lane, structural=False, recompute=False
                        )
                    except BaseException as exc:
                        errors.append(exc)
                    finally:
                        worker_signal.finished.emit()

                def waitForWorker():
                    if worker_done[0]:
                        return True
                    loop = QtCore.QEventLoop()
                    wait_loop[0] = loop
                    deadline = QtCore.QTimer()
                    deadline.setSingleShot(True)
                    deadline.timeout.connect(loop.quit)
                    deadline.start(int(scaled_timeout(10) * 1000))
                    loop.exec()
                    deadline.stop()
                    wait_loop[0] = None
                    return worker_done[0]

                thread = threading.Thread(target=worker)
                thread.start()
                try:
                    self.assertTrue(
                        entered.wait(scaled_timeout(5)),
                        "document lane did not become busy",
                    )

                    marker_loop = QtCore.QEventLoop()
                    marker_deadline = QtCore.QTimer()
                    marker_deadline.setSingleShot(True)
                    marker_deadline.timeout.connect(marker_loop.quit)
                    marked = [False]

                    def mark():
                        marked[0] = True
                        marker_loop.quit()

                    QtCore.QTimer.singleShot(0, mark)
                    marker_deadline.start(int(scaled_timeout(5) * 1000))
                    marker_loop.exec()
                    marker_deadline.stop()
                    self.assertTrue(marked[0], "restore refresh callback did not run")

                    position = view.getCameraNode().position.getValue().getValue()
                    self.assertLessEqual(
                        sum(abs(component) for component in position),
                        10.0,
                        "restore fit ran while live presentation was refused",
                    )

                    release.set()
                    fitted = self._waitForCameraFit(view)
                    self.assertTrue(waitForWorker(), "restore worker did not finish")
                    self.assertFalse(errors, errors)
                    self.assertTrue(fitted, view.getCamera())
                finally:
                    release.set()
                    waitForWorker()
                    thread.join(timeout=scaled_timeout(10))
                self.assertFalse(thread.is_alive())
            finally:
                if self.doc is not None and self.doc.Name in FreeCAD.listDocuments():
                    close_document(self.doc)
                self.doc = None

    def testAutoSaverFlushWritesRecoverySnapshot(self):
        obj = self.doc.addObject("App::FeaturePython", "AutoSaveGuiObject")
        obj.Label = "AutoSaveImmediate"
        self._removeRecoveryArchive()

        self._invokeAutoSaverFlush()

        self.assertTrue(
            self._processEventsUntil(lambda: os.path.isfile(self._recoveryArchive()), timeout=10.0)
        )
        self._assertRecoveryArchiveContains(expected_label="AutoSaveImmediate")

    def testAutoSaverRetriesWhenDocumentBecomesStable(self):
        obj = self.doc.addObject("App::FeaturePython", "AutoSaveBlockedObject")
        self._removeRecoveryArchive()

        self.doc.openTransaction("AutoSaveBlocked")
        obj.Label = "AutoSaveRetried"
        self._invokeAutoSaverFlush()

        self.assertFalse(os.path.exists(self._recoveryArchive()))

        self.doc.abortTransaction()

        self.assertTrue(self._processEventsUntil(lambda: os.path.exists(self._recoveryArchive())))
        self._assertRecoveryArchiveContains()

    def testAutoSaverStableSignalDoesNotBypassTimeout(self):
        obj = self.doc.addObject("App::FeaturePython", "AutoSaveStableObject")
        self._removeRecoveryArchive()

        self.doc.openTransaction("AutoSaveStable")
        obj.Label = "AutoSaveStillPending"
        self.doc.commitTransaction()

        QtWidgets.QApplication.processEvents(QtCore.QEventLoop.ProcessEventsFlag.AllEvents, 50)
        self.assertFalse(os.path.exists(self._recoveryArchive()))

    def testAutoSaverCoalescesBlockedFlushesToLatestCommittedState(self):
        obj = self.doc.addObject("App::FeaturePython", "AutoSaveChurnObject")
        self._removeRecoveryArchive()

        self.doc.openTransaction("AutoSaveChurn")
        for index in range(8):
            obj.Label = f"AutoSaveBurst{index}"
            self._invokeAutoSaverFlush()

        self.assertFalse(os.path.exists(self._recoveryArchive()))

        self.doc.commitTransaction()

        self.assertTrue(self._processEventsUntil(lambda: os.path.exists(self._recoveryArchive())))
        self._assertRecoveryArchiveContains(expected_label="AutoSaveBurst7")

    def testSaveDispatchesToFocusedMacroEditor(self):
        with tempfile.TemporaryDirectory() as temp_dir:

            save_document_as(self.doc, os.path.join(temp_dir, "TestDoc.FCStd"))
            doc_path = self.doc.FileName

            macro_path = os.path.join(temp_dir, "test_macro.FCMacro")
            with open(macro_path, "w", encoding="utf-8") as macro_file:
                macro_file.write("# original\n")

            FreeCADGui.open(macro_path)

            main_window = FreeCADGui.getMainWindow()

            def active_type_id():
                view = main_window.getActiveWindow()
                return view.getTypeId() if view else ""

            self.assertTrue(self._processEventsUntil(lambda: "EditorView" in active_type_id()))

            editor = main_window.getActiveWindow()

            self.assertIn("EditorView", editor.getTypeId())

            text_edits = [
                widget
                for widget in main_window.findChildren(QtWidgets.QPlainTextEdit)
                if widget.toPlainText().startswith("# original")
            ]

            self.assertEqual(len(text_edits), 1)

            text_edit = text_edits[0]

            editor_closed = []

            def closeEditor():
                if editor_closed:
                    return
                editor_closed.append(True)
                text_edit.document().setModified(False)
                main_window.removeWindow(editor)
                # removeWindow() only schedules the deletion. Delete the editor now, so
                # its file timestamp check cannot ask about the removed temporary file.
                QtCore.QCoreApplication.sendPostedEvents(None, QtCore.QEvent.Type.DeferredDelete)

            self.addCleanup(closeEditor)

            text_edit.insertPlainText("# modified\n")

            QtWidgets.QApplication.processEvents(
                QtCore.QEventLoop.ProcessEventsFlag.AllEvents,
                50,
            )

            self.assertTrue(editor.supportMessage("Save"))

            gui_doc = FreeCADGui.getDocument(self.doc.Name)

            self.doc.addObject("App::FeaturePython", "ModifiedObject")

            self.assertTrue(gui_doc.Modified)

            doc_mtime_before = os.stat(doc_path).st_mtime_ns

            FreeCADGui.runCommand("Std_Save", 0)

            with open(macro_path, encoding="utf-8") as macro_file:
                macro_contents = macro_file.read()

            self.assertIn("# modified", macro_contents)
            self.assertTrue(gui_doc.Modified)

            doc_mtime_after = os.stat(doc_path).st_mtime_ns

            # Std_Save must reach the focused macro editor, not the active document,
            # the macro is written and the document is left untouched
            self.assertEqual(doc_mtime_after, doc_mtime_before)

            # close the editor while its file still exists
            closeEditor()

    def testPartialLaneFailurePublishesRecomputedSignal(self):
        """A partially failed Std_Refresh must tell the GUI the recompute finished.

        Std_Refresh admits a lane command and does not wait on RecomputeHandle,
        so only the lane's terminal finalization emits signalRecomputed.
        Gui::Document::slotRecomputed queues the tree refresh that updateGui drains.
        """
        kept = self.doc.addObject("App::FeatureTest", "Keep")
        bad = self.doc.addObject("App::FeatureTest", "Bad")
        self.assertIsNotNone(kept)
        self.assertIsNotNone(bad)
        FreeCAD.setActiveDocument(self.doc.Name)
        recompute_document(self.doc, timeout_seconds=30.0)
        FreeCADGui.updateGui()
        kept_count = kept.ExecCount

        bad.ExceptionType = 1
        touch_on_owner_thread(self.doc, kept)
        touch_on_owner_thread(self.doc, bad)
        self.assertTrue(self.doc.mustExecute(), self.doc.getMutationReadiness())

        def icon_state(item):
            icon = item.icon(0)
            key = None if icon.isNull() else icon.cacheKey()
            return (key, item.text(0), item.text(2))

        def error_overlay_pixels(item):
            """Count red pixels in the top-right error badge.

            TreeWidget paints overlay_error there when the object is in error
            (State contains Invalid). The touched badge is blue, so a cache-key
            change alone is not the error presentation.
            """
            icon = item.icon(0)
            if icon.isNull():
                return 0
            sizes = icon.availableSizes()
            pixmap = icon.pixmap(sizes[-1] if sizes else QtCore.QSize(32, 32))
            image = pixmap.toImage()
            if image.isNull() or image.width() == 0 or image.height() == 0:
                return 0
            span = max(6, int(round(12 * (pixmap.devicePixelRatio() or 1.0))))
            width = image.width()
            height = image.height()
            red = 0
            for y in range(min(height, span)):
                for x in range(max(0, width - span), width):
                    color = image.pixelColor(x, y)
                    if color.alpha() < 40:
                        continue
                    if (
                        color.red() >= 140
                        and color.red() > color.green() + 50
                        and color.red() > color.blue() + 50
                    ):
                        red += 1
            return red

        def document_object_samples(internal_name):
            """Icon samples for this document's rows. Read before the next refresh.

            updateGui rebuilds tree items, so a wrapper kept across pumps is deleted.
            Column 2 is the internal name.
            """
            label = self.doc.Label
            samples = []
            window = FreeCADGui.getMainWindow()
            for widget in window.findChildren(QtWidgets.QTreeWidget):
                root = widget.invisibleRootItem()
                for index in range(root.childCount()):
                    doc_item = root.child(index)
                    if doc_item.type() != 1000 or doc_item.text(0) != label:
                        continue

                    def walk(item):
                        for child_index in range(item.childCount()):
                            child = item.child(child_index)
                            if child.type() == 1001 and child.text(2) == internal_name:
                                samples.append((icon_state(child), error_overlay_pixels(child)))
                            walk(child)

                    walk(doc_item)
            return samples

        def pump_until_stable(internal_name, deadline, quiet_seconds):
            """Pump updateGui until the row stops changing, or the deadline hits.

            Tree status refresh is a timer (StatusTimeout, default 100 ms). The
            quiet window is longer than that timer, so a refresh that is still
            pending changes the icon and the wait starts over.
            """
            previous = None
            stable_since = None
            samples = []
            while time.monotonic() < deadline:
                FreeCADGui.updateGui()
                samples = document_object_samples(internal_name)
                signature = tuple(state for state, _count in samples) if samples else None
                now = time.monotonic()
                if signature is not None and signature == previous:
                    if stable_since is None:
                        stable_since = now
                    elif now - stable_since >= quiet_seconds:
                        return samples
                else:
                    stable_since = None
                    previous = signature
                time.sleep(0.02)
            self.fail(
                f"{self.doc.Name} tree row {internal_name} did not settle "
                f"({len(samples)} row(s))"
            )

        bad_before = pump_until_stable("Bad", time.monotonic() + 5.0, 0.3)
        before_overlay = [count for _state, count in bad_before]
        self.assertTrue(bad_before)
        self.assertTrue(
            all(count < 4 for count in before_overlay),
            f"error overlay already present before Std_Refresh: {before_overlay}",
        )

        seen = []

        class Observer:
            def slotRecomputedObject(self, obj):
                seen.append(("object", obj.Name))

            def slotRecomputedDocument(self, doc):
                seen.append(("document", doc.Name))

        observer = Observer()
        FreeCAD.addDocumentObserver(observer)
        try:
            FreeCADGui.runCommand("Std_Refresh", 0)
            deadline = time.monotonic() + 30.0
            while time.monotonic() < deadline:
                FreeCADGui.updateGui()
                if ("document", self.doc.Name) in seen:
                    break
                time.sleep(0.02)
            FreeCADGui.updateGui()
        finally:
            FreeCAD.removeDocumentObserver(observer)

        overlay_deadline = time.monotonic() + 30.0
        bad_overlay = []
        keep_overlay = []
        while time.monotonic() < overlay_deadline:
            FreeCADGui.updateGui()
            if ("document", self.doc.Name) not in seen:
                time.sleep(0.02)
                continue
            bad_overlay = [count for _state, count in document_object_samples("Bad")]
            keep_overlay = [count for _state, count in document_object_samples("Keep")]
            if (
                bad_overlay
                and keep_overlay
                and all(count >= 4 for count in bad_overlay)
                and all(count < 4 for count in keep_overlay)
            ):
                break
            time.sleep(0.02)

        self.assertEqual(seen.count(("document", self.doc.Name)), 1)
        self.assertEqual(seen.count(("object", "Keep")), 1)
        self.assertEqual(seen.count(("object", "Bad")), 0)
        self.assertIn("Invalid", bad.State)
        self.assertGreater(kept.ExecCount, kept_count)
        self.assertTrue(
            bad_overlay and all(count >= 4 for count in bad_overlay),
            f"{self.doc.Name} Bad tree row is missing the error overlay: {bad_overlay}",
        )
        self.assertTrue(
            keep_overlay and all(count < 4 for count in keep_overlay),
            f"{self.doc.Name} Keep tree row shows the error overlay: {keep_overlay}",
        )


class TestImagePlaneLoading(unittest.TestCase):
    """Image::ImagePlane canvases loaded in the GUI (live MCP report, 2026-10-05).

    After image planes were created, get_mutation_readiness stayed at
    pending_recompute. ViewProviderImagePlane::setPlaneSize writes XSize/YSize
    (and the pixel densities) on every image load, touching the model even when
    the values are unchanged, and the live presentation catch-up after each
    recompute reloads the image.
    """

    def setUp(self):
        self.doc = FreeCAD.newDocument("ImagePlaneLoading")
        self.tempdir = tempfile.TemporaryDirectory()
        self.png = os.path.join(self.tempdir.name, "canvas.png")
        from PySide6 import QtGui

        image = QtGui.QImage(64, 32, QtGui.QImage.Format_RGB32)
        image.fill(0x336699)
        self.assertTrue(image.save(self.png))
        self.plane = self.doc.addObject("Image::ImagePlane", "Canvas")
        self.plane.ImageFile = self.png

    def tearDown(self):
        close_document(self.doc)
        self.tempdir.cleanup()

    def pump(self, seconds=1.0):
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            FreeCADGui.updateGui()
            time.sleep(0.02)

    def testPlaneTakesImageAspect(self):
        self.pump()
        self.assertGreater(self.plane.YSize.Value, 0)
        self.assertAlmostEqual(self.plane.XSize.Value / self.plane.YSize.Value, 2.0, places=6)

    def testRecomputeLeavesNothingPending(self):
        recompute_document(self.doc, timeout_seconds=20.0)
        self.pump()
        self.assertFalse(self.doc.mustExecute(), self.doc.getMutationReadiness())

# SPDX-License-Identifier: LGPL-2.1-or-later
"""Exercise the property editor's Property Uses report."""

import time
import unittest

import FreeCAD as App
import FreeCADGui as Gui
from PySide6 import QtCore, QtGui, QtWidgets


class TestCoreGuiPropertyUses(unittest.TestCase):
    def setUp(self):
        Gui.activateWorkbench("TestWorkbench")
        Gui.updateGui()
        self.doc = App.newDocument("CoreGuiPropertyUses")
        self.addCleanup(App.closeDocument, self.doc.Name)
        self.addCleanup(Gui.Selection.clearSelection)
        self.source = self.doc.addObject("App::FeaturePython", "Source")
        self.source.addProperty("App::PropertyFloat", "Value")
        self.source.addProperty("App::PropertyFloat", "Unused")
        self.source.Value = 3
        consumer = self.doc.addObject("App::FeaturePython", "Consumer")
        consumer.addProperty("App::PropertyFloat", "Result")
        consumer.setExpression("Result", "Source.Value")
        self.doc.recompute()
        Gui.Selection.clearSelection()
        Gui.Selection.addSelection(self.source)
        self.view = Gui.getMainWindow().findChild(QtWidgets.QTreeView, "propertyEditorData")
        self.assertIsNotNone(self.view)
        self.wait_for(lambda: self.index("Value").isValid())

    def wait_for(self, predicate):
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            QtWidgets.QApplication.processEvents()
            if predicate():
                return
            QtCore.QThread.msleep(20)
        self.fail("Property editor did not reach the expected state")

    def index(self, name, parent=QtCore.QModelIndex()):
        model = self.view.model()
        for row in range(model.rowCount(parent)):
            index = model.index(row, 0, parent)
            if index.data() == name:
                return index
            result = self.index(name, index)
            if result.isValid():
                return result
        return QtCore.QModelIndex()

    def report(self, name):
        index = self.index(name)
        self.assertTrue(index.isValid(), name)
        self.view.expandAll()
        self.view.setCurrentIndex(index)
        self.view.selectionModel().select(index, QtCore.QItemSelectionModel.ClearAndSelect |
                                          QtCore.QItemSelectionModel.Rows)
        self.view.scrollTo(index)
        Gui.updateGui()
        point = self.view.visualRect(index).center()
        errors = []

        def choose_action():
            menu = QtWidgets.QApplication.activePopupWidget()
            if not isinstance(menu, QtWidgets.QMenu):
                errors.append("Property context menu was not shown")
                return
            action = next((a for a in menu.actions() if a.text() == "Property Uses"), None)
            if action is None:
                errors.append("Property Uses action was not shown")
                menu.close()
                return
            menu.setActiveAction(action)
            event = QtGui.QKeyEvent(QtCore.QEvent.KeyPress, QtCore.Qt.Key_Return,
                                    QtCore.Qt.NoModifier)
            QtWidgets.QApplication.sendEvent(menu, event)

        timer = QtCore.QTimer(self.view)
        timer.setSingleShot(True)
        timer.timeout.connect(choose_action)
        event = QtGui.QContextMenuEvent(QtGui.QContextMenuEvent.Mouse, point,
                                        self.view.viewport().mapToGlobal(point))
        timer.start(100)
        try:
            QtWidgets.QApplication.sendEvent(self.view.viewport(), event)
        finally:
            timer.stop()
        self.assertFalse(errors, errors)
        dialog = next((w for w in QtWidgets.QApplication.topLevelWidgets()
                       if isinstance(w, QtWidgets.QDialog) and w.windowTitle() == "Property Uses"), None)
        self.assertIsNotNone(dialog)
        text = dialog.findChild(QtWidgets.QTextBrowser).toPlainText()
        dialog.close()
        return text

    def test_expression_and_unused_property_reports(self):
        report = self.report("Value")
        self.assertIn("Source", report)
        self.assertIn("Consumer", report)
        self.assertIn("Value", report)
        self.assertIn("(No references found.)", self.report("Unused"))

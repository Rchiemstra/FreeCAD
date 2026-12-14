# SPDX-License-Identifier: LGPL-2.1-or-later
"""Core tree commands with ordinary document links."""

import tempfile
import unittest
from pathlib import Path

import FreeCAD as App
import FreeCADGui as Gui
from PySide6 import QtCore, QtWidgets


class TestCoreGuiLinkSelection(unittest.TestCase):
    def test_select_all_links_in_saved_document(self):
        with tempfile.TemporaryDirectory() as directory:
            doc = App.newDocument("CoreGuiLinkSelection")
            try:
                source = doc.addObject("App::FeaturePython", "Source")
                first = doc.addObject("App::Link", "FirstLink")
                second = doc.addObject("App::Link", "SecondLink")
                first.setLink(source)
                second.setLink(source)
                doc.recompute()
                doc.saveAs(str(Path(directory) / "links.FCStd"))
                Gui.updateGui()

                Gui.Selection.clearSelection()
                Gui.Selection.addSelection(doc.Name, source.Name)
                Gui.updateGui()
                Gui.runCommand("Std_LinkSelectAllLinks", 0)
                Gui.updateGui()

                selected = {item.text(0) for tree in
                            Gui.getMainWindow().findChildren(QtWidgets.QTreeWidget)
                            for item in tree.selectedItems()}
                self.assertTrue({first.Label, second.Label}.issubset(selected), selected)
            finally:
                Gui.Selection.clearSelection()
                App.closeDocument(doc.Name)

    def test_export_suggests_parent_and_object_labels(self):
        import Part  # noqa: F401 - register normal export formats

        preferences = App.ParamGet("User parameter:BaseApp/Preferences/General")
        dialog_preferences = App.ParamGet("User parameter:BaseApp/Preferences/Dialog")
        old_format = {item[1]: item[2] for item in preferences.GetContents() or []}
        old_dialog = {item[1]: item[2] for item in dialog_preferences.GetContents() or []}
        preferences.SetString("ExportDefaultFilenameSingle", "%P")
        dialog_preferences.SetBool("DontUseNativeDialog", True)
        doc = App.newDocument("CoreGuiExportName")
        try:
            group = doc.addObject("App::Part", "Group")
            group.Label = "ParentLabel"
            child = doc.addObject("Part::Box", "Child")
            child.Label = "ChildLabel"
            group.addObject(child)
            standalone = doc.addObject("Part::Box", "Standalone")
            standalone.Label = "StandaloneLabel"
            doc.recompute()
            Gui.updateGui()

            for obj, expected in ((child, "ParentLabelChildLabel"),
                                  (standalone, "StandaloneLabel")):
                Gui.Selection.clearSelection()
                Gui.Selection.addSelection(doc.Name, obj.Name)
                Gui.updateGui()
                suggested = []

                def inspect_dialog():
                    dialog = next((w for w in QtWidgets.QApplication.topLevelWidgets()
                                   if isinstance(w, QtWidgets.QFileDialog) and w.isVisible()), None)
                    if dialog is not None:
                        suggested.extend(dialog.selectedFiles())
                        dialog.reject()

                QtCore.QTimer.singleShot(100, inspect_dialog)
                Gui.runCommand("Std_Export", 0)
                self.assertEqual(len(suggested), 1, suggested)
                self.assertEqual(Path(suggested[0]).stem, expected)
        finally:
            Gui.Selection.clearSelection()
            App.closeDocument(doc.Name)
            if "ExportDefaultFilenameSingle" in old_format:
                preferences.SetString("ExportDefaultFilenameSingle", old_format["ExportDefaultFilenameSingle"])
            else:
                preferences.RemString("ExportDefaultFilenameSingle")
            if "DontUseNativeDialog" in old_dialog:
                dialog_preferences.SetBool("DontUseNativeDialog", old_dialog["DontUseNativeDialog"])
            else:
                dialog_preferences.RemBool("DontUseNativeDialog")

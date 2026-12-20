# SPDX-License-Identifier: LGPL-2.1-or-later
"""Core tree commands with ordinary document links."""

import tempfile
import time
import unittest
from pathlib import Path

import FreeCAD as App
import FreeCADGui as Gui
from PySide6 import QtCore, QtWidgets


class OutputChildrenView:
    def __init__(self, view):
        self.view = view
        view.Proxy = self

    def claimChildren(self):
        return list(self.view.Object.Children)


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

    def test_linked_tree_updates_after_output_children_change(self):
        Gui.activateWorkbench("TestWorkbench")
        Gui.updateGui()
        doc = App.newDocument("CoreGuiOutputChildren")
        try:
            first = doc.addObject("App::FeaturePython", "ChildOne")
            second = doc.addObject("App::FeaturePython", "ChildTwo")
            source = doc.addObject("App::FeaturePython", "Source")
            source.addProperty("App::PropertyLinkList", "Children")
            source.setPropertyStatus("Children", "Output")
            OutputChildrenView(source.ViewObject)
            source.Children = [first]
            link = doc.addObject("App::Link", "Link")
            link.setLink(source)
            doc.recompute()
            Gui.updateGui()

            trees = Gui.getMainWindow().findChildren(QtWidgets.QTreeWidget)
            show_indicator = QtWidgets.QTreeWidgetItem.ChildIndicatorPolicy.ShowIndicator

            def linked_children(expand=False):
                def find(item):
                    if item.text(0) == link.Label:
                        if (
                            expand
                            and not item.isExpanded()
                            and item.childIndicatorPolicy() == show_indicator
                        ):
                            item.setExpanded(True)
                        return [item.child(i).text(0) for i in range(item.childCount())]
                    for i in range(item.childCount()):
                        result = find(item.child(i))
                        if result is not None:
                            return result
                    return None

                for tree in trees:
                    for i in range(tree.topLevelItemCount()):
                        result = find(tree.topLevelItem(i))
                        if result is not None:
                            return result
                return None

            def wait_for(expected, *, expand=False):
                deadline = time.monotonic() + 10
                while time.monotonic() < deadline:
                    QtWidgets.QApplication.processEvents()
                    if linked_children(expand) == expected:
                        return
                    QtCore.QThread.msleep(20)
                self.fail(f"Linked tree children: expected {expected}, got {linked_children()}")

            # The status timer can add the link item after the first GUI update.
            wait_for([first.Label], expand=True)
            source.Children = [second]
            wait_for([second.Label])

            placement = App.Placement(App.Vector(12, 0, 0), App.Rotation())
            source.Children = [first]
            link.LinkPlacement = placement
            wait_for([first.Label])
            self.assertEqual(link.LinkPlacement.Base, placement.Base)
        finally:
            App.closeDocument(doc.Name)

    def test_select_linked_object_with_subname(self):
        Gui.activateWorkbench("TestWorkbench")
        doc = App.newDocument("CoreGuiLinkSelectLinked")
        try:
            group = doc.addObject("App::Part", "Group")
            target_group = doc.addObject("App::Part", "TargetGroup")
            target = doc.addObject("Part::Box", "Target")
            link = doc.addObject("App::Link", "Link")
            link.setLink(target)
            group.addObject(link)
            target_group.addObject(target)
            doc.recompute()
            Gui.updateGui()

            Gui.Selection.clearSelection()
            Gui.Selection.addSelection(doc.Name, group.Name, link.Name + ".")
            Gui.updateGui()
            Gui.runCommand("Std_LinkSelectLinked", 0)
            Gui.updateGui()

            selections = Gui.Selection.getSelectionEx()
            self.assertTrue(
                any(sel.ObjectName == target.Name for sel in selections),
                [sel.ObjectName for sel in selections],
            )
        finally:
            Gui.Selection.clearSelection()
            App.closeDocument(doc.Name)

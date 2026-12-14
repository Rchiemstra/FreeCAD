# SPDX-License-Identifier: LGPL-2.1-or-later
"""Core tree commands with ordinary document links."""

import tempfile
import unittest
from pathlib import Path

import FreeCAD as App
import FreeCADGui as Gui
from PySide6 import QtWidgets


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

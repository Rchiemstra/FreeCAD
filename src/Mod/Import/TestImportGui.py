# SPDX-License-Identifier: LGPL-2.1-or-later

# **************************************************************************
#   Copyright (c) 2024 Werner Mayer <wmayer[at]users.sourceforge.net>     *
#                                                                         *
#   This file is part of FreeCAD.                                         *
#                                                                         *
#   FreeCAD is free software: you can redistribute it and/or modify it    *
#   under the terms of the GNU Lesser General Public License as           *
#   published by the Free Software Foundation, either version 2.1 of the  *
#   License, or (at your option) any later version.                       *
#                                                                         *
#   FreeCAD is distributed in the hope that it will be useful, but        *
#   WITHOUT ANY WARRANTY; without even the implied warranty of            *
#   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU      *
#   Lesser General Public License for more details.                       *
#                                                                         *
#   You should have received a copy of the GNU Lesser General Public      *
#   License along with FreeCAD. If not, see                               *
#   <https://www.gnu.org/licenses/>.                                      *
#                                                                         *
# **************************************************************************

import os
import tempfile
import unittest
import FreeCAD as App
import ImportGui
from pivy import coin
from Test.GuiRecompute import close_document, close_document_by_name, recompute_document
from TestStepPmiGui import StepPmiGuiTest


class ExportImportTest(unittest.TestCase):
    def setUp(self):
        TempPath = tempfile.gettempdir()
        self.fileName = TempPath + os.sep + "ColorPerFaceTest.step"
        self.doc = App.newDocument()

    def tearDown(self):
        if getattr(App, "GuiUp", False):
            close_document(self.doc)
        else:
            App.closeDocument(self.doc.Name)

    def testSaveLoadStepFile(self):
        """
        Create a STEP file with color per face
        """
        part = self.doc.addObject("App::Part", "Part")
        box = part.newObject("Part::Box", "Box")
        recompute_document(self.doc)

        box.ViewObject.DiffuseColor = [
            (1.0, 0.0, 0.0, 1.0),
            (1.0, 0.0, 0.0, 1.0),
            (1.0, 0.0, 0.0, 1.0),
            (1.0, 0.0, 0.0, 1.0),
            (1.0, 1.0, 0.0, 1.0),
            (1.0, 1.0, 0.0, 1.0),
        ]

        ImportGui.export([part], self.fileName)

        self.doc.clearDocument()
        ImportGui.insert(name=self.fileName, docName=self.doc.Name, merge=False, useLinkGroup=True)
        recompute_document(self.doc)
        if getattr(App, "GuiUp", False):
            import FreeCADGui
            from PySide import QtCore

            FreeCADGui.updateGui()
            deadline = QtCore.QDeadlineTimer(5000)
            while deadline.remainingTime() > 0:
                QtCore.QCoreApplication.processEvents(QtCore.QEventLoop.AllEvents, 50)
                FreeCADGui.updateGui()

        part_features = list(filter(lambda x: x.isDerivedFrom("Part::Feature"), self.doc.Objects))
        self.assertEqual(len(part_features), 1)
        feature = part_features[0]

        self.assertEqual(len(feature.ViewObject.DiffuseColor), 6)
        self.assertEqual(feature.ViewObject.DiffuseColor[0], (1.0, 0.0, 0.0, 1.0))
        self.assertEqual(feature.ViewObject.DiffuseColor[1], (1.0, 0.0, 0.0, 1.0))
        self.assertEqual(feature.ViewObject.DiffuseColor[2], (1.0, 0.0, 0.0, 1.0))
        self.assertEqual(feature.ViewObject.DiffuseColor[3], (1.0, 0.0, 0.0, 1.0))
        self.assertEqual(feature.ViewObject.DiffuseColor[4], (1.0, 1.0, 0.0, 1.0))
        self.assertEqual(feature.ViewObject.DiffuseColor[5], (1.0, 1.0, 0.0, 1.0))

        sa = coin.SoSearchAction()
        sa.setType(coin.SoMaterialBinding.getClassTypeId())
        # Search every display mode, not just the active one: a link-group
        # child is rendered through its group, so whether this object's own
        # mode switch is on depends on when the tree last ran.
        sa.setInterest(coin.SoSearchAction.ALL)
        sa.setSearchingAll(True)
        sa.apply(feature.ViewObject.RootNode)
        paths = sa.getPaths()

        bind = paths.get(1).getTail()
        self.assertEqual(bind.value.getValue(), bind.PER_PART)

        sa = coin.SoSearchAction()
        sa.setType(coin.SoMaterial.getClassTypeId())
        # Search every display mode, not just the active one: a link-group
        # child is rendered through its group, so whether this object's own
        # mode switch is on depends on when the tree last ran.
        sa.setInterest(coin.SoSearchAction.ALL)
        sa.setSearchingAll(True)
        sa.apply(feature.ViewObject.RootNode)
        paths = sa.getPaths()

        mat = paths.get(1).getTail()
        self.assertEqual(mat.diffuseColor.getNum(), 6)

    def testLegacyExportOfContainer(self):
        """The old exporter handles App::Part, and its file can be opened and browsed"""
        import FreeCADGui
        from PySide import QtWidgets

        part = self.doc.addObject("App::Part", "Part")
        part.newObject("Part::Box", "Box")
        recompute_document(self.doc)

        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, "LegacyContainer.step")
            ImportGui.export([part], path, legacy=True)

            before = set(App.listDocuments())
            ImportGui.open(path)
            opened = set(App.listDocuments()) - before
            for name in opened:
                self.addCleanup(close_document_by_name, name)
            self.assertEqual(len(opened), 1)
            doc = App.getDocument(opened.pop())
            recompute_document(doc)
            boxes = [x for x in doc.Objects if x.isDerivedFrom("Part::Feature")]
            self.assertEqual(len(boxes), 1)
            self.assertAlmostEqual(boxes[0].Shape.Volume, 1000.0)

            ImportGui.ocaf(path)
            dialogs = [
                x
                for x in FreeCADGui.getMainWindow().findChildren(QtWidgets.QDialog)
                if x.windowTitle() == "LegacyContainer.step"
            ]
            self.assertEqual(len(dialogs), 1)
            tree = dialogs[0].findChild(QtWidgets.QTreeWidget)
            self.assertGreater(tree.topLevelItemCount(), 0)
            dialogs[0].close()

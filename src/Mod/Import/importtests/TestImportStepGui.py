# SPDX-License-Identifier: LGPL-2.1-or-later
# SPDX-FileCopyrightText: 2024 Werner Mayer
# SPDX-FileNotice: Part of the FreeCAD project.

################################################################################
#                                                                              #
#   FreeCAD is free software: you can redistribute it and/or modify            #
#   it under the terms of the GNU Lesser General Public License as             #
#   published by the Free Software Foundation, either version 2.1              #
#   of the License, or (at your option) any later version.                     #
#                                                                              #
#   FreeCAD is distributed in the hope that it will be useful,                 #
#   but WITHOUT ANY WARRANTY; without even the implied warranty                #
#   of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.                    #
#   See the GNU Lesser General Public License for more details.                #
#                                                                              #
#   You should have received a copy of the GNU Lesser General Public           #
#   License along with FreeCAD. If not, see https://www.gnu.org/licenses       #
#                                                                              #
################################################################################

"""STEP import and export tests that need the GUI."""

import os
import tempfile
import FreeCAD as App
from Test.GuiRecompute import close_document, close_document_by_name, recompute_document
import ImportGui
from pivy import coin
from importtests.TestImportBaseGui import TestImportBaseGui


class TestImportStepGui(TestImportBaseGui):
    """Tests for STEP export and import that need the GUI."""

    def setUp(self):
        """Set the path of the STEP file the test writes."""
        super().setUp()
        self.fileName = os.path.join(self.temp_dir, "ColorPerFaceTest.step")

    def tearDown(self):
        close_document(self.document)

    def test_save_load_step_file(self):
        """
        Create a STEP file with color per face
        """
        part = self.document.addObject("App::Part", "Part")
        box = part.newObject("Part::Box", "Box")
        recompute_document(self.document)

        box.ViewObject.DiffuseColor = [
            (1.0, 0.0, 0.0, 1.0),
            (1.0, 0.0, 0.0, 1.0),
            (1.0, 0.0, 0.0, 1.0),
            (1.0, 0.0, 0.0, 1.0),
            (1.0, 1.0, 0.0, 1.0),
            (1.0, 1.0, 0.0, 1.0),
        ]

        ImportGui.export([part], self.fileName)

        self.document.clearDocument()
        ImportGui.insert(
            name=self.fileName, docName=self.document.Name, merge=False, useLinkGroup=True
        )

        recompute_document(self.document)
        if getattr(App, "GuiUp", False):
            import FreeCADGui
            from PySide import QtCore

            FreeCADGui.updateGui()
            deadline = QtCore.QDeadlineTimer(5000)
            while deadline.remainingTime() > 0:
                QtCore.QCoreApplication.processEvents(QtCore.QEventLoop.AllEvents, 50)
                FreeCADGui.updateGui()

        part_features = list(
            filter(lambda x: x.isDerivedFrom("Part::Feature"), self.document.Objects)
        )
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
        # A link-group child may have its own mode switch off.
        sa.setInterest(coin.SoSearchAction.ALL)
        sa.setSearchingAll(True)
        sa.apply(feature.ViewObject.RootNode)
        paths = sa.getPaths()

        bind = paths.get(1).getTail()
        self.assertEqual(bind.value.getValue(), bind.PER_PART)

        sa = coin.SoSearchAction()
        sa.setType(coin.SoMaterial.getClassTypeId())
        # A link-group child may have its own mode switch off.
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

        part = self.document.addObject("App::Part", "Part")
        part.newObject("Part::Box", "Box")
        recompute_document(self.document)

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

# SPDX-License-Identifier: LGPL-2.1-or-later

# ***************************************************************************
# *                                                                         *
# *   Copyright (c) 2024 FreeCAD Project Association                        *
# *                                                                         *
# *   This file is part of FreeCAD.                                         *
# *                                                                         *
# *   FreeCAD is free software: you can redistribute it and/or modify it    *
# *   under the terms of the GNU Lesser General Public License as           *
# *   published by the Free Software Foundation, either version 2.1 of the  *
# *   License, or (at your option) any later version.                       *
# *                                                                         *
# *   FreeCAD is distributed in the hope that it will be useful, but        *
# *   WITHOUT ANY WARRANTY; without even the implied warranty of            *
# *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU      *
# *   Lesser General Public License for more details.                       *
# *                                                                         *
# *   You should have received a copy of the GNU Lesser General Public      *
# *   License along with FreeCAD. If not, see                               *
# *   <https://www.gnu.org/licenses/>.                                      *
# *                                                                         *
# ***************************************************************************

import os
import shutil
import unittest
import uuid

import FreeCAD
import Materials
from materialtests.recompute_helper import close_document, recompute_document


class DocumentTestCases(unittest.TestCase):
    """
    Test class for FreeCAD material tests that need a document
    """

    def setUp(self):
        self.doc = FreeCAD.newDocument()

    def tearDown(self):
        close_document(self.doc)

    def testSaveMaterialInExistingFolder(self):
        """Saving an existing material defaults to its original library folder."""
        if not FreeCAD.GuiUp:
            self.skipTest("Material editor requires the GUI")

        import FreeCADGui
        import MatGui  # noqa: F401
        from PySide import QtCore, QtGui

        manager = Materials.MaterialManager()
        library_root = next((lib[1] for lib in manager.MaterialLibraries if lib[0] == "User"), None)
        self.assertIsNotNone(library_root, "User material library is required")
        token = uuid.uuid4().hex
        folder = "TestMaterialSave_" + token
        name = "Material_" + token
        relative = folder + "/" + name + ".FCMat"
        original = os.path.join(library_root, folder, name + ".FCMat")
        root_copy = os.path.join(library_root, name + ".FCMat")
        self.assertFalse(os.path.exists(root_copy))

        def cleanup():
            shutil.rmtree(os.path.join(library_root, folder), ignore_errors=True)
            if os.path.exists(root_copy):
                os.remove(root_copy)
            manager.refresh()

        self.addCleanup(cleanup)
        material = Materials.Material()
        material.Name = name
        manager.save("User", material, relative, overwrite=True)
        material_uuid = material.UUID

        FreeCADGui.runCommand("Material_Edit", 0)
        editor = next(
            w
            for w in QtGui.QApplication.topLevelWidgets()
            if w.objectName() == "MatGui__MaterialsEditor" and w.isVisible()
        )

        def close_editor():
            def discard():
                box = QtGui.QApplication.activeModalWidget()
                if isinstance(box, QtGui.QMessageBox):
                    box.done(QtGui.QMessageBox.Discard)

            timer = QtCore.QTimer()
            timer.setSingleShot(True)
            timer.timeout.connect(discard)
            timer.start(0)
            try:
                editor.close()
            finally:
                timer.stop()

        self.addCleanup(close_editor)
        tree = editor.findChild(QtGui.QTreeView, "treeMaterials")

        def find_uuid(parent):
            model = tree.model()
            for row in range(model.rowCount(parent)):
                index = model.index(row, 0, parent)
                if index.data(QtCore.Qt.UserRole) == material_uuid:
                    return index
                found = find_uuid(index)
                if found.isValid():
                    return found
            return QtCore.QModelIndex()

        index = find_uuid(QtCore.QModelIndex())
        self.assertTrue(index.isValid(), "Fixture material missing from editor tree")
        tree.selectionModel().select(
            index, QtCore.QItemSelectionModel.ClearAndSelect | QtCore.QItemSelectionModel.Current
        )
        description = "Edited description " + token
        editor.findChild(QtGui.QTextEdit, "editDescription").setPlainText(description)

        def inspect_save_dialog(action):
            result = {}
            watchdog = QtCore.QTimer()
            watchdog.setSingleShot(True)

            def abort_modal():
                result["error"] = "Timed out waiting for material save dialog"
                dialog = QtGui.QApplication.activeModalWidget()
                if dialog is not None:
                    dialog.reject()
                for widget in QtGui.QApplication.topLevelWidgets():
                    if widget.objectName() == "MatGui__MaterialSave" and widget.isVisible():
                        widget.reject()

            watchdog.timeout.connect(abort_modal)

            def handle_dialog():
                dialog = QtGui.QApplication.activeModalWidget()
                try:
                    if dialog is None or dialog.objectName() != "MatGui__MaterialSave":
                        result["error"] = "Material save dialog did not open"
                        if dialog is not None:
                            dialog.reject()
                        return
                    save_tree = dialog.findChild(QtGui.QTreeView, "treeMaterials")
                    selected = save_tree.currentIndex()
                    result["selected"] = selected.data()
                    result["parent"] = selected.parent().data()
                    result["library"] = dialog.findChild(
                        QtGui.QComboBox, "comboLibrary"
                    ).currentText()
                    result["filename"] = dialog.findChild(QtGui.QLineEdit, "editFilename").text()
                    action(dialog, result)
                except Exception as exc:
                    result["error"] = str(exc)
                    if dialog is not None:
                        dialog.reject()

            watchdog.start(10000)
            try:
                QtCore.QTimer.singleShot(0, handle_dialog)
                editor.findChild(QtGui.QDialogButtonBox, "standardButtons").button(
                    QtGui.QDialogButtonBox.Save
                ).click()
            finally:
                watchdog.stop()
            return result

        def accept_overwrite(dialog, result):
            def confirm():
                box = QtGui.QApplication.activeModalWidget()
                if isinstance(box, QtGui.QMessageBox):
                    result["confirmation"] = box.windowTitle()
                    button = box.button(QtGui.QMessageBox.Ok)
                    if button is not None:
                        button.click()
                    else:
                        result["error"] = "Unexpected confirmation dialog"
                        box.reject()

            timer = QtCore.QTimer(dialog)
            timer.setSingleShot(True)
            timer.timeout.connect(confirm)
            timer.start(0)
            dialog.findChild(QtGui.QDialogButtonBox, "standardButtons").button(
                QtGui.QDialogButtonBox.Ok
            ).click()
            timer.stop()

        observed = inspect_save_dialog(accept_overwrite)
        self.assertNotIn("error", observed)
        self.assertEqual(observed.get("library"), "User")
        self.assertEqual(observed.get("selected"), name)
        self.assertEqual(observed.get("parent"), folder)
        self.assertEqual(observed.get("filename"), name + ".FCMat")
        self.assertEqual(observed.get("confirmation"), "Confirm Overwrite")
        self.assertTrue(os.path.isfile(original))
        self.assertFalse(os.path.exists(root_copy))
        manager.refresh()
        saved = manager.getMaterialByPath(relative, "User")
        self.assertEqual(saved.UUID, material_uuid)
        self.assertEqual(saved.Description, description)
        index = find_uuid(QtCore.QModelIndex())
        self.assertTrue(index.isValid(), "Saved material missing from editor tree")
        self.assertEqual(index.data(), name)
        self.assertEqual(index.parent().data(), folder)

        # Renaming an existing material keeps its folder but proposes the new name.
        with open(original, "rb") as original_file:
            original_contents = original_file.read()
        renamed = name + "_renamed"
        renamed_path = os.path.join(library_root, folder, renamed + ".FCMat")
        edit_name = editor.findChild(QtGui.QLineEdit, "editName")
        edit_name.selectAll()
        edit_name.insert(renamed)

        def accept_rename(dialog, result):
            if result["filename"] != renamed + ".FCMat":
                dialog.reject()
                return
            accept_overwrite(dialog, result)

        renamed_observed = inspect_save_dialog(accept_rename)
        self.assertNotIn("error", renamed_observed)
        self.assertEqual(renamed_observed.get("library"), "User")
        self.assertEqual(renamed_observed.get("parent"), folder)
        self.assertEqual(renamed_observed.get("filename"), renamed + ".FCMat")
        self.assertEqual(renamed_observed.get("confirmation"), "Confirm Save as New Material")
        self.assertTrue(os.path.isfile(renamed_path))
        with open(original, "rb") as original_file:
            self.assertEqual(original_file.read(), original_contents)

        # A new material still opens at the library root with its default filename.
        editor.findChild(QtGui.QPushButton, "buttonNew").click()

        def cancel_dialog(dialog, result):
            dialog.findChild(QtGui.QDialogButtonBox, "standardButtons").button(
                QtGui.QDialogButtonBox.Cancel
            ).click()

        new_observed = inspect_save_dialog(cancel_dialog)
        self.assertNotIn("error", new_observed)
        self.assertEqual(new_observed.get("library"), "User")
        self.assertIsNone(new_observed.get("selected"))
        self.assertTrue(new_observed.get("filename", "").endswith(".FCMat"))

    def testApplyDiffuseColorCheckShapeAppearance(self):
        """ Test that applying a DiffuseColor with transparency results in a correct ShapeAppearance """
        if "BUILD_PART" in FreeCAD.__cmake__ and FreeCAD.GuiUp:
            dif_col_1 = (1.0, 1.0, 0.0, 1.0)  # yellow 0% transparent
            dif_col_2 = (1.0, 0.0, 0.0, 0.5)  # red 50% transparent
            dif_col = [dif_col_1] + [dif_col_2] + 4 * [dif_col_1]

            obj = self.doc.addObject("Part::Box")
            vobj = obj.ViewObject
            vobj.DiffuseColor = dif_col

            self.assertEqual(
                [m.DiffuseColor[:3] + (1.0 - m.Transparency, ) for m in vobj.ShapeAppearance],
                vobj.DiffuseColor
            )

    def testApplyShapeAppearanceCheckDiffuseColor(self):
        """ Test that applying a ShapeAppearance with transparency results in a correct DiffuseColor """
        if "BUILD_PART" in FreeCAD.__cmake__ and FreeCAD.GuiUp:
            sapp_1 = FreeCAD.Material()
            sapp_1.DiffuseColor = (0.0, 1.0, 1.0, 0.0)  # cyan
            sapp_1.Transparency = 0.0                   # 0% transparent
            sapp_2 = FreeCAD.Material()
            sapp_2.DiffuseColor = (0.0, 1.0, 0.0, 0.0)  # green
            sapp_2.Transparency = 0.3                   # 30% transparent
            sapp = [sapp_1] + [sapp_2] + 4 * [sapp_1]

            obj = self.doc.addObject("Part::Box")
            vobj = obj.ViewObject
            vobj.ShapeAppearance = sapp

            self.assertEqual(
                [m.DiffuseColor[:3] + (1.0 - m.Transparency, ) for m in vobj.ShapeAppearance],
                vobj.DiffuseColor
            )

    def testApplyNoAppearanceThenAppearanceMaterial(self):
        """Applying a material with no appearance then one with appearance must update ShapeAppearance.

        Regression test for https://github.com/FreeCAD/FreeCAD/issues/25793 — applying Air
        (no appearance properties) followed by Wood-Generic must still apply Wood's colors.
        """
        if "BUILD_PART" not in FreeCAD.__cmake__ or not FreeCAD.GuiUp:
            return

        manager = Materials.MaterialManager()

        # Air: physical-only material, no appearance properties
        air_uuid = "94370b96-c97e-4a3f-83b2-11d7461f7da7"
        # Wood-Generic inherits Wood appearance: DiffuseColor ~ (0.898, 0.730, 0.391)
        wood_uuid = "b588224e-e8d6-47ad-ba1f-a058333fd1c6"

        obj = self.doc.addObject("Part::Box")
        recompute_document(self.doc)
        vobj = obj.ViewObject

        default_color = vobj.ShapeAppearance[0].DiffuseColor

        obj.ShapeMaterial = manager.getMaterial(air_uuid)
        self.assertEqual(
            vobj.ShapeAppearance[0].DiffuseColor,
            default_color,
            "Applying Air (no appearance) must not change ShapeAppearance",
        )

        obj.ShapeMaterial = manager.getMaterial(wood_uuid)
        wood_color = vobj.ShapeAppearance[0].DiffuseColor
        self.assertNotEqual(
            wood_color,
            default_color,
            "Applying Wood after Air must update ShapeAppearance to Wood's color",
        )

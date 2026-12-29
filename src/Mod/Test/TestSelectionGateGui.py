# SPDX-License-Identifier: LGPL-2.1-or-later
"""GUI regression tests for Gui.Selection.addSelectionGate with Filter objects."""

import gc
import sys
import unittest

import FreeCAD as App
import FreeCADGui as Gui


class TestSelectionGateGui(unittest.TestCase):
    def setUp(self):
        self.doc = App.newDocument("TestSelectionGateGui")
        self.addCleanup(App.closeDocument, self.doc.Name)
        self.addCleanup(Gui.Selection.clearSelection)
        self.addCleanup(Gui.Selection.removeSelectionGate)

        Gui.ActiveDocument = Gui.getDocument(self.doc.Name)
        self.container = self.doc.addObject("App::Part", "Container")
        self.child = self.doc.addObject("App::FeatureTest", "Child")
        self.container.addObject(self.child)
        self.doc.recompute()
        Gui.updateGui()
        Gui.Selection.clearSelection()
        Gui.Selection.removeSelectionGate()

    def _try_select_child_via_container(self):
        Gui.Selection.clearSelection()
        Gui.Selection.addSelection(self.doc.Name, self.container.Name, f"{self.child.Name}.")
        selected = Gui.Selection.hasSelection(self.doc.Name)
        Gui.Selection.clearSelection()
        return selected

    def test_filter_gate_explicit_resolve_modes(self):
        part_filter = Gui.Selection.Filter("SELECT App::Part")
        child_filter = Gui.Selection.Filter("SELECT App::FeatureTest")
        part_refs_before = sys.getrefcount(part_filter)
        child_refs_before = sys.getrefcount(child_filter)

        # resolve=0 (NoResolve) tests the top-level container object (App::Part).
        Gui.Selection.addSelectionGate(part_filter, 0)
        self.assertEqual(sys.getrefcount(part_filter), part_refs_before + 1)
        self.assertTrue(self._try_select_child_via_container())

        # resolve=1 (OldStyleElement) resolves "Child." to the child (App::FeatureTest).
        Gui.Selection.addSelectionGate(part_filter, 1)
        self.assertEqual(sys.getrefcount(part_filter), part_refs_before + 1)
        self.assertFalse(self._try_select_child_via_container())

        Gui.Selection.addSelectionGate(child_filter, 0)
        self.assertEqual(sys.getrefcount(part_filter), part_refs_before)
        self.assertEqual(sys.getrefcount(child_filter), child_refs_before + 1)
        self.assertFalse(self._try_select_child_via_container())

        Gui.Selection.addSelectionGate(child_filter, 1)
        self.assertEqual(sys.getrefcount(child_filter), child_refs_before + 1)
        self.assertTrue(self._try_select_child_via_container())

        Gui.Selection.removeSelectionGate()
        self.assertEqual(sys.getrefcount(part_filter), part_refs_before)
        self.assertEqual(sys.getrefcount(child_filter), child_refs_before)

    def test_filter_gate_optional_resolve_and_temporary_filter_lifetime(self):
        part_filter = Gui.Selection.Filter("SELECT App::Part")
        child_filter = Gui.Selection.Filter("SELECT App::FeatureTest")

        # Omitting resolve defaults to OldStyleElement (1).
        Gui.Selection.addSelectionGate(child_filter)
        self.assertTrue(self._try_select_child_via_container())

        Gui.Selection.addSelectionGate(part_filter)
        self.assertFalse(self._try_select_child_via_container())

        # A temporary Filter object must remain alive while installed as the active gate.
        Gui.Selection.addSelectionGate(Gui.Selection.Filter("SELECT App::Part"), 0)
        gc.collect()
        self.assertTrue(self._try_select_child_via_container())

        Gui.Selection.removeSelectionGate()

    def test_filter_gate_invalid_resolve_raises_value_error(self):
        part_filter = Gui.Selection.Filter("SELECT App::Part")
        with self.assertRaises(ValueError):
            Gui.Selection.addSelectionGate(part_filter, 99)
        Gui.Selection.removeSelectionGate()

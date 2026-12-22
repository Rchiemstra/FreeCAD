# SPDX-License-Identifier: LGPL-2.1-or-later
"""GUI round-trip for a temporarily unavailable view provider proxy."""

import base64
import json
import os
import sys
import tempfile
import types
import unittest
import zipfile
import xml.etree.ElementTree as ET

import FreeCAD as App
import FreeCADGui as Gui
import Part


MODULE = "test_view_proxy_persistence_fixture_997"


def saved_proxy(path):
    with zipfile.ZipFile(path) as archive:
        root = ET.fromstring(archive.read("GuiDocument.xml"))
    return [element.attrib for element in root.iter("Python")
            if element.get("module") == MODULE]


class ViewProxyPersistenceGuiTests(unittest.TestCase):
    def test_missing_addon_round_trip_and_empty_placeholder(self):
        self._round_trip("Part::FeaturePython")

    def test_missing_addon_round_trip_for_app_feature(self):
        self._round_trip("App::FeaturePython")

    def _round_trip(self, feature_type):
        module = types.ModuleType(MODULE)
        exec("""class ViewProxy:
    def __init__(self, view):
        self.__vobject__ = view
        self.message = 'saved view state'
    def dumps(self):
        return {'message': self.message}
    def loads(self, state):
        self.message = state['message']
""", module.__dict__)
        self.assertNotIn(MODULE, sys.modules)
        sys.modules[MODULE] = module
        doc = None
        try:
            with tempfile.TemporaryDirectory() as directory:
                original = os.path.join(directory, "original.FCStd")
                copied = os.path.join(directory, "copied.FCStd")
                doc = App.newDocument("ViewProxyPersistence997")
                obj = doc.addObject(feature_type, "WithProxy")
                if feature_type == "Part::FeaturePython":
                    obj.Shape = Part.makeBox(1, 1, 1)
                obj.ViewObject.Proxy = module.ViewProxy(obj.ViewObject)
                obj.ViewObject.Proxy = module.ViewProxy(obj.ViewObject)
                if feature_type == "Part::FeaturePython":
                    self.assertIn("Flat Lines", obj.ViewObject.getEnumerationsOfProperty("DisplayMode"))
                self.assertTrue(obj.ViewObject.Visibility)
                doc.addObject("App::FeaturePython", "EmptyProxy")
                doc.recompute()
                doc.saveAs(original)
                App.closeDocument(doc.Name)
                doc = None
                initial = saved_proxy(original)
                self.assertEqual(len(initial), 1)
                self.assertEqual(initial[0].get("class"), "ViewProxy")
                self.assertEqual(initial[0].get("vobject"), "yes")
                self.assertEqual(initial[0].get("encoded"), "yes")
                self.assertEqual(
                    json.loads(base64.b64decode(initial[0]["value"])),
                    {"message": "saved view state"},
                )

                del sys.modules[MODULE]
                doc = App.openDocument(original)
                self.assertIsNone(doc.getObject("WithProxy").ViewObject.Proxy)
                view = doc.getObject("WithProxy").ViewObject
                self.assertEqual(view.Object, doc.getObject("WithProxy"))
                if feature_type == "Part::FeaturePython":
                    self.assertIn("Flat Lines", view.getEnumerationsOfProperty("DisplayMode"))
                else:
                    self.assertEqual(view.getEnumerationsOfProperty("DisplayMode"), [""])
                    self.assertEqual(view.DisplayMode, "")
                self.assertTrue(view.Visibility)
                self.assertEqual(doc.getObject("EmptyProxy").ViewObject.Proxy, 1)
                doc.saveAs(copied)
                App.closeDocument(doc.Name)
                doc = None
                self.assertEqual(saved_proxy(copied), initial)

                sys.modules[MODULE] = module
                doc = App.openDocument(copied)
                view = doc.getObject("WithProxy").ViewObject
                self.assertIsInstance(view.Proxy, module.ViewProxy)
                self.assertEqual(view.Proxy.message, "saved view state")
                self.assertEqual(view.Proxy.__vobject__, view)
        finally:
            if doc is not None:
                App.closeDocument(doc.Name)
            sys.modules.pop(MODULE, None)

# SPDX-License-Identifier: LGPL-2.1-or-later
"""GUI tests for Coin/SWIG node getters without a prior pivy.coin import."""

import io
import sys
import unittest
from unittest.mock import patch

import FreeCAD as App
import FreeCADGui as Gui


class TestSwigNodeGettersGui(unittest.TestCase):
    def setUp(self):
        self.doc = App.newDocument("SwigNodeGettersGuiTest")
        self.addCleanup(self._close_doc)

    def _close_doc(self):
        if self.doc is not None and self.doc.Name in App.listDocuments():
            App.closeDocument(self.doc.Name)
        self.doc = None

    def test_01_node_getters_succeed_without_prior_pivy_import(self):
        obj = self.doc.addObject("App::FeaturePython", "NodeGetterTarget")
        link = self.doc.addObject("App::Link", "NodeGetterLink")
        link.LinkedObject = obj
        self.doc.recompute()

        # GUI startup can import Pivy. Isolate the first lookup from that cache
        # and restore both the module and its package binding afterwards.
        cached_coin = sys.modules.pop("pivy.coin", None)
        try:
            root = obj.ViewObject.RootNode
            self.assertIn("pivy.coin", sys.modules)
        finally:
            if cached_coin is not None:
                sys.modules["pivy.coin"] = cached_coin
                sys.modules["pivy"].coin = cached_coin

        switch_node = obj.ViewObject.SwitchNode
        annotation = obj.ViewObject.Annotation
        axis_origin = Gui.AxisOrigin()
        axis_node = axis_origin.Node
        link_root = link.ViewObject.LinkView.RootNode
        view = Gui.getDocument(self.doc.Name).activeView()
        self.assertIsNotNone(view)
        view_scene = view.getSceneGraph()
        view_camera = view.getCameraNode()
        viewer = view.getViewer()
        viewer_scene = viewer.getSceneGraph()
        render_mgr = viewer.getSoRenderManager()
        event_mgr = viewer.getSoEventManager()
        subgraph = Gui.subgraphFromObject(obj)

        from pivy import coin

        self.assertTrue(root.isOfType(coin.SoSeparator.getClassTypeId()))
        self.assertTrue(switch_node.isOfType(coin.SoSwitch.getClassTypeId()))
        self.assertTrue(annotation.isOfType(coin.SoSeparator.getClassTypeId()))
        self.assertTrue(axis_node.isOfType(coin.SoGroup.getClassTypeId()))
        self.assertTrue(link_root.isOfType(coin.SoSeparator.getClassTypeId()))
        self.assertTrue(view_scene.isOfType(coin.SoSeparator.getClassTypeId()))
        if view_camera is not None:
            self.assertTrue(view_camera.isOfType(coin.SoCamera.getClassTypeId()))
        self.assertTrue(viewer_scene.isOfType(coin.SoSeparator.getClassTypeId()))
        self.assertIsNotNone(render_mgr)
        self.assertIsNotNone(event_mgr)
        self.assertTrue(subgraph.isOfType(coin.SoNode.getClassTypeId()))

    def test_02_node_getters_propagate_pivy_import_error(self):
        obj = self.doc.addObject("App::FeaturePython", "ImportErrorTarget")
        link = self.doc.addObject("App::Link", "ImportErrorLink")
        link.LinkedObject = obj
        self.doc.recompute()

        view = Gui.getDocument(self.doc.Name).activeView()
        self.assertIsNotNone(view)
        viewer = view.getViewer()
        axis_origin = Gui.AxisOrigin()
        link_view = link.ViewObject.LinkView

        from pivy import coin

        temp_sep = coin.SoSeparator()
        temp_sep.ref()
        try:
            checks = [
                ("ViewProvider.RootNode", lambda: obj.ViewObject.RootNode),
                ("ViewProvider.SwitchNode", lambda: obj.ViewObject.SwitchNode),
                ("ViewProvider.Annotation", lambda: obj.ViewObject.Annotation),
                ("ViewProvider.addDisplayMode", lambda: obj.ViewObject.addDisplayMode(temp_sep, "Tmp")),
                ("AxisOrigin.Node", lambda: axis_origin.Node),
                ("LinkView.RootNode", lambda: link_view.RootNode),
                ("View3D.getSceneGraph", view.getSceneGraph),
                ("View3D.getCameraNode", view.getCameraNode),
                ("View3D.dumpNode", lambda: view.dumpNode(temp_sep)),
                ("Viewer.getSceneGraph", viewer.getSceneGraph),
                ("Viewer.getSoRenderManager", viewer.getSoRenderManager),
                ("Viewer.getSoEventManager", viewer.getSoEventManager),
                ("Gui.subgraphFromObject", lambda: Gui.subgraphFromObject(obj)),
                ("Gui.exportSubgraph", lambda: Gui.exportSubgraph(temp_sep, io.BytesIO(), "IV")),
                ("Gui.coinRemoveAllChildren", lambda: Gui.coinRemoveAllChildren(temp_sep)),
                ("Gui.applyElementColorOverride", lambda: Gui.applyElementColorOverride(temp_sep, {})),
            ]

            try:
                import FemGui  # noqa: F401
            except ImportError:
                fem_constraint = None
            else:
                fem_constraint = self.doc.addObject("Fem::ConstraintTransform", "FemTransform")
                self.doc.recompute()
                self.assertTrue(
                    fem_constraint.ViewObject.SymbolNode.isOfType(coin.SoSeparator.getClassTypeId())
                )
                self.assertTrue(
                    fem_constraint.ViewObject.ExtraSymbolNode.isOfType(
                        coin.SoSeparator.getClassTypeId()
                    )
                )
                checks.extend(
                    [
                        ("FemConstraint.SymbolNode", lambda: fem_constraint.ViewObject.SymbolNode),
                        (
                            "FemConstraint.ExtraSymbolNode",
                            lambda: fem_constraint.ViewObject.ExtraSymbolNode,
                        ),
                    ]
                )

            try:
                import AssemblyGui  # noqa: F401
            except ImportError:
                asm_obj = None
            else:
                asm_obj = self.doc.addObject("Assembly::AssemblyObject", "Assembly")
                self.doc.recompute()
                dragger = asm_obj.ViewObject.getDragger()
                self.assertTrue(
                    dragger is None or dragger.isOfType(coin.SoDragger.getClassTypeId())
                )
                checks.append(("Assembly.getDragger", asm_obj.ViewObject.getDragger))

            with patch.dict(sys.modules, {"pivy.coin": None}):
                for label, fn in checks:
                    with self.subTest(caller=label):
                        with self.assertRaises(ImportError) as raised:
                            fn()
                        self.assertIn("pivy.coin", str(raised.exception))
        finally:
            temp_sep.unref()

# SPDX-License-Identifier: LGPL-2.1-or-later

import time
import unittest
import FreeCAD
import FreeCADGui
import Mesh
from pivy import coin

from Test.GuiRecompute import close_document, recompute_document


class PivyTestCases(unittest.TestCase):
    def setUp(self):
        self.planarMesh = []
        FreeCAD.newDocument("MeshTest")
        self.doc = FreeCAD.ActiveDocument
        self.doc_name = self.doc.Name

    def _mesh_points(self):
        self.planarMesh.append([-16.097176, -29.891157, 15.987688])
        self.planarMesh.append([-16.176304, -29.859991, 15.947966])
        self.planarMesh.append([-16.071451, -29.900553, 15.912505])
        self.planarMesh.append([-16.092241, -29.893408, 16.020439])
        self.planarMesh.append([-16.007210, -29.926180, 15.967641])
        self.planarMesh.append([-16.064457, -29.904951, 16.090832])
        return Mesh.Mesh(self.planarMesh)

    def _show_mesh(self, mesh_object):
        Mesh.show(mesh_object)
        recompute_document(self.doc)
        FreeCADGui.updateGui()

    def _ray_pick(self, view):
        # Keep the action alive: the picked point belongs to it.
        self._pick_action = coin.SoRayPickAction(view.getSoRenderManager().getViewportRegion())
        self._pick_action.setRay(coin.SbVec3f(-16.05, 16.0, 16.0), coin.SbVec3f(0, -1, 0))
        self._pick_action.apply(view.getSoRenderManager().getSceneGraph())
        return self._pick_action.getPickedPoint()

    def _pick_diagnostics(self):
        feature = self.doc.ActiveObject
        return {
            "mustExecute": self.doc.mustExecute(),
            "readiness": self.doc.getMutationReadiness(),
            "facets": feature.Mesh.CountFacets if feature else None,
            "visible": feature.ViewObject.Visibility if feature else None,
        }

    def _primitive_view_state(self, view):
        # Read identities without pumping events or requesting presentation admission.
        try:
            app_doc = FreeCAD.activeDocument()
            gui_doc = FreeCADGui.ActiveDocument
            fixture_gui = FreeCADGui.getDocument(self.doc_name)
            return {
                "fixture_document": self.doc_name,
                "active_app_document": app_doc.Name if app_doc else None,
                "active_gui_document": gui_doc.Document.Name if gui_doc else None,
                "fixture_gui_document": fixture_gui.Document.Name if fixture_gui else None,
                "captured_view": repr(view),
                "captured_is_active_view": bool(gui_doc and view is gui_doc.ActiveView),
                "captured_is_fixture_view": bool(fixture_gui and view is fixture_gui.ActiveView),
            }
        except Exception as exc:
            return {"view_diagnostic_error": repr(exc)}

    def _primitive_failure_state(self, view):
        state = self._primitive_view_state(view)
        try:
            state["must_execute"] = self.doc.mustExecute()
            state["mutation_readiness"] = self.doc.getMutationReadiness()
            feature = self.doc.ActiveObject
            state["feature"] = feature.Name if feature else None
            state["feature_state"] = list(feature.State) if feature else None
            state["facets"] = feature.Mesh.CountFacets if feature else None
            provider = feature.ViewObject if feature else None
            state["visible"] = provider.Visibility if provider else None
            if provider:
                # The provider's node may exist before it is attached to this view.
                search = coin.SoSearchAction()
                search.setNode(provider.RootNode)
                search.setInterest(coin.SoSearchAction.FIRST)
                search.setSearchingAll(True)
                search.apply(view.getSceneGraph())
                state["provider_in_captured_scene"] = search.getPath() is not None
                count = coin.SoGetPrimitiveCountAction()
                count.apply(provider.RootNode)
                state["provider_triangles"] = count.getTriangleCount()
        except Exception as exc:
            state["scene_diagnostic_error"] = repr(exc)
        return state

    def testRayPick(self):
        planarMeshObject = self._mesh_points()
        self._show_mesh(planarMeshObject)
        view = FreeCADGui.ActiveDocument.ActiveView.getViewer()
        # Live Coin catches up with a committed recompute on a later event
        # loop pass, so give the scene a few passes before picking fails.
        deadline = time.monotonic() + 5.0
        pp = self._ray_pick(view)
        while pp is None and time.monotonic() < deadline:
            FreeCADGui.updateGui()
            time.sleep(0.02)
            pp = self._ray_pick(view)
        self.assertIsNotNone(pp, self._pick_diagnostics())
        det = pp.getDetail()
        self.assertEqual(det.getTypeId(), coin.SoFaceDetail.getClassTypeId())
        det = coin.cast(det, det.getTypeId().getName().getString())
        self.assertEqual(det.getFaceIndex(), 1)

    def testCloseDocumentAfterMeshPropertyAccess(self):
        # Closing a document destroys the mesh property, which owns the Python
        # wrapper created by the property access below.
        self._show_mesh(self._mesh_points())
        feature = self.doc.ActiveObject
        self.assertEqual(feature.Mesh.CountFacets, 2)
        self.assertEqual(feature.Mesh.CountFacets, 2)
        del feature
        close_document(self.doc)
        self.assertNotIn(self.doc_name, FreeCAD.listDocuments())

    def testPrimitiveCount(self):
        planarMeshObject = self._mesh_points()

        view = FreeCADGui.ActiveDocument.ActiveView
        view.setAxisCross(False)
        pc = coin.SoGetPrimitiveCountAction()
        pc.apply(view.getSceneGraph())
        pre_mesh_tc = pc.getTriangleCount()
        before = self._primitive_view_state(view)
        self._show_mesh(planarMeshObject)
        pc.apply(view.getSceneGraph())
        post_mesh_tc = pc.getTriangleCount()
        mesh_tc = post_mesh_tc - pre_mesh_tc
        diagnostics = None
        if mesh_tc != 2:
            diagnostics = {
                "before_show": before,
                "after_show": self._primitive_failure_state(view),
                "pre_mesh_triangles": pre_mesh_tc,
                "post_mesh_triangles": post_mesh_tc,
            }
        self.assertEqual(mesh_tc, 2, diagnostics)

    def tearDown(self):
        # The document may already be closed by the test; its handle is invalid then.
        if self.doc_name in FreeCAD.listDocuments():
            close_document(FreeCAD.getDocument(self.doc_name))

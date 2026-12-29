# SPDX-License-Identifier: LGPL-2.1-or-later

# ***************************************************************************
# *   Copyright (c) 2026 FreeCAD Team                                       *
# *                                                                         *
# *   This program is free software; you can redistribute it and/or modify  *
# *   it under the terms of the GNU Lesser General Public License (LGPL)    *
# *   as published by the Free Software Foundation; either version 2 of     *
# *   the License, or (at your option) any later version.                   *
# *   for detail see the LICENSE text file.                                 *
# *                                                                         *
# *   This program is distributed in the hope that it will be useful,       *
# *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
# *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the          *
# *   GNU Library General Public License for more details.                  *
# *                                                                         *
# *   You should have received a copy of the GNU Library General Public     *
# *   License along with this program; if not, write to the Free Software   *
# *   Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA 02111-1307   *
# *   USA                                                                   *
# *                                                                         *
# ***************************************************************************

"""GUI unit tests for PathGui::ViewProviderPath."""

import unittest

import FreeCAD
import FreeCADGui as Gui
import Path
from PySide import QtWidgets
from pivy import coin


def _find_path_coords(view_object):
    """Return (line_points, marker_points) extracted from ViewProviderPath's Coin graph."""
    search = coin.SoSearchAction()
    search.setType(coin.SoCoordinate3.getClassTypeId())
    search.setInterest(coin.SoSearchAction.ALL)
    search.setSearchingAll(True)
    search.apply(view_object.RootNode)

    line_points = None
    marker_points = None
    paths = search.getPaths()
    for i in range(paths.getLength()):
        full_path = paths[i]
        coord_node = full_path.getTail()
        parent = full_path.getNodeFromTail(1)
        pts = [tuple(coord_node.point[j].getValue()) for j in range(coord_node.point.getNum())]
        has_point_set = False
        has_line_set = False
        for c in range(parent.getNumChildren()):
            child = parent.getChild(c)
            if child.isOfType(coin.SoPointSet.getClassTypeId()):
                has_point_set = True
            elif child.isOfType(coin.SoIndexedLineSet.getClassTypeId()):
                has_line_set = True
        if has_line_set:
            line_points = pts
        elif has_point_set:
            marker_points = pts

    return line_points, marker_points


def _find_bbox_node(view_object):
    """Return the SoFCBoundingBox node under ViewProviderPath's RootNode, or None."""
    bbox_type = coin.SoType.fromName("SoFCBoundingBox")
    if bbox_type.isBad():
        return None
    search = coin.SoSearchAction()
    search.setType(bbox_type)
    search.setInterest(coin.SoSearchAction.FIRST)
    search.setSearchingAll(True)
    search.apply(view_object.RootNode)
    found = search.getPath()
    return found.getTail() if found else None


class _VisibilityChangeTracker:
    def __init__(self, target_name):
        self.target_name = target_name
        self.visibility_changes = 0

    def slotChangedObject(self, obj, prop):
        if obj.Name == self.target_name and prop == "Visibility":
            self.visibility_changes += 1


class _PathViewProxy:
    def attach(self, vobj):
        pass

    def dumps(self):
        return None

    def loads(self, state):
        return None


class TestViewProviderPath(unittest.TestCase):
    """Regression tests for ViewProviderPath updates and bounding boxes."""

    def setUp(self):
        self.doc = FreeCAD.newDocument("TestViewProviderPath")

    def tearDown(self):
        FreeCAD.closeDocument(self.doc.Name)

    def _assertVectorTupleAlmostEqual(self, actual, expected, places=5):
        self.assertEqual(len(actual), 3)
        for a, e in zip(actual, expected):
            self.assertAlmostEqual(a, e, places=places)

    def test_hide_first_rapid_finds_first_feed_move(self):
        prefs = FreeCAD.ParamGet("User parameter:BaseApp/Preferences/Mod/CAM")
        had_preference = any(
            item[1] == "HideFirstRapid" for item in prefs.GetContents() or []
        )
        previous = prefs.GetBool("HideFirstRapid", False)
        prefs.SetBool("HideFirstRapid", True)
        try:
            cases = [
                (["G21", "G0 X0", "G1 X10"], 2),
                (["G21", "G0 X0"], 0),
                (["G0 X0", "G90", "G1 X10"], 2),
                (["G0 X0", "G90", "G0 X5"], 0),
                (["(setup comment)", "G00 X0", "G01 X10"], 2),
            ]
            feed_commands = (
                "G1", "G01", "G2", "G02", "G3", "G03", "G73", "G74", "G81",
                "G82", "G83", "G84", "G85", "G86", "G89", "G38.2", "G38.3",
                "G38.4", "G38.5",
            )
            cases.extend(
                (["G0 X0", "G90", f"{name} X10 I5"], 2) for name in feed_commands
            )
            for index, (commands, expected) in enumerate(cases):
                with self.subTest(commands=commands):
                    feature = self.doc.addObject("Path::Feature", f"FeedCase{index}")
                    feature.Path = Path.Path([Path.Command(command) for command in commands])
                    self.assertEqual(feature.ViewObject.StartIndex, expected)
        finally:
            if had_preference:
                prefs.SetBool("HideFirstRapid", previous)
            else:
                prefs.RemBool("HideFirstRapid")

    def _open_compound_dialog(self, compound):
        Gui.activeDocument().setEdit(compound.Name)
        Gui.updateGui()
        self.assertTrue(Gui.Control.activeDialog())
        lists = Gui.getMainWindow().findChildren(QtWidgets.QListWidget, "PathsList")
        self.assertEqual(len(lists), 1)
        return lists[0]

    def _accept_compound_dialog(self):
        boxes = [
            box
            for box in Gui.getMainWindow().findChildren(QtWidgets.QDialogButtonBox)
            if box.button(QtWidgets.QDialogButtonBox.Ok)
        ]
        self.assertEqual(len(boxes), 1)
        boxes[0].button(QtWidgets.QDialogButtonBox.Ok).click()

    def test_compound_edit_preserves_unicode_group(self):
        unicode_path = self.doc.addObject("Path::Feature", "Päth")
        self.assertEqual(unicode_path.Name, "Päth")
        unicode_path.Label = "Unicode path"
        other = self.doc.addObject("Path::Feature", "OtherPath")
        other.Label = "Other path"
        compound = self.doc.addObject("Path::FeatureCompound", "Compound")

        for paths in ([unicode_path], [other, unicode_path]):
            with self.subTest(names=[path.Name for path in paths]):
                compound.Group = paths
                self.doc.recompute()
                try:
                    paths_list = self._open_compound_dialog(compound)
                    self.assertEqual(
                        [paths_list.item(i).text() for i in range(paths_list.count())],
                        [f"{path.Name} ({path.Label})" for path in paths],
                    )
                    self._accept_compound_dialog()
                    self.assertFalse(Gui.Control.activeDialog())
                    self.assertEqual(
                        [path.Name for path in compound.Group], [path.Name for path in paths]
                    )
                finally:
                    if Gui.Control.activeDialog():
                        Gui.activeDocument().resetEdit()

    def test_compound_edit_stale_name_preserves_group(self):
        first = self.doc.addObject("Path::Feature", "FirstPath")
        second = self.doc.addObject("Path::Feature", "SecondPath")
        compound = self.doc.addObject("Path::FeatureCompound", "Compound")
        compound.Group = [first, second]
        self.doc.recompute()
        try:
            paths_list = self._open_compound_dialog(compound)
            self.assertEqual(paths_list.count(), 2)
            paths_list.item(1).setText("MissingPath (stale)")
            self._accept_compound_dialog()
            self.assertTrue(Gui.Control.activeDialog())
            self.assertEqual(
                [path.Name for path in compound.Group], [first.Name, second.Name]
            )
        finally:
            if Gui.Control.activeDialog():
                Gui.activeDocument().resetEdit()

    def test_start_position_rebuilds_vertices_markers_and_bbox(self):
        feat = self.doc.addObject("Path::Feature", "Toolpath")
        vobj = feat.ViewObject
        vobj.StartPosition = FreeCAD.Vector(0, 5, 0)
        feat.Path = Path.Path([Path.Command("G0", {"X": 10})])
        vobj.BoundingBox = True

        line_pts, marker_pts = _find_path_coords(vobj)
        self.assertEqual(len(line_pts), 2)
        self.assertEqual(len(marker_pts), 2)
        self._assertVectorTupleAlmostEqual(line_pts[0], (0.0, 5.0, 0.0))
        self._assertVectorTupleAlmostEqual(line_pts[1], (10.0, 5.0, 0.0))
        self._assertVectorTupleAlmostEqual(marker_pts[0], (0.0, 5.0, 0.0))
        self._assertVectorTupleAlmostEqual(marker_pts[1], (10.0, 5.0, 0.0))

        bbox = vobj.getBoundingBox()
        self.assertAlmostEqual(bbox.XMin, 0.0, places=5)
        self.assertAlmostEqual(bbox.XMax, 10.0, places=5)
        self.assertAlmostEqual(bbox.YMin, 5.0, places=5)
        self.assertAlmostEqual(bbox.YMax, 5.0, places=5)
        self.assertAlmostEqual(bbox.ZMin, 0.0, places=5)
        self.assertAlmostEqual(bbox.ZMax, 0.0, places=5)

        bbox_node = _find_bbox_node(vobj)
        self.assertIsNotNone(bbox_node)
        self._assertVectorTupleAlmostEqual(tuple(bbox_node.minBounds.getValue()), (0.0, 5.0, 0.0))
        self._assertVectorTupleAlmostEqual(tuple(bbox_node.maxBounds.getValue()), (10.0, 5.0, 0.0))

        tracker = _VisibilityChangeTracker(feat.Name)
        FreeCAD.addDocumentObserver(tracker)
        try:
            self.doc.openTransaction("ChangeStartPosition")
            vobj.StartPosition = FreeCAD.Vector(0, 7, 0)
            self.doc.commitTransaction()
        finally:
            FreeCAD.removeDocumentObserver(tracker)

        self.assertTrue(vobj.isVisible())
        self.assertTrue(feat.Visibility)
        self.assertEqual(tracker.visibility_changes, 0)

        line_pts, marker_pts = _find_path_coords(vobj)
        self.assertEqual(len(line_pts), 2)
        self.assertEqual(len(marker_pts), 2)
        self._assertVectorTupleAlmostEqual(line_pts[0], (0.0, 7.0, 0.0))
        self._assertVectorTupleAlmostEqual(line_pts[1], (10.0, 7.0, 0.0))
        self._assertVectorTupleAlmostEqual(marker_pts[0], (0.0, 7.0, 0.0))
        self._assertVectorTupleAlmostEqual(marker_pts[1], (10.0, 7.0, 0.0))

        bbox = vobj.getBoundingBox()
        self.assertAlmostEqual(bbox.XMin, 0.0, places=5)
        self.assertAlmostEqual(bbox.XMax, 10.0, places=5)
        self.assertAlmostEqual(bbox.YMin, 7.0, places=5)
        self.assertAlmostEqual(bbox.YMax, 7.0, places=5)
        self.assertAlmostEqual(bbox.ZMin, 0.0, places=5)
        self.assertAlmostEqual(bbox.ZMax, 0.0, places=5)

        self._assertVectorTupleAlmostEqual(tuple(bbox_node.minBounds.getValue()), (0.0, 7.0, 0.0))
        self._assertVectorTupleAlmostEqual(tuple(bbox_node.maxBounds.getValue()), (10.0, 7.0, 0.0))

        self.doc.undo()
        line_pts, marker_pts = _find_path_coords(vobj)
        self._assertVectorTupleAlmostEqual(line_pts[0], (0.0, 5.0, 0.0))
        self._assertVectorTupleAlmostEqual(line_pts[1], (10.0, 5.0, 0.0))
        self._assertVectorTupleAlmostEqual(marker_pts[1], (10.0, 5.0, 0.0))
        bbox = vobj.getBoundingBox()
        self.assertAlmostEqual(bbox.YMin, 5.0, places=5)
        self.assertAlmostEqual(bbox.YMax, 5.0, places=5)

    def test_start_position_rebuilds_when_hidden_and_preserves_hidden_state(self):
        feat = self.doc.addObject("Path::Feature", "HiddenToolpath")
        vobj = feat.ViewObject
        vobj.StartPosition = FreeCAD.Vector(0, 2, 1)
        feat.Path = Path.Path(
            [
                Path.Command("G0", {"X": 10}),
                Path.Command("G1", {"X": 20}),
            ]
        )

        # Populate bboxCache while visible, then hide before mutating StartPosition.
        initial_bbox = vobj.getBoundingBox()
        self.assertAlmostEqual(initial_bbox.YMin, 2.0, places=5)
        self.assertAlmostEqual(initial_bbox.ZMin, 1.0, places=5)

        vobj.Visibility = False
        self.assertFalse(vobj.isVisible())

        vobj.StartPosition = FreeCAD.Vector(0, 9, 4)

        self.assertFalse(vobj.isVisible())
        self.assertFalse(feat.Visibility)

        line_pts, marker_pts = _find_path_coords(vobj)
        self.assertEqual(len(line_pts), 3)
        self.assertEqual(len(marker_pts), 3)
        self._assertVectorTupleAlmostEqual(line_pts[0], (0.0, 9.0, 4.0))
        self._assertVectorTupleAlmostEqual(line_pts[1], (10.0, 9.0, 4.0))
        self._assertVectorTupleAlmostEqual(line_pts[2], (20.0, 9.0, 4.0))
        self._assertVectorTupleAlmostEqual(marker_pts[0], (0.0, 9.0, 4.0))
        self._assertVectorTupleAlmostEqual(marker_pts[1], (10.0, 9.0, 4.0))
        self._assertVectorTupleAlmostEqual(marker_pts[2], (20.0, 9.0, 4.0))

        updated_bbox = vobj.getBoundingBox()
        self.assertAlmostEqual(updated_bbox.XMin, 0.0, places=5)
        self.assertAlmostEqual(updated_bbox.XMax, 20.0, places=5)
        self.assertAlmostEqual(updated_bbox.YMin, 9.0, places=5)
        self.assertAlmostEqual(updated_bbox.YMax, 9.0, places=5)
        self.assertAlmostEqual(updated_bbox.ZMin, 4.0, places=5)
        self.assertAlmostEqual(updated_bbox.ZMax, 4.0, places=5)

    def test_start_position_rebuilds_relative_arc_and_subclasses(self):
        # Relative moves and arcs depend on StartPosition for every downstream vertex and center.
        arc_feat = self.doc.addObject("Path::FeaturePython", "RelativeArcPath")
        arc_vobj = arc_feat.ViewObject
        arc_vobj.Proxy = _PathViewProxy()
        arc_vobj.StartPosition = FreeCAD.Vector(0, 5, 0)
        arc_feat.Path = Path.Path(
            [
                Path.Command("G91"),
                Path.Command("G1", {"X": 10}),
                Path.Command("G2", {"X": 10, "Y": 0, "I": 5, "J": 0}),
            ]
        )
        arc_vobj.StartIndex = 1
        arc_vobj.ShowCount = 2

        initial_bbox = arc_vobj.getBoundingBox()
        self.assertAlmostEqual(initial_bbox.YMin, 5.0, places=5)
        self.assertGreater(initial_bbox.YMax, 9.9)
        self.assertLessEqual(initial_bbox.YMax, 10.0 + 1e-5)

        arc_vobj.StartPosition = FreeCAD.Vector(1, 15, 2)

        line_pts, marker_pts = _find_path_coords(arc_vobj)
        self.assertGreater(len(line_pts), 3)
        self._assertVectorTupleAlmostEqual(line_pts[0], (1.0, 15.0, 2.0))
        self._assertVectorTupleAlmostEqual(line_pts[1], (11.0, 15.0, 2.0))
        self._assertVectorTupleAlmostEqual(line_pts[-1], (21.0, 15.0, 2.0))
        # Markers: start, G1 endpoint, G2 endpoint, G2 center (16, 15, 2).
        self.assertEqual(len(marker_pts), 4)
        self._assertVectorTupleAlmostEqual(marker_pts[0], (1.0, 15.0, 2.0))
        self._assertVectorTupleAlmostEqual(marker_pts[1], (11.0, 15.0, 2.0))
        self._assertVectorTupleAlmostEqual(marker_pts[2], (21.0, 15.0, 2.0))
        self._assertVectorTupleAlmostEqual(marker_pts[3], (16.0, 15.0, 2.0))

        updated_bbox = arc_vobj.getBoundingBox()
        self.assertAlmostEqual(updated_bbox.XMin, 1.0, places=5)
        self.assertAlmostEqual(updated_bbox.XMax, 21.0, places=5)
        self.assertAlmostEqual(updated_bbox.YMin, 15.0, places=5)
        self.assertAlmostEqual(updated_bbox.YMax - initial_bbox.YMax, 10.0, places=4)
        self.assertAlmostEqual(updated_bbox.ZMin, 2.0, places=5)
        self.assertAlmostEqual(updated_bbox.ZMax, 2.0, places=5)

        # Compound subclass (ViewProviderPathCompound) inherits the same StartPosition rebuild.
        child = self.doc.addObject("Path::Feature", "ChildPath")
        child.Path = Path.Path([Path.Command("G0", {"X": 10})])
        compound = self.doc.addObject("Path::FeatureCompound", "CompoundPath")
        compound.Group = [child]
        self.doc.recompute()

        comp_vobj = compound.ViewObject
        comp_vobj.StartPosition = FreeCAD.Vector(0, 3, 0)
        comp_bbox = comp_vobj.getBoundingBox()
        self.assertAlmostEqual(comp_bbox.YMin, 3.0, places=5)
        self.assertAlmostEqual(comp_bbox.YMax, 3.0, places=5)

        comp_vobj.StartPosition = FreeCAD.Vector(0, 8, 0)
        comp_lines, comp_markers = _find_path_coords(comp_vobj)
        self._assertVectorTupleAlmostEqual(comp_lines[0], (0.0, 8.0, 0.0))
        self._assertVectorTupleAlmostEqual(comp_lines[1], (10.0, 8.0, 0.0))
        self._assertVectorTupleAlmostEqual(comp_markers[1], (10.0, 8.0, 0.0))
        comp_bbox = comp_vobj.getBoundingBox()
        self.assertAlmostEqual(comp_bbox.YMin, 8.0, places=5)
        self.assertAlmostEqual(comp_bbox.YMax, 8.0, places=5)

    def test_bounding_box_includes_first_vertex(self):
        # Empty coordinate set runs zero iterations and produces an invalid (empty) bounding box.
        feat = self.doc.addObject("Path::Feature", "TwoPointPath")
        vobj = feat.ViewObject
        empty_lines, _ = _find_path_coords(vobj)
        self.assertEqual(empty_lines, [])
        self.assertFalse(vobj.getBoundingBox().isValid())

        # Two-point path from (0, 0, 0) to (10, 0, 0) must include vertex 0 in the bounding box.
        vobj.StartPosition = FreeCAD.Vector(0, 0, 0)
        feat.Path = Path.Path([Path.Command("G0", {"X": 10})])
        vobj.BoundingBox = True

        line_pts, _ = _find_path_coords(vobj)
        self.assertEqual(len(line_pts), 2)
        self._assertVectorTupleAlmostEqual(line_pts[0], (0.0, 0.0, 0.0))
        self._assertVectorTupleAlmostEqual(line_pts[1], (10.0, 0.0, 0.0))

        bbox = vobj.getBoundingBox()
        self.assertTrue(bbox.isValid())
        self.assertAlmostEqual(bbox.XMin, 0.0, places=5)
        self.assertAlmostEqual(bbox.XMax, 10.0, places=5)
        self.assertAlmostEqual(bbox.YMin, 0.0, places=5)
        self.assertAlmostEqual(bbox.YMax, 0.0, places=5)
        self.assertAlmostEqual(bbox.ZMin, 0.0, places=5)
        self.assertAlmostEqual(bbox.ZMax, 0.0, places=5)

        # Matches Toolpath.BoundBox and updates the visual SoFCBoundingBox node.
        path_bbox = feat.Path.BoundBox
        self.assertAlmostEqual(bbox.XMin, path_bbox.XMin, places=5)
        self.assertAlmostEqual(bbox.XMax, path_bbox.XMax, places=5)

        bbox_node = _find_bbox_node(vobj)
        self.assertIsNotNone(bbox_node)
        self._assertVectorTupleAlmostEqual(tuple(bbox_node.minBounds.getValue()), (0.0, 0.0, 0.0))
        self._assertVectorTupleAlmostEqual(tuple(bbox_node.maxBounds.getValue()), (10.0, 0.0, 0.0))

        # First vertex outside the remaining points on all three axes must expand all mins.
        vobj.StartPosition = FreeCAD.Vector(-5, -3, -2)
        feat.Path = Path.Path(
            [
                Path.Command("G0", {"X": 10, "Y": 4, "Z": 6}),
                Path.Command("G1", {"X": 20, "Y": 8, "Z": 12}),
            ]
        )
        expanded = vobj.getBoundingBox()
        self.assertAlmostEqual(expanded.XMin, -5.0, places=5)
        self.assertAlmostEqual(expanded.XMax, 20.0, places=5)
        self.assertAlmostEqual(expanded.YMin, -3.0, places=5)
        self.assertAlmostEqual(expanded.YMax, 8.0, places=5)
        self.assertAlmostEqual(expanded.ZMin, -2.0, places=5)
        self.assertAlmostEqual(expanded.ZMax, 12.0, places=5)
        self._assertVectorTupleAlmostEqual(
            tuple(bbox_node.minBounds.getValue()), (-5.0, -3.0, -2.0)
        )
        self._assertVectorTupleAlmostEqual(
            tuple(bbox_node.maxBounds.getValue()), (20.0, 8.0, 12.0)
        )

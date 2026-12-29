# SPDX-License-Identifier: LGPL-2.1-or-later

# ***************************************************************************
# *   Copyright (c) 2013 Yorik van Havre <yorik@uncreated.net>              *
# *   Copyright (c) 2019 Eliud Cabrera Castillo <e.cabrera-castillo@tum.de> *
# *   Copyright (c) 2025 FreeCAD Project Association                        *
# *                                                                         *
# *   This file is part of the FreeCAD CAx development system.              *
# *                                                                         *
# *   This program is free software; you can redistribute it and/or modify  *
# *   it under the terms of the GNU Lesser General Public License (LGPL)    *
# *   as published by the Free Software Foundation; either version 2 of     *
# *   the License, or (at your option) any later version.                   *
# *   for detail see the LICENCE text file.                                 *
# *                                                                         *
# *   FreeCAD is distributed in the hope that it will be useful,            *
# *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
# *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
# *   GNU Library General Public License for more details.                  *
# *                                                                         *
# *   You should have received a copy of the GNU Library General Public     *
# *   License along with FreeCAD; if not, write to the Free Software        *
# *   Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  *
# *   USA                                                                   *
# *                                                                         *
# ***************************************************************************
"""Unit tests for the Draft Workbench, SVG import and export tests."""

## @package test_svg
# \ingroup drafttests
# \brief Unit tests for the Draft Workbench, SVG import and export tests.

## \addtogroup drafttests
# @{

import importlib.util
import os
import re
import tempfile
import types
import xml.etree.ElementTree as ET
import unittest
from unittest import mock

import FreeCAD as App
import Draft
import Part
import WorkingPlane
import draftfunctions.svgshapes as svgshapes
import importSVG
from drafttests import auxiliary as aux
from drafttests import test_base
from draftutils.messages import _msg

try:
    import Arch
except ModuleNotFoundError:
    have_arch = False
else:
    have_arch = True


class DraftSVG(test_base.DraftTestCaseDoc):
    """Test reading and writing of SVGs with Draft."""

    def test_read_svg(self):
        """Read an SVG file and import its elements as Draft objects."""
        operation = "importSVG.import"
        _msg("  Test '{}'".format(operation))
        _msg("  This test requires an SVG file to read.")

        file = "Mod/Draft/drafttest/test.svg"
        in_file = os.path.join(App.getResourceDir(), file)
        _msg("  file={}".format(in_file))
        _msg("  exists={}".format(os.path.exists(in_file)))

        obj = aux.fake_function(in_file)
        self.assertTrue(obj, "'{}' failed".format(operation))

    def test_export_svg(self):
        """Create some figures and export them to an SVG file."""
        operation = "importSVG.export"
        _msg("  Test '{}'".format(operation))

        file = "Mod/Draft/drafttest/out_test.svg"
        out_file = os.path.join(App.getResourceDir(), file)
        _msg("  file={}".format(out_file))
        _msg("  exists={}".format(os.path.exists(out_file)))

        obj = aux.fake_function(out_file)
        self.assertTrue(obj, "'{}' failed".format(operation))

    @unittest.skipIf(not have_arch, "BIM module is not installed")
    def test_get_svg_from_arch_space_with_zero_vector(self):
        """Try to get a svg string from an Arch Space with a zero-vector as direction."""
        import Part
        import Draft

        sb = Part.makeBox(1, 1, 1)
        b = self.doc.addObject("Part::Feature", "Box")
        b.Shape = sb

        s = Arch.makeSpace(b)
        self.doc.recompute()

        try:
            Draft.get_svg(s, direction=App.Vector(0, 0, 0))
        except AttributeError as err:
            self.fail("Cryptic exception thrown: {}".format(err))
        except ValueError as err:
            App.Console.PrintLog("Exception thrown, OK: {}".format(err))
        else:
            self.fail("no exception thrown")


class DraftSVGProjectionRegression(test_base.DraftTestCaseDoc):
    """Regression tests for SVG projection orientation."""

    def test_svg_projection_axes(self):
        plane = WorkingPlane.PlaneBase()
        for direction in (App.Vector(1, 0, 0), App.Vector(0, -1, 0)):
            with self.subTest(direction=direction):
                plane.align_to_point_and_axis_svg(App.Vector(), direction)
                self.assertLess(abs(plane.u.z), 1e-7)
                self.assertGreater(abs(plane.v.z), 0.999)

        for direction, expected_u in ((App.Vector(0, 0, 1), App.Vector(1, 0, 0)),
                                      (App.Vector(0, 0, -1), App.Vector(-1, 0, 0))):
            with self.subTest(direction=direction):
                plane.align_to_point_and_axis_svg(App.Vector(), direction)
                self.assertTrue(plane.u.isEqual(expected_u, 1e-7))
                self.assertTrue(plane.v.isEqual(App.Vector(0, 1, 0), 1e-7))

    def test_svg_box_side_projection_extents(self):
        obj = self.doc.addObject("Part::Feature", "ProjectionBox")
        obj.Shape = Part.makeBox(2, 3, 5)
        svg = Draft.get_svg(obj, direction=App.Vector(1, 0, 0))
        coords = re.findall(r"[ML]\s+([-+0-9.eE]+)\s+([-+0-9.eE]+)", svg)
        self.assertTrue(coords, svg)
        xs, ys = zip(*((float(x), float(y)) for x, y in coords))
        self.assertAlmostEqual(max(xs) - min(xs), 3.0)
        self.assertAlmostEqual(max(ys) - min(ys), 5.0)

    def test_svg_arc_endpoints_match_projection(self):
        for direction in (App.Vector(1, 0, 0), App.Vector(0, -1, 0), App.Vector(0, 0, 1)):
            for reverse in (False, True):
                with self.subTest(direction=direction, reverse=reverse):
                    edge = Part.makeCircle(5, App.Vector(), direction, 0, 90)
                    if reverse:
                        edge.reverse()
                    obj = self.doc.addObject("Part::Feature", "ArcProjection")
                    obj.Shape = edge
                    obj.Placement.Base = App.Vector(2, 3, 4)
                    plane = WorkingPlane.PlaneBase()
                    plane.align_to_point_and_axis_svg(App.Vector(), direction)
                    svg = Draft.get_svg(obj, direction=direction)
                    match = re.search(
                        r"M\s+([-+0-9.eE]+)\s+([-+0-9.eE]+).*?"
                        r"A\s+([-+0-9.eE]+)\s+([-+0-9.eE]+)\s+([-+0-9.eE]+)"
                        r"\s+[01]\s+([01])\s+([-+0-9.eE]+)\s+([-+0-9.eE]+)",
                        svg,
                    )
                    self.assertIsNotNone(match, svg)
                    start = svgshapes.get_proj(obj.Shape.Vertexes[0].Point, plane)
                    end = svgshapes.get_proj(obj.Shape.Vertexes[-1].Point, plane)
                    path_start = App.Vector(float(match.group(1)), float(match.group(2)), 0)
                    path_end = App.Vector(float(match.group(7)), float(match.group(8)), 0)
                    # Part.sortEdges may turn a reversed edge around, so the path can run
                    # either way. Its sweep flag has to fit the direction it was given.
                    if path_start.distanceToPoint(App.Vector(start.x, start.y, 0)) > 1e-5:
                        start, end = end, start
                    for actual, expected in zip(
                        (path_start.x, path_start.y, path_end.x, path_end.y),
                        (start.x, start.y, end.x, end.y),
                    ):
                        self.assertAlmostEqual(actual, expected, places=5, msg=svg)
                    center = svgshapes.get_proj(obj.Placement.Base, plane)
                    center = App.Vector(center.x, center.y, 0)
                    turn = (path_start - center).cross(path_end - center).z
                    self.assertEqual(match.group(6), "1" if turn > 0 else "0", svg)

    @unittest.skipUnless(importlib.util.find_spec("ArchSectionPlane"), "BIM module is not installed")
    def test_section_fill_matches_outline(self):
        import ArchSectionPlane
        obj = self.doc.addObject("Part::Feature", "SectionObject")
        obj.Shape = Part.makeBox(1, 3, 5, App.Vector(0, 2, 4))
        for direction in (App.Vector(1, 0, 0), App.Vector(0, -1, 0)):
            with self.subTest(direction=direction):
                plane = WorkingPlane.PlaneBase()
                plane.align_to_point_and_axis_svg(App.Vector(), direction)
                corners = [plane.u * x + plane.v * y for x, y in
                           ((2, 4), (5, 4), (5, 9), (2, 9), (2, 4))]
                face = Part.Face(Part.makePolygon(corners))
                cache = [[face], [face], [face], None, None, None, [(obj, [face])]]
                source = types.SimpleNamespace(Proxy=types.SimpleNamespace(shapecache=cache))
                section_data = ([obj], None, False, False, direction)
                with mock.patch.object(ArchSectionPlane, "getSectionData", return_value=section_data), \
                     mock.patch.object(ArchSectionPlane, "update_svg_cache", return_value=""):
                    svg = ArchSectionPlane.getSVG(source, allOn=True, showFill=True, showHidden=True)
                root = ET.fromstring("<svg>" + svg + "</svg>")
                fill = root.find(".//g[@transform='rotate(180)']/path")
                hidden = root.find(".//g[@transform='scale(-1,1)']")
                self.assertIsNotNone(fill, svg)
                self.assertIsNotNone(hidden, svg)

                def points(path):
                    return [(float(x), float(y)) for x, y in re.findall(
                        r"[ML]\s*([-+0-9.eE]+)[,\s]+([-+0-9.eE]+)", path.get("d"))]

                fill_points = [(-x, -y) for x, y in points(fill)]
                hidden_paths = hidden.findall(".//path")
                hidden_points = [(-x, -y) for path in hidden_paths for x, y in points(path)]
                outline_groups = [group for group in root.findall("./g")
                                  if group.get("transform") == "scale(1, -1)"]
                outline_groups.sort(key=lambda group: float(group.get("stroke-width")[:-2]))
                self.assertEqual(len(outline_groups), 2, svg)
                outline_points = [[(x, -y) for path in group.findall(".//path")
                                   for x, y in points(path)] for group in outline_groups]
                for projected_points in (*outline_points, hidden_points):
                    self.assertTrue(projected_points, svg)
                    for i in (0, 1):
                        self.assertAlmostEqual(min(p[i] for p in fill_points),
                                               min(p[i] for p in projected_points), places=5, msg=svg)
                        self.assertAlmostEqual(max(p[i] for p in fill_points),
                                               max(p[i] for p in projected_points), places=5, msg=svg)


class DraftSVGExportRegression(test_base.DraftTestCaseDoc):
    """Regression tests for SVG export edge cases."""

    @staticmethod
    def _make_face_with_circular_island():
        outer = Part.makePolygon(
            [
                App.Vector(0, 0, 0),
                App.Vector(20, 0, 0),
                App.Vector(20, 20, 0),
                App.Vector(0, 20, 0),
                App.Vector(0, 0, 0),
            ]
        )
        inner = Part.Wire([Part.makeCircle(5, App.Vector(10, 10, 0), App.Vector(0, 0, 1))])
        return Part.Face([outer, inner])

    @staticmethod
    def _make_circular_face():
        wire = Part.Wire([Part.makeCircle(5, App.Vector(0, 0, 0), App.Vector(0, 0, 1))])
        return Part.Face([wire])

    @staticmethod
    def _make_face_with_rectangular_island_in_circle():
        outer = Part.Wire([Part.makeCircle(10, App.Vector(10, 10, 0), App.Vector(0, 0, 1))])
        inner = Part.makePolygon(
            [
                App.Vector(7, 8, 0),
                App.Vector(13, 8, 0),
                App.Vector(13, 12, 0),
                App.Vector(7, 12, 0),
                App.Vector(7, 8, 0),
            ]
        )
        return Part.Face([outer, inner])

    def _add_shape(self, name, shape):
        obj = self.doc.addObject("Part::Feature", name)
        obj.Shape = shape
        self.doc.recompute()
        return obj

    def _assert_island_svg(self, svg):
        self.assertIn("<path ", svg)
        self.assertIn("fill-rule: evenodd", svg)
        self.assertNotIn("<circle ", svg)
        self.assertEqual(svg.count("M "), 2)
        self.assertEqual(svg.count("Z "), 2)
        self.assertEqual(svg.count("A "), 2)
        self.assertEqual(svg.count("L "), 4)

    @staticmethod
    def _iter_island_cases():
        return (
            ("rect_outer_circle_hole", DraftSVGExportRegression._make_face_with_circular_island),
            (
                "circle_outer_rect_hole",
                DraftSVGExportRegression._make_face_with_rectangular_island_in_circle,
            ),
        )

    @staticmethod
    def _force_circle_fallback():
        return mock.patch.object(svgshapes.TechDraw, "projectToSVG", return_value="")

    def test_get_svg_from_face_with_circular_island(self):
        with self._force_circle_fallback():
            for name, shape_factory in self._iter_island_cases():
                with self.subTest(case=name):
                    obj = self._add_shape(f"IslandFace_{name}", shape_factory())
                    svg = Draft.get_svg(obj, direction=App.Vector(0, 0, 1))
                    self._assert_island_svg(svg)

    def test_get_svg_from_face_with_circular_island_for_techdraw(self):
        with self._force_circle_fallback():
            for name, shape_factory in self._iter_island_cases():
                with self.subTest(case=name):
                    obj = self._add_shape(f"TechDrawIslandFace_{name}", shape_factory())
                    svg = Draft.get_svg(obj, direction=App.Vector(0, 0, 1), techdraw=True)
                    self._assert_island_svg(svg)

    def test_export_svg_from_face_with_circular_island(self):
        with self._force_circle_fallback():
            for name, shape_factory in self._iter_island_cases():
                with self.subTest(case=name):
                    obj = self._add_shape(f"ExportIslandFace_{name}", shape_factory())
                    with tempfile.TemporaryDirectory() as temp_dir:
                        out_file = os.path.join(temp_dir, "island_face.svg")
                        importSVG.export([obj], out_file)
                        with open(out_file, "r", encoding="utf-8") as svg_file:
                            svg = svg_file.read()
                    self._assert_island_svg(svg)

    def test_get_svg_from_circular_face_stays_compact(self):
        obj = self._add_shape("DiskFace", self._make_circular_face())

        svg = Draft.get_svg(obj, direction=App.Vector(0, 0, 1))

        self.assertIn("<circle ", svg)
        self.assertNotIn("fill-rule: evenodd", svg)

    def test_get_svg_from_projected_circle_and_arc_uses_curves(self):
        """Projected circles and arcs must be exported as curves, not as line segments."""
        normal = App.Vector(1, 0, 1)
        circle = Part.makeCircle(20, App.Vector(0, 0, 0), normal)
        arc = Part.ArcOfCircle(Part.Circle(App.Vector(0, 0, 0), normal, 20), 0.3, 2.5).toShape()
        for name, shape in (("circle", circle), ("arc", arc)):
            with self.subTest(case=name):
                obj = self._add_shape(f"Projected_{name}", shape)
                svg = Draft.get_svg(obj, direction=App.Vector(0, 0, 1))
                self.assertIn("C ", svg)
                self.assertNotIn("L ", svg)


## @}

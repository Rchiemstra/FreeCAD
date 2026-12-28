# SPDX-License-Identifier: LGPL-2.1-or-later

import math
import unittest

import FreeCAD as App
import Part
import Surface  # Registers Surface::GeomFillSurface.


class TestGeomFillSurface(unittest.TestCase):
    def setUp(self):
        self.doc = App.newDocument("TestGeomFillSurface")

    def tearDown(self):
        App.closeDocument(self.doc.Name)

    def make_boundaries(self, reversed_edge, bezier=False, direct_spline=False):
        a, b = App.Vector(0, 0, 0), App.Vector(4, 0, 0)
        c, mid = App.Vector(1, 3, 2), App.Vector(2, -1, 0)
        if bezier:
            poles = [(a, App.Vector(2, -2, 0), b), (b, c), (c, a)]
            curves = []
            for points in poles:
                curve = Part.BezierCurve()
                curve.setPoles(list(points))
                curves.append(curve.toBSpline().toShape() if direct_spline else curve.toShape())
        else:
            curves = [Part.Arc(a, mid, b).toShape(), Part.makeLine(b, c), Part.makeLine(c, a)]
        curves[reversed_edge].reverse()
        objects = []
        for edge in curves:
            obj = self.doc.addObject("Part::Feature", "Boundary")
            obj.Shape = edge
            objects.append(obj)
        self.assertEqual(objects[reversed_edge].Shape.Orientation, "Reversed")
        return objects

    def make_fill(self, objects, order, flagged=None, fill_type="Stretched"):
        fill = self.doc.addObject("Surface::GeomFillSurface", "Fill")
        fill.FillType = fill_type
        fill.BoundaryList = [(objects[i], ["Edge1"]) for i in order]
        fill.ReversedList = [i == flagged for i in order]
        self.doc.recompute()
        self.assertFalse(fill.Shape.isNull(), fill.getStatusString())
        self.assertTrue(fill.Shape.isValid(), fill.getStatusString())
        self.assertEqual(len(fill.Shape.Faces), 1)
        return fill.Shape

    def assert_boundary(self, face, objects):
        self.assertTrue(face.Faces[0].OuterWire.isClosed())
        for obj in objects:
            edge = obj.Shape.Edges[0]
            first, last = edge.ParameterRange
            for fraction in (0.0, 0.25, 0.5, 0.75, 1.0):
                point = edge.valueAt(first + fraction * (last - first))
                # Circular edges are approximated as polynomial B-splines.
                self.assertLess(Part.Vertex(point).distToShape(face)[0], 2e-5)

    def check_reordered_boundary(self, reversed_edge, order, bezier=False, direct_spline=False):
        objects = self.make_boundaries(reversed_edge, bezier, direct_spline)
        face = self.make_fill(objects, order)
        self.assert_boundary(face, objects)
        # Flags correspond to the original selection, even when it is reordered.
        for flagged in order:
            face = self.make_fill(objects, order, flagged)
            self.assert_boundary(face, objects)

    def check_open_pair_flags(self):
        poles = [
            [(0, 0, 0), (1, 0, 1), (4, 0, 0)],
            [(0, 3, 1), (2, 5, 3), (5, 3, -1)],
        ]

        def boundary(points):
            curve = Part.BezierCurve()
            curve.setPoles([App.Vector(*point) for point in points])
            obj = self.doc.addObject("Part::Feature", "OpenBoundary")
            obj.Shape = curve.toShape()
            return obj

        objects = [boundary(points) for points in poles]
        for order in ((0, 1), (1, 0)):
            baseline = self.make_fill(objects, order)
            for flagged in order:
                flagged_face = self.make_fill(objects, order, flagged)
                physically_reversed = list(objects)
                physically_reversed[flagged] = boundary(poles[flagged][::-1])
                expected = self.make_fill(physically_reversed, order)
                self.assertGreater(abs(baseline.Area - flagged_face.Area), 1.0)
                self.assertAlmostEqual(flagged_face.Area, expected.Area, places=6)
                for source, target in ((flagged_face, expected), (expected, flagged_face)):
                    face = source.Faces[0]
                    u0, u1, v0, v1 = face.ParameterRange
                    for u in (0.25, 0.75):
                        for v in (0.25, 0.75):
                            point = face.valueAt(u0 + u * (u1 - u0), v0 + v * (v1 - v0))
                            self.assertLess(Part.Vertex(point).distToShape(target)[0], 1e-6)

    def test_reversed_line_with_arc_boundary(self):
        self.check_reordered_boundary(1, (1, 0, 2))

    def test_reversed_arc_with_line_boundary(self):
        self.check_reordered_boundary(0, (0, 2, 1))

    def test_reversed_bezier_line(self):
        self.check_reordered_boundary(1, (1, 0, 2), bezier=True)
        self.check_open_pair_flags()

    def test_reversed_direct_bspline_line(self):
        self.check_reordered_boundary(1, (1, 0, 2), bezier=True, direct_spline=True)

    def test_closed_semicircle_pair(self):
        a, mid, b = App.Vector(0, 0, 0), App.Vector(2, -2, 0), App.Vector(4, 0, 0)
        objects = []
        for edge in (Part.Arc(a, mid, b).toShape(), Part.makeLine(b, a)):
            obj = self.doc.addObject("Part::Feature", "Boundary")
            obj.Shape = edge
            objects.append(obj)
        for fill_type in ("Stretched", "Coons"):
            for flagged in (None, 0, 1):
                with self.subTest(fill_type=fill_type, flagged=flagged):
                    face = self.make_fill(objects, (0, 1), flagged, fill_type)
                    self.assertLess(abs(face.Area - 2 * math.pi), 1e-4)

    def test_separate_circles(self):
        objects = []
        for z in (0, 3):
            obj = self.doc.addObject("Part::Feature", "Circle")
            obj.Shape = Part.makeCircle(2, App.Vector(0, 0, z), App.Vector(0, 0, 1))
            objects.append(obj)
        for fill_type in ("Stretched", "Coons"):
            with self.subTest(fill_type=fill_type):
                face = self.make_fill(objects, (0, 1), fill_type=fill_type)
                self.assertLess(abs(face.Area - 12 * math.pi), 1e-3)

    def test_reversed_list_starts_empty(self):
        surface = self.doc.addObject("Surface::GeomFillSurface", "Surface")
        self.assertEqual(tuple(surface.ReversedList), ())

    def test_surplus_legacy_orientation_flag_is_removed(self):
        surface = self.doc.addObject("Surface::GeomFillSurface", "Surface")
        edge1 = self.doc.addObject("PartDesign::Feature", "Edge1")
        edge2 = self.doc.addObject("PartDesign::Feature", "Edge2")
        surface.BoundaryList = [(edge1, ["Edge1"]), (edge2, ["Edge1"])]

        surface.ReversedList = [True, False, True]

        self.assertEqual(tuple(surface.ReversedList), (True, False))

# SPDX-License-Identifier: LGPL-2.1-or-later

# **************************************************************************
#   Copyright (c) 2011 Juergen Riegel <FreeCAD@juergen-riegel.net>        *
#                                                                         *
#   This file is part of the FreeCAD CAx development system.              *
#                                                                         *
#   This program is free software; you can redistribute it and/or modify  *
#   it under the terms of the GNU Lesser General Public License (LGPL)    *
#   as published by the Free Software Foundation; either version 2 of     *
#   the License, or (at your option) any later version.                   *
#   for detail see the LICENCE text file.                                 *
#                                                                         *
#   FreeCAD is distributed in the hope that it will be useful,            *
#   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
#   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
#   GNU Library General Public License for more details.                  *
#                                                                         *
#   You should have received a copy of the GNU Library General Public     *
#   License along with FreeCAD; if not, write to the Free Software        *
#   Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  *
#   USA                                                                   *
# **************************************************************************

import FreeCAD, unittest, Part
import copy
import math
import warnings
from FreeCAD import Units
from FreeCAD import Base

App = FreeCAD

from parttests.BRep_tests import BRepTests
from parttests.Geom2d_tests import Geom2dTests
from parttests.TestDegenerateConicIntersection import TestDegenerateConicIntersection
from parttests.regression_tests import RegressionTests
from parttests.TopoShapeListTest import TopoShapeListTest
from parttests.TopoShapeTest import TopoShapeTest
from parttests.TestLinkArrayCircular import TestLinkArrayCircular
from parttests.TestLinkArrayLinear import TestLinkArrayLinear
from parttests.TestLinkArrayPath import TestLinkArrayPath
from parttests.TestLinkArrayPoint import TestLinkArrayPoint
from parttests.TestPartMirror import TestPartMirroringRegression
from parttests.TestFaceMakerUnifiedPlanar import *
from parttests.TestFaceMakerUnifiedNonPlanar import *


# ---------------------------------------------------------------------------
# define the test cases to test the FreeCAD Part module
# ---------------------------------------------------------------------------
def getCoincidentVertexes(vtx1, vtx2):
    pairs = []
    tol = Part.Precision.confusion()
    for i in vtx1:
        for j in vtx2:
            if i.Point.distanceToPoint(j.Point) < tol:
                pairs.append((i, j))

    return pairs


class PartShellSewingTest(unittest.TestCase):
    def test_independent_faces_and_sewing_option(self):
        faces = [Part.makePlane(10, 10), Part.makePlane(10, 10, App.Vector(10, 0, 0))]
        for make in (Part.Shell, Part.makeShell):
            with self.subTest(constructor=make):
                self.assertEqual(len(make(faces).Edges), 7)
                self.assertEqual(len(make(faces, sew=False).Edges), 8)
                self.assertEqual(len(make(faces, sew=True).Edges), 7)
        self.assertEqual(len(Part.Shell(faces=faces, sew=False).Edges), 8)
        self.assertEqual(len(Part.Shell(faces=faces).Edges), 7)
        shell = Part.Shell()
        for face in faces:
            shell.add(face)
        self.assertEqual(len(shell.Edges), 8)
        self.assertEqual(len(Part.Shell(faces, False).Edges), 8)
        self.assertEqual(len(Part.makeShell(faces, "op", False).Edges), 8)
        self.assertEqual(len(Part.makeShell(faces, "op").Edges), 7)
        self.assertTrue(Part.Shell().isNull())
        for make in (Part.Shell, Part.makeShell):
            with self.assertRaisesRegex(ValueError, "Null shape"):
                make([])

    def test_already_shared_edges_are_preserved(self):
        faces = Part.makeBox(10, 10, 10).Faces
        pair = next((a, b) for i, a in enumerate(faces) for b in faces[i + 1:]
                    if any(x.isSame(y) for x in a.Edges for y in b.Edges))
        for make in (Part.Shell, Part.makeShell):
            with self.subTest(constructor=make):
                self.assertEqual(len(make(pair).Edges), 7)
                self.assertEqual(len(make(pair, sew=False).Edges), 7)


class ClosestCurveParameterTests(unittest.TestCase):
    def assert_nearest(self, curve, point, expected, tolerance=1e-8):
        parameter = curve.parameter(point)
        self.assertAlmostEqual(parameter, expected, delta=tolerance)
        self.assertAlmostEqual(
            curve.value(parameter).distanceToPoint(point),
            curve.value(expected).distanceToPoint(point),
            delta=1e-8,
        )

    def assert_outside_ends(self, curve, offset=1e-5):
        first, last = curve.FirstParameter, curve.LastParameter
        step = (last - first) * 1e-6
        for end, inner in ((first, first + step), (last, last - step)):
            end_point = curve.value(end)
            outward = end_point - curve.value(inner)
            outward.normalize()
            with self.subTest(parameter=end):
                self.assert_nearest(curve, end_point + outward * offset, end)
        middle = (first + last) / 2
        self.assert_nearest(curve, curve.value(middle), middle)

    def test_arcs_include_both_endpoints(self):
        circle = Part.Circle(Base.Vector(), Base.Vector(0, 0, 1), 10)
        for degrees in (90, 170, 190, 270, 350):
            with self.subTest(degrees=degrees):
                arc = Part.ArcOfCircle(circle, 0, math.radians(degrees))
                self.assert_outside_ends(arc, offset=1e-6)

    def test_bspline_arc_and_curves_include_both_endpoints(self):
        circle = Part.Circle(Base.Vector(), Base.Vector(0, 0, 1), 10)
        arc = Part.ArcOfCircle(circle, 0, math.radians(270)).toBSpline()
        self.assert_outside_ends(arc, offset=1e-4)
        for poles in (
            [(-10, 10), (-10, -10), (10, -10), (10, 10)],
            [(-10, 0), (-5, 15), (5, -15), (10, 0)],
        ):
            with self.subTest(poles=poles):
                spline = Part.BSplineCurve()
                spline.buildFromPoles([Base.Vector(x, y, 0) for x, y in poles])
                self.assert_outside_ends(spline)

    def test_unbounded_line_and_circle_keep_projection(self):
        circle = Part.Circle(Base.Vector(), Base.Vector(0, 0, 1), 10)
        self.assert_nearest(circle, Base.Vector(0, 12, 0), math.pi / 2)
        line = Part.Line()
        point = line.value(3)
        self.assert_nearest(line, point, 3)


class PartGeometryConstructorErrors(unittest.TestCase):
    @staticmethod
    def bounded_surface():
        surface = Part.BSplineSurface()
        surface.buildFromPolesMultsKnots(
            [[App.Vector(0, 0, 0), App.Vector(0, 10, 0)],
             [App.Vector(10, 0, 0), App.Vector(10, 10, 0)]],
            [2, 2], [2, 2], [0.0, 1.0], [0.0, 1.0], False, False, 1, 1,
        )
        return surface

    def test_valid_and_invalid_constructor_inputs(self):
        surface = self.bounded_surface()
        self.assertIsInstance(Part.RectangularTrimmedSurface(surface, 0.0, 1.0, 0.0, 1.0),
                              Part.RectangularTrimmedSurface)
        self.assertIsInstance(Part.RectangularTrimmedSurface(surface, 0.0, 1.0, True),
                              Part.RectangularTrimmedSurface)
        origin, normal, zero = App.Vector(), App.Vector(0, 0, 1), App.Vector()
        self.assertIsInstance(Part.Circle(origin, normal, 2.0), Part.Circle)
        self.assertIsInstance(Part.Plane(origin, normal), Part.Plane)
        for make in (
            lambda: Part.RectangularTrimmedSurface(surface, 0.0, 1.0, 0.0, 1.1),
            lambda: Part.RectangularTrimmedSurface(surface, 0.0, 1.1, True),
            lambda: Part.Circle(origin, zero, 2.0),
            lambda: Part.Plane(origin, zero),
        ):
            with self.subTest(make=make):
                with self.assertRaises(Part.OCCError) as error:
                    make()
                self.assertTrue(str(error.exception))
        with self.assertRaises(TypeError):
            Part.Circle("invalid")
        with self.assertRaises(TypeError):
            Part.Plane("invalid")

    def test_constructor_errors_propagate_on_python_thread(self):
        import threading

        failures = []

        def worker():
            try:
                surface = self.bounded_surface()
                for make in (
                    lambda: Part.RectangularTrimmedSurface(surface, 0.0, 1.0, 0.0, 1.1),
                    lambda: Part.Circle(App.Vector(), App.Vector(), 1.0),
                    lambda: Part.Plane(App.Vector(), App.Vector()),
                ):
                    try:
                        make()
                    except Part.OCCError:
                        continue
                    failures.append("constructor unexpectedly succeeded")
            except Exception as error:
                failures.append(repr(error))

        thread = threading.Thread(target=worker, daemon=True)
        thread.start()
        thread.join(timeout=10)
        self.assertFalse(thread.is_alive(), "constructor worker did not finish")
        self.assertEqual(failures, [])

    def test_valid_remaining_geometry_constructors(self):
        origin = App.Vector()
        normal = App.Vector(0, 0, 1)
        point = App.Vector(1, 0, 0)
        v2 = App.Base.Vector2d
        self.assertIsInstance(Part.Cone(), Part.Cone)
        self.assertIsInstance(Part.Cone(origin, normal, 1.0, 2.0), Part.Cone)
        cylinder = Part.Cylinder(Part.Circle(origin, normal, 2.0))
        self.assertIsInstance(cylinder, Part.Cylinder)
        self.assertIsInstance(Part.Cylinder(), Part.Cylinder)
        self.assertIsInstance(Part.Ellipse(origin, 2.0, 1.0), Part.Ellipse)
        self.assertIsInstance(Part.Ellipse(), Part.Ellipse)
        self.assertIsInstance(Part.Hyperbola(origin, 2.0, 1.0), Part.Hyperbola)
        self.assertIsInstance(Part.Hyperbola(), Part.Hyperbola)
        self.assertIsInstance(Part.Parabola(point, origin, normal), Part.Parabola)
        self.assertIsInstance(Part.Parabola(), Part.Parabola)
        self.assertIsInstance(Part.Geom2d.Circle2d(v2(0, 0), 1.0), Part.Geom2d.Circle2d)
        self.assertIsInstance(Part.Geom2d.Ellipse2d(v2(0, 0), 2.0, 1.0), Part.Geom2d.Ellipse2d)
        self.assertIsInstance(Part.Geom2d.Hyperbola2d(v2(0, 0), 2.0, 1.0), Part.Geom2d.Hyperbola2d)
        algo = Part.HLRBRep.Algo()
        self.assertIsInstance(algo, Part.HLRBRep.Algo)
        self.assertIsInstance(Part.HLRBRep.PolyAlgo(), Part.HLRBRep.PolyAlgo)
        self.assertIsInstance(Part.HLRBRep.HLRToShape(algo), Part.HLRBRep.HLRToShape)
        self.assertIsInstance(Part.ShapeFix.Edge(), Part.ShapeFix.Edge)
        self.assertIsInstance(Part.ShapeFix.FreeBounds(), Part.ShapeFix.FreeBounds)
        self.assertIsInstance(Part.ShapeFix.Root(), Part.ShapeFix.Root)
        self.assertIsInstance(Part.ShapeFix.Shape(), Part.ShapeFix.Shape)
        self.assertIsInstance(Part.ShapeFix.Shell(), Part.ShapeFix.Shell)
        self.assertIsInstance(Part.ShapeFix.Solid(), Part.ShapeFix.Solid)
        self.assertIsInstance(Part.ShapeFix.SplitCommonVertex(), Part.ShapeFix.SplitCommonVertex)
        self.assertIsInstance(Part.ShapeFix.Wire(), Part.ShapeFix.Wire)
        self.assertIsInstance(Part.ShapeFix.Wireframe(), Part.ShapeFix.Wireframe)

    def test_invalid_remaining_geometry_constructors(self):
        origin = App.Vector()
        point = App.Vector(1, 0, 0)
        v2 = App.Base.Vector2d
        for make in (
            lambda: Part.Cone(origin, origin, point, App.Vector(1, 1, 0)),
            lambda: Part.Parabola(point, origin, origin),
            lambda: Part.Parabola(origin, origin, App.Vector(0, 0, 1)),
            lambda: Part.Geom2d.Circle2d(v2(0, 0), v2(1, 0), v2(2, 0)),
            lambda: Part.Geom2d.Circle2d(v2(0, 0), v2(0, 0), v2(2, 0)),
            lambda: Part.Geom2d.ArcOfCircle2d(v2(0, 0), v2(1, 0), v2(2, 0)),
            lambda: Part.Geom2d.ArcOfCircle2d(v2(0, 0), v2(1, 0), v2(1, 0)),
            lambda: Part.Geom2d.Ellipse2d(v2(0, 0), v2(1, 0), v2(2, 0)),
            lambda: Part.Geom2d.Hyperbola2d(v2(0, 0), v2(1, 0), v2(1, 0)),
        ):
            with self.subTest(make=make):
                with self.assertRaises(Part.OCCError) as error:
                    make()
                self.assertTrue(str(error.exception))

    def test_remaining_constructor_errors_propagate_on_python_thread(self):
        import threading

        failures = []

        def worker():
            try:
                origin = App.Vector()
                point = App.Vector(1, 0, 0)
                v2 = App.Base.Vector2d
                for make in (
                    lambda: Part.Cone(origin, origin, point, App.Vector(1, 1, 0)),
                    lambda: Part.Parabola(point, origin, origin),
                    lambda: Part.Geom2d.Circle2d(v2(0, 0), v2(1, 0), v2(2, 0)),
                    lambda: Part.Geom2d.Circle2d(v2(0, 0), v2(0, 0), v2(2, 0)),
                    lambda: Part.Geom2d.ArcOfCircle2d(v2(0, 0), v2(1, 0), v2(2, 0)),
                    lambda: Part.Geom2d.ArcOfCircle2d(v2(0, 0), v2(1, 0), v2(1, 0)),
                    lambda: Part.Geom2d.Ellipse2d(v2(0, 0), v2(1, 0), v2(2, 0)),
                    lambda: Part.Geom2d.Hyperbola2d(v2(0, 0), v2(1, 0), v2(1, 0)),
                ):
                    try:
                        make()
                    except Part.OCCError:
                        continue
                    failures.append("constructor unexpectedly succeeded")
            except Exception as error:
                failures.append(repr(error))

        thread = threading.Thread(target=worker, daemon=True)
        thread.start()
        thread.join(timeout=10)
        self.assertFalse(thread.is_alive(), "constructor worker did not finish")
        self.assertEqual(failures, [])


class PartTestCases(unittest.TestCase):
    def setUp(self):
        self.Doc = FreeCAD.newDocument("PartTest")

    def testOffsetSurfaceExplainsC0Corner(self):
        surface = Part.BSplineSurface()
        surface.buildFromPolesMultsKnots(
            [[App.Vector(0, 0, 0), App.Vector(0, 10, 0)],
             [App.Vector(5, 0, 0), App.Vector(5, 10, 0)],
             [App.Vector(10, 0, 5), App.Vector(10, 10, 5)]],
            [2, 1, 2], [2, 2], [0.0, 0.5, 1.0], [0.0, 1.0], False, False, 1, 1,
        )
        with self.assertRaises(Part.OCCError) as error:
            Part.OffsetSurface(surface, 1.0)
        self.assertIn("C1-continuous", str(error.exception))
        self.assertIn("split at C0 knots", str(error.exception))
        self.assertIn("no C1 Surface", str(error.exception))

    def testToroidRadiusErrorSuggestsAlternatives(self):
        toroid = Part.Toroid()
        with self.assertRaises(RuntimeError) as error:
            toroid.MinorRadius = toroid.MajorRadius + 1.0
        self.assertIn("Minor radius must be positive and lower than major radius", str(error.exception))
        self.assertIn("Part.makeTorus", str(error.exception))
        self.assertIn("surface of revolution", str(error.exception))
        with self.assertRaises(RuntimeError) as error:
            toroid.MajorRadius = toroid.MinorRadius / 2.0
        self.assertIn("Major radius must be positive and higher than minor radius", str(error.exception))
        self.assertIn("Part.makeTorus", str(error.exception))

    def testBoxCase(self):
        self.Box = self.Doc.addObject("Part::Box", "Box")
        self.Doc.recompute()
        self.assertEqual(len(self.Box.Shape.Faces), 6)

    def testIssue2985(self):
        v1 = App.Vector(0.0, 0.0, 0.0)
        v2 = App.Vector(10.0, 0.0, 0.0)
        v3 = App.Vector(10.0, 0.0, 10.0)
        v4 = App.Vector(0.0, 0.0, 10.0)
        edge1 = Part.makeLine(v1, v2)
        edge2 = Part.makeLine(v2, v3)
        edge3 = Part.makeLine(v3, v4)
        edge4 = Part.makeLine(v4, v1)
        # Travis build confirms the crash under macOS
        # result = Part.makeFilledFace([edge1,edge2,edge3,edge4])
        # self.Doc.addObject("Part::Feature","Face").Shape = result
        # self.assertTrue(isinstance(result.Surface, Part.BSplineSurface))

    def testDeprecatedInsertWarningDoesNotCreateDocument(self):
        document_name = "DeprecatedPartInsertTest"
        try:
            with warnings.catch_warnings():
                warnings.simplefilter("error", DeprecationWarning)
                with self.assertRaises(DeprecationWarning):
                    Part.insert("missing.step", document_name)
            self.assertNotIn(document_name, FreeCAD.listDocuments())
        finally:
            if document_name in FreeCAD.listDocuments():
                FreeCAD.closeDocument(document_name)

    def testDeprecatedInsertWarningIncludesLifecycle(self):
        document_name = "DeprecatedPartInsertMessageTest"
        try:
            with warnings.catch_warnings():
                warnings.simplefilter("error", DeprecationWarning)
                with self.assertRaises(DeprecationWarning) as caught:
                    Part.insert("missing.step", document_name)
            self.assertEqual(
                str(caught.exception),
                "Method 'Part.insert' is deprecated since FreeCAD 26.3 and will be removed in "
                "FreeCAD 27.2; use Import.insert instead.",
            )
        finally:
            if document_name in FreeCAD.listDocuments():
                FreeCAD.closeDocument(document_name)

    def tearDown(self):
        # closing doc
        FreeCAD.closeDocument("PartTest")
        # print ("omit closing document for debugging")


class PartTestBSplineCurve(unittest.TestCase):
    def setUp(self):
        self.Doc = FreeCAD.newDocument("PartTest")

        poles = [[0, 0, 0], [1, 1, 0], [2, 0, 0]]
        self.spline = Part.BSplineCurve()
        self.spline.buildFromPoles(poles)

        poles = [[0, 0, 0], [1, 1, 0], [2, 0, 0], [1, -1, 0]]
        self.nurbs = Part.BSplineCurve()
        self.nurbs.buildFromPolesMultsKnots(poles, (3, 1, 3), (0, 0.5, 1), False, 2)

    def testProperties(self):
        self.assertEqual(self.spline.Continuity, "CN")
        self.assertEqual(self.spline.Degree, 2)
        self.assertEqual(self.spline.EndPoint, App.Vector(2, 0, 0))
        self.assertEqual(self.spline.FirstParameter, 0.0)
        self.assertEqual(self.spline.FirstUKnotIndex, 1)
        self.assertEqual(self.spline.KnotSequence, [0.0, 0.0, 0.0, 1.0, 1.0, 1.0])
        self.assertEqual(self.spline.LastParameter, 1.0)
        self.assertEqual(self.spline.LastUKnotIndex, 2)
        max_degree = self.spline.MaxDegree
        self.assertEqual(self.spline.NbKnots, 2)
        self.assertEqual(self.spline.NbPoles, 3)
        self.assertEqual(self.spline.StartPoint, App.Vector(0.0, 0.0, 0.0))

    def testGetters(self):
        """only check if the function doesn't crash"""
        self.spline.getKnot(1)
        self.spline.getKnots()
        self.spline.getMultiplicities()
        self.spline.getMultiplicity(1)
        self.spline.getPole(1)
        self.spline.getPoles()
        self.spline.getPolesAndWeights()
        self.spline.getResolution(0.5)
        self.spline.getWeight(1)
        self.spline.getWeights()

    def testSetters(self):
        spline = copy.copy(self.spline)
        spline.setKnot(1, 0.1)
        spline.setPeriodic()
        spline.setNotPeriodic()
        # spline.setKnots()
        # spline.setOrigin(2)   # not working?
        self.spline.setPole(1, App.Vector([1, 0, 0]))  # first parameter 0 gives occ error

    def testIssue2671(self):
        if "BUILD_SPREADSHEET" in FreeCAD.__cmake__:
            self.Doc = App.newDocument("Issue2671")
            Box = self.Doc.addObject("Part::Box", "Box")
            Mirroring = self.Doc.addObject("Part::Mirroring", "Mirroring")
            Spreadsheet = self.Doc.addObject("Spreadsheet::Sheet", "Spreadsheet")
            Mirroring.Source = Box
            Mirroring.Base = (8, 5, 25)
            Mirroring.Normal = (0.5, 0.2, 0.9)
            Spreadsheet.set("A1", "=Mirroring.Base.x")
            Spreadsheet.set("B1", "=Mirroring.Base.y")
            Spreadsheet.set("C1", "=Mirroring.Base.z")
            Spreadsheet.set("A2", "=Mirroring.Normal.x")
            Spreadsheet.set("B2", "=Mirroring.Normal.y")
            Spreadsheet.set("C2", "=Mirroring.Normal.z")
            self.Doc.recompute()
            self.assertEqual(Spreadsheet.A1, Units.Quantity("8 mm"))
            self.assertEqual(Spreadsheet.B1, Units.Quantity("5 mm"))
            self.assertEqual(Spreadsheet.C1, Units.Quantity("25 mm"))
            self.assertEqual(Spreadsheet.A2, Units.Quantity("0.5 mm"))
            self.assertEqual(Spreadsheet.B2, Units.Quantity("0.2 mm"))
            self.assertEqual(Spreadsheet.C2, Units.Quantity("0.9 mm"))
            App.closeDocument("Issue2671")

    def testIssue2876(self):
        if "BUILD_SPREADSHEET" in FreeCAD.__cmake__:
            self.Doc = App.newDocument("Issue2876")
            Cylinder = self.Doc.addObject("Part::Cylinder", "Cylinder")
            Cylinder.Radius = 5
            Pipe = self.Doc.addObject("Part::Thickness", "Pipe")
            Pipe.Faces = (Cylinder, ["Face2", "Face3"])
            Pipe.Mode = 1
            Pipe.Value = -1  # negative wall thickness
            Spreadsheet = self.Doc.addObject("Spreadsheet::Sheet", "Spreadsheet")
            Spreadsheet.set("A1", "Pipe OD")
            Spreadsheet.set("B1", "Pipe WT")
            Spreadsheet.set("C1", "Pipe ID")
            Spreadsheet.set("A2", "=2*Cylinder.Radius")
            Spreadsheet.set("B2", "=-Pipe.Value")
            Spreadsheet.set("C2", "=2*(Cylinder.Radius + Pipe.Value)")
            self.Doc.recompute()
            self.assertEqual(Spreadsheet.B2, Units.Quantity("1 mm"))
            self.assertEqual(Spreadsheet.C2, Units.Quantity("8 mm"))
            App.closeDocument("Issue2876")

    def testSubElements(self):
        box = Part.makeBox(1, 1, 1)
        with self.assertRaises(ValueError):
            box.getElement("InvalidName")
        with self.assertRaises(ValueError):
            box.getElement("Face6_abc")
        # getSubTopoShape now catches this before it gets to OCC, so the error changes:
        # with self.assertRaises(Part.OCCError):
        with self.assertRaises(IndexError):
            box.getElement("Face7")

    def tearDown(self):
        # closing doc
        FreeCAD.closeDocument("PartTest")


class PartTestCurveToNurbs(unittest.TestCase):
    def testCircleToNurbs(self):
        mat = Base.Matrix()
        mat.rotateX(1)
        mat.rotateY(1)
        mat.rotateZ(1)

        circle = Part.Circle()
        circle.Radius = 5

        circle.transform(mat)
        nurbs = circle.toNurbs()
        self.assertEqual(circle.value(0), nurbs.value(0))

        arc = circle.trim(0, 2)
        nurbs = arc.toNurbs()
        self.assertEqual(circle.value(0), nurbs.value(0))

        spline = circle.toBSpline()
        self.assertAlmostEqual(circle.value(0).distanceToPoint(spline.value(0)), 0)

    def testEllipseToNurbs(self):
        mat = Base.Matrix()
        mat.rotateX(1)
        mat.rotateY(1)
        mat.rotateZ(1)

        ellipse = Part.Ellipse()
        ellipse.MajorRadius = 5
        ellipse.MinorRadius = 3

        ellipse.transform(mat)
        nurbs = ellipse.toNurbs()
        self.assertEqual(ellipse.value(0), nurbs.value(0))

        arc = ellipse.trim(0, 2)
        nurbs = arc.toNurbs()
        self.assertEqual(ellipse.value(0), nurbs.value(0))

        spline = ellipse.toBSpline()
        self.assertAlmostEqual(ellipse.value(0).distanceToPoint(spline.value(0)), 0)


class PartTestBSplineSurface(unittest.TestCase):
    def testTorusToSpline(self):
        to = Part.Toroid()
        bs = to.toBSpline()
        bs.setUPeriodic()
        bs.setVPeriodic()
        self.assertGreater(len(bs.UKnotSequence), 0)
        self.assertGreater(len(bs.VKnotSequence), 0)

    def testBounds(self):
        to = Part.Toroid()
        bs = to.toBSpline()
        self.assertAlmostEqual(bs.bounds()[1], 2 * math.pi)
        self.assertAlmostEqual(bs.bounds()[3], 2 * math.pi)
        bs.scaleKnotsToBounds(0.0, 1.0, 0.0, 1.0)
        self.assertAlmostEqual(bs.bounds()[1], 1.0)
        self.assertAlmostEqual(bs.bounds()[3], 1.0)


class PartTestNormals(unittest.TestCase):
    def setUp(self):
        self.face = Part.makePlane(1, 1)

    def testFaceNormal(self):
        self.assertEqual(self.face.normalAt(0, 0), Base.Vector(0, 0, 1))
        self.assertEqual(self.face.Surface.normal(0, 0), Base.Vector(0, 0, 1))

    def testReverseOrientation(self):
        self.face.reverse()
        self.assertEqual(self.face.normalAt(0, 0), Base.Vector(0, 0, -1))
        self.assertEqual(self.face.Surface.normal(0, 0), Base.Vector(0, 0, 1))

    def testPlacement(self):
        self.face.reverse()
        self.face.Placement.Rotation.Angle = 1
        self.face.Placement.Rotation.Axis = (1, 1, 1)
        vec = Base.Vector(-0.63905, 0.33259, -0.69353)
        self.assertGreater(self.face.normalAt(0, 0).dot(vec), 0.9999)
        self.assertLess(self.face.Surface.normal(0, 0).dot(vec), -0.9999)

    def tearDown(self):
        pass


class PartTestShapeRotate(unittest.TestCase):
    def testPlacement(self):
        tol = 1e-12

        box = Part.makeBox(1, 1, 1)
        box.Placement.Base = Base.Vector(10, 10, 10)
        box.rotate((0, 0, 0), (0, 0, 1), 90)

        p1 = Base.Placement()
        p1.Base = Base.Vector(10, 10, 10)

        p2 = Base.Placement()
        p2.Rotation.Angle = math.radians(90)
        self.assertTrue(box.Placement.isSame(p2 * p1, tol))

        p3 = p1.copy()
        p3.rotate((0, 0, 0), (0, 0, 1), 90)
        self.assertTrue(p3.isSame(p1 * p2, tol))
        self.assertFalse(box.Placement.isSame(p3, tol))

        p4 = p1.copy()
        p4.rotate((0, 0, 0), (0, 0, 1), 90, True)
        self.assertTrue(p4.isSame(p2 * p1, tol))
        self.assertTrue(box.Placement.isSame(p4, tol))


class PartTestShapePlacementAbsorption(unittest.TestCase):
    """Regression coverage for P4 (doc/mcp-feedback.md): baking a shape to
    global coordinates and assigning it to a Part::Feature with
    Placement=identity was reported as "impossible" -- Part::Feature::
    onChanged() keeps a Shape's TopLoc_Location and the object's Placement
    property mirrored (by design: it lets editing Placement move a shape
    without a recompute), and assigning a Shape absorbs its baked location
    into Placement.

    Empirically confirmed against a real build that this mirroring is NOT
    the actual trap: it is specifically ``TopoShape.transformed()``/``.move()``
    (Location-only, does not bake into the raw B-Rep geometry) that gets
    unwound when Placement is later reset to identity.
    ``TopoShape.transformGeometry()`` bakes the transform into the geometry
    itself and survives an identity Placement reset. This was a genuine,
    costly trap in the originating session (the wrong API was used, costing
    the whole snapshot-workaround approach) -- it is not dismissed as
    "working as intended", but the underlying Shape/Placement coupling
    itself is confirmed consistent and by design.
    """

    def setUp(self):
        self.Doc = FreeCAD.newDocument("PartTestShapePlacementAbsorption")
        self.raw = Part.makeBox(10, 10, 10)
        self.matrix = Base.Matrix()
        self.matrix.move(Base.Vector(5, 0, 0))

    def testTransformedDoesNotSurviveIdentityReset(self):
        """Known trap: .transformed() is a cheap Location-only move, so
        resetting Placement back to identity silently un-does it."""
        solid = self.raw.transformed(self.matrix)
        clean = self.Doc.addObject("Part::Feature", "Clean")
        clean.Shape = solid
        bbox_before = clean.Shape.BoundBox
        self.assertAlmostEqual(bbox_before.XMin, 5.0, places=3)
        self.assertAlmostEqual(bbox_before.XMax, 15.0, places=3)

        clean.Placement = Base.Placement()

        bbox_after = clean.Shape.BoundBox
        self.assertFalse(
            abs(bbox_after.XMin - 5.0) <= 1e-3 and abs(bbox_after.XMax - 15.0) <= 1e-3,
            "clean.Shape unexpectedly stayed at global coordinates after "
            "Placement was reset to identity -- if .transformed() now bakes "
            "geometry, update this test and the P4 status in "
            "doc/freecad_issues_status_check.md",
        )

    def testTransformGeometrySurvivesIdentityReset(self):
        """Working solution: .transformGeometry() bakes the transform into
        the raw B-Rep geometry, so there is no separate TopLoc_Location left
        for Placement to absorb, and it survives an identity reset."""
        solid = self.raw.transformGeometry(self.matrix)
        clean = self.Doc.addObject("Part::Feature", "Clean")
        clean.Shape = solid
        # No absorption at all: Placement is already identity right after assignment.
        self.assertTrue(clean.Placement.isIdentity())

        clean.Placement = Base.Placement()

        bbox_after = clean.Shape.BoundBox
        self.assertAlmostEqual(bbox_after.XMin, 5.0, places=3)
        self.assertAlmostEqual(bbox_after.XMax, 15.0, places=3)

    def tearDown(self):
        FreeCAD.closeDocument("PartTestShapePlacementAbsorption")


class PartTestCircle2D(unittest.TestCase):
    def testValidCircle(self):
        p1 = App.Base.Vector2d(0.01, 0.01)
        p2 = App.Base.Vector2d(0.02, 0.02)
        p3 = App.Base.Vector2d(0.01, -0.01)
        Part.Geom2d.Circle2d.getCircleCenter(p1, p2, p3)

    def testCollinearPoints(self):
        p1 = App.Base.Vector2d(0.01, 0.01)
        p2 = App.Base.Vector2d(0.02, 0.02)
        p3 = App.Base.Vector2d(0.04, 0.0399)
        with self.assertRaises(ValueError):
            Part.Geom2d.Circle2d.getCircleCenter(p1, p2, p3)


class PartTestCone(unittest.TestCase):
    def testderivatives(self):
        def get_dn(surface, u, v):
            pos = surface.value(u, v)
            v10 = surface.getDN(u, v, 1, 0)
            v01 = surface.getDN(u, v, 0, 1)
            v11 = surface.getDN(u, v, 1, 1)
            return (pos, v10, v01, v11)

        cone = Part.Cone()
        cone.SemiAngle = 0.2
        cone.Radius = 2.0

        u, v = (5.0, 5.0)
        vp, v1, v2, v3 = get_dn(cone, u, v)

        shape = cone.toShape(0, 2 * math.pi, 0, 10)
        shape = shape.toNurbs()
        spline = shape.Face1.Surface

        u, v = spline.parameter(vp)
        wp, w1, w2, w3 = get_dn(spline, u, v)

        self.assertAlmostEqual(vp.distanceToPoint(wp), 0)
        self.assertAlmostEqual(v1.getAngle(w1), 0)
        self.assertAlmostEqual(v2.getAngle(w2), 0)
        self.assertAlmostEqual(v3.getAngle(w3), 0)


class PartTestChFi2dAlgos(unittest.TestCase):
    def testChFi2d_FilletAlgo(self):
        v = FreeCAD.Vector
        edge1 = Part.makeLine(v(0, 0, 0), v(0, 10, 0))
        edge2 = Part.makeLine(v(0, 10, 0), v(10, 10, 0))
        wire = Part.Wire([edge1, edge2])
        pln = Part.Plane()

        with self.assertRaises(TypeError):
            alg = Part.ChFi2d.FilletAlgo(pln)

        alg = Part.ChFi2d.FilletAlgo()
        with self.assertRaises(TypeError):
            alg.init()

        print(alg)
        # Test without shape
        with self.assertRaises(Base.CADKernelError):
            alg.perform(1)

        with self.assertRaises(TypeError):
            alg.perform()

        alg = Part.ChFi2d.FilletAlgo(wire, pln)
        alg.init(edge1, edge2, pln)
        alg.init(wire, pln)

        alg = Part.ChFi2d.FilletAlgo(edge1, edge2, pln)
        alg.perform(1.0)

        with self.assertRaises(TypeError):
            alg.numberOfResults()

        with self.assertRaises(TypeError):
            alg.result(1)

        self.assertEqual(alg.numberOfResults(Base.Vector(0, 10, 0)), 1)
        result = alg.result(Base.Vector(0, 10, 0))
        curve = result[0].Curve
        self.assertEqual(type(curve), Part.Circle)
        self.assertEqual(curve.Axis, pln.Axis)
        self.assertEqual(curve.Radius, 1.0)

    def testChFi2d_AnaFilletAlgo(self):
        v = FreeCAD.Vector
        edge1 = Part.makeLine(v(0, 0, 0), v(0, 10, 0))
        edge2 = Part.makeLine(v(0, 10, 0), v(10, 10, 0))
        wire = Part.Wire([edge1, edge2])
        pln = Part.Plane()

        with self.assertRaises(TypeError):
            alg = Part.ChFi2d.AnaFilletAlgo(pln)

        alg = Part.ChFi2d.AnaFilletAlgo()
        with self.assertRaises(TypeError):
            alg.init()

        print(alg)
        # Test without shape
        self.assertFalse(alg.perform(1))

        with self.assertRaises(TypeError):
            alg.perform()

        alg = Part.ChFi2d.AnaFilletAlgo(wire, pln)
        alg.init(edge1, edge2, pln)
        alg.init(wire, pln)

        alg = Part.ChFi2d.AnaFilletAlgo(edge1, edge2, pln)
        alg.perform(1.0)

        with self.assertRaises(TypeError):
            alg.result(1)

        result = alg.result()
        curve = result[0].Curve
        self.assertEqual(type(curve), Part.Circle)
        self.assertEqual(curve.Radius, 1.0)

    def testChFi2d_ChamferAPI(self):
        v = FreeCAD.Vector
        edge1 = Part.makeLine(v(0, 0, 0), v(0, 10, 0))
        edge2 = Part.makeLine(v(0, 10, 0), v(10, 10, 0))
        wire = Part.Wire([edge1, edge2])

        with self.assertRaises(TypeError):
            alg = Part.ChFi2d.ChamferAPI(edge1)

        alg = Part.ChFi2d.ChamferAPI(wire)
        with self.assertRaises(TypeError):
            alg.init()

        print(alg)

        with self.assertRaises(TypeError):
            alg.perform(1)

        alg = Part.ChFi2d.ChamferAPI(wire)
        alg.init(edge1, edge2)
        alg.init(wire)

        alg = Part.ChFi2d.ChamferAPI(edge1, edge2)
        alg.perform()

        with self.assertRaises(TypeError):
            alg.result(1)

        result = alg.result(1.0, 1.0)
        curve = result[0].Curve
        self.assertEqual(type(curve), Part.Line)


class PartTestRuledSurface(unittest.TestCase):
    def setUp(self):
        self.Doc = FreeCAD.newDocument()

    def testRuledSurfaceFromTwoObjects(self):
        line1 = Part.makeLine(FreeCAD.Vector(-70, -30, 0), FreeCAD.Vector(-50, 40, 0))
        line2 = Part.makeLine(FreeCAD.Vector(-40, -30, 0), FreeCAD.Vector(-40, 10, 0))
        plm1 = FreeCAD.Placement()
        plm1.Rotation = FreeCAD.Rotation(0.7071067811865476, 0.0, 0.0, 0.7071067811865475)
        line1.Placement = plm1
        fea1 = self.Doc.addObject("Part::Feature")
        fea2 = self.Doc.addObject("Part::Feature")
        fea1.Shape = line1
        fea2.Shape = line2
        ruled = self.Doc.addObject("Part::RuledSurface")
        ruled.Curve1 = fea1
        ruled.Curve2 = fea2

        self.Doc.recompute()

        same1 = getCoincidentVertexes(fea1.Shape.Vertexes, ruled.Shape.Vertexes)
        same2 = getCoincidentVertexes(fea2.Shape.Vertexes, ruled.Shape.Vertexes)
        self.assertEqual(len(same1), 2)
        self.assertEqual(len(same2), 2)

    def testRuledSurfaceFromTwoObjectsWithSharedVertexs(self):
        """Test reproducing issue #15539"""

        # Arrange
        line = Part.makeLine(FreeCAD.Vector(0, 0, 50), FreeCAD.Vector(0, -50, 0))
        line1 = Part.makeLine(FreeCAD.Vector(0, 0, 50), FreeCAD.Vector(50, 0, 0))
        line2 = Part.makeLine(FreeCAD.Vector(0, 0, 0), FreeCAD.Vector(0, -50, 0))
        line3 = Part.makeLine(FreeCAD.Vector(0, 0, 0), FreeCAD.Vector(50, 0, 0))
        fea = self.Doc.addObject("Part::Feature")
        fea1 = self.Doc.addObject("Part::Feature")
        fea2 = self.Doc.addObject("Part::Feature")
        fea3 = self.Doc.addObject("Part::Feature")
        fea.Shape = line
        fea1.Shape = line1
        fea2.Shape = line2
        fea3.Shape = line3

        # Defining all the surfaces generated by 2 lines with one common vertex
        ruled = self.Doc.addObject("Part::RuledSurface")
        ruled.Curve1 = fea
        ruled.Curve2 = fea1

        ruled1 = self.Doc.addObject("Part::RuledSurface")
        ruled1.Curve1 = fea1
        ruled1.Curve2 = fea3

        ruled2 = self.Doc.addObject("Part::RuledSurface")
        ruled2.Curve1 = fea2
        ruled2.Curve2 = fea3

        ruled3 = self.Doc.addObject("Part::RuledSurface")
        ruled3.Curve1 = fea
        ruled3.Curve2 = fea2

        # Act
        self.Doc.recompute()

        # Assert
        same00 = getCoincidentVertexes(fea.Shape.Vertexes, ruled.Shape.Vertexes)
        same03 = getCoincidentVertexes(fea.Shape.Vertexes, ruled3.Shape.Vertexes)
        same10 = getCoincidentVertexes(fea1.Shape.Vertexes, ruled.Shape.Vertexes)
        same11 = getCoincidentVertexes(fea1.Shape.Vertexes, ruled1.Shape.Vertexes)
        same22 = getCoincidentVertexes(fea2.Shape.Vertexes, ruled2.Shape.Vertexes)
        same23 = getCoincidentVertexes(fea2.Shape.Vertexes, ruled3.Shape.Vertexes)
        same31 = getCoincidentVertexes(fea3.Shape.Vertexes, ruled1.Shape.Vertexes)
        same32 = getCoincidentVertexes(fea3.Shape.Vertexes, ruled2.Shape.Vertexes)

        # BRepFill::Face() seems creating faces with 4 vertexes
        # Therefore, in this case, every face shares 3 vertexes (1 counted twice as coincident) with the lines that generate that face
        self.assertEqual(len(same00), 3)
        self.assertEqual(len(same03), 3)
        self.assertEqual(len(same10), 3)
        self.assertEqual(len(same11), 3)
        self.assertEqual(len(same22), 3)
        self.assertEqual(len(same23), 3)
        self.assertEqual(len(same31), 3)
        self.assertEqual(len(same32), 3)

    def testRuledSurfaceFromOneObject(self):
        if "BUILD_SKETCHER" in FreeCAD.__cmake__:
            sketch = self.Doc.addObject("Sketcher::SketchObject", "Sketch")
            sketch.Placement = FreeCAD.Placement(
                FreeCAD.Vector(0.000000, 0.000000, 0.000000),
                App.Rotation(0.707107, 0.000000, 0.000000, 0.707107),
            )
            sketch.MapMode = "Deactivated"

            sketch.addGeometry(
                Part.LineSegment(
                    App.Vector(-43.475811, 34.364464, 0), App.Vector(-65.860519, -20.078733, 0)
                ),
                False,
            )
            sketch.addGeometry(
                Part.LineSegment(
                    App.Vector(14.004498, 27.390331, 0), App.Vector(33.577049, -27.952749, 0)
                ),
                False,
            )

            ruled = self.Doc.addObject("Part::RuledSurface", "Ruled Surface")
            ruled.Curve1 = (sketch, ["Edge1"])
            ruled.Curve2 = (sketch, ["Edge2"])
            self.Doc.recompute()

            same = getCoincidentVertexes(sketch.Shape.Vertexes, ruled.Shape.Vertexes)
            self.assertEqual(len(same), 4)

    def tearDown(self):
        FreeCAD.closeDocument(self.Doc.Name)


class PartTestShapeFix(unittest.TestCase):
    def testShapeFix_Root(self):
        with self.assertRaises(TypeError):
            Part.ShapeFix.Root([])

        fix = Part.ShapeFix.Root()
        print(fix)

        fix.Precision = 0.0
        self.assertEqual(fix.Precision, 0.0)

        fix.MinTolerance = 0.0
        self.assertEqual(fix.MinTolerance, 0.0)

        fix.MaxTolerance = 0.5
        self.assertEqual(fix.MaxTolerance, 0.5)

        self.assertEqual(fix.limitTolerance(0.25), 0.25)

    def testShapeFix_Shape(self):
        surface = Part.Plane()
        face = surface.toShape(-1, 1, -1, 1)

        with self.assertRaises(TypeError):
            Part.ShapeFix.Shape([])

        fix = Part.ShapeFix.Shape(face)
        fix.init(face)
        print(fix)
        fix.shape()
        fix.fixSolidTool()
        fix.fixShellTool()
        fix.fixFaceTool()
        fix.fixWireTool()
        fix.fixEdgeTool()

        fix.FixSolidMode = True
        self.assertEqual(fix.FixSolidMode, True)

        fix.FixFreeShellMode = True
        self.assertEqual(fix.FixFreeShellMode, True)

        fix.FixFreeFaceMode = True
        self.assertEqual(fix.FixFreeFaceMode, True)

        fix.FixFreeWireMode = True
        self.assertEqual(fix.FixFreeWireMode, True)

        fix.FixSameParameterMode = True
        self.assertEqual(fix.FixSameParameterMode, True)

        fix.FixVertexPositionMode = True
        self.assertEqual(fix.FixVertexPositionMode, True)

        fix.FixVertexTolMode = True
        self.assertEqual(fix.FixVertexTolMode, True)

        fix.perform()

    def testShapeFix_Edge(self):
        surface = Part.Plane()
        face = surface.toShape(-1, 1, -1, 1)

        with self.assertRaises(TypeError):
            Part.ShapeFix.Edge([])

        wirefix = Part.ShapeFix.Wire(face.OuterWire, face, 1e-7)
        fix = wirefix.fixEdgeTool()
        print(fix)

        fix.fixRemovePCurve(face.Edge1, face)
        fix.fixRemovePCurve(face.Edge1, face.Surface, face.Placement)
        with self.assertRaises(TypeError):
            fix.fixRemovePCurve(face)

        fix.fixRemoveCurve3d(face.Edge1)
        fix.fixAddCurve3d(face.Edge1)

        fix.fixAddPCurve(face.Edge1, face, False)
        fix.fixAddPCurve(face.Edge1, face.Surface, face.Placement, False)
        with self.assertRaises(TypeError):
            fix.fixAddPCurve(face)

        fix.fixVertexTolerance(face.Edge1)
        fix.fixVertexTolerance(face.Edge1, face)

        fix.fixReversed2d(face.Edge1, face)
        fix.fixReversed2d(face.Edge1, face.Surface, face.Placement)
        with self.assertRaises(TypeError):
            fix.fixReversed2d(face)

        fix.fixSameParameter(face.Edge1)
        fix.fixSameParameter(face.Edge1, face)
        with self.assertRaises(TypeError):
            fix.fixSameParameter(face)

    def testShapeFix_Face(self):
        surface = Part.Plane()
        face = surface.toShape(-1, 1, -1, 1)

        Part.ShapeFix.Face()
        Part.ShapeFix.Face(surface, 0.00001, True)
        with self.assertRaises(TypeError):
            Part.ShapeFix.Face([])

        fix = Part.ShapeFix.Face(face)
        print(fix)

        fix.fixOrientation()
        fix.fixAddNaturalBound()
        fix.fixMissingSeam()
        fix.fixSmallAreaWire(True)
        fix.fixLoopWire()
        fix.fixIntersectingWires()
        fix.fixWiresTwoCoincidentEdges()
        fix.fixPeriodicDegenerated()
        fix.perform()

        fix.add(face.OuterWire)
        current = fix.face()
        result = fix.result()
        fix.fixWireTool()

        fix.FixWireMode = True
        self.assertEqual(fix.FixWireMode, True)

        fix.FixOrientationMode = True
        self.assertEqual(fix.FixOrientationMode, True)

        fix.FixAddNaturalBoundMode = True
        self.assertEqual(fix.FixAddNaturalBoundMode, True)

        fix.FixMissingSeamMode = True
        self.assertEqual(fix.FixMissingSeamMode, True)

        fix.FixSmallAreaWireMode = True
        self.assertEqual(fix.FixSmallAreaWireMode, True)

        fix.RemoveSmallAreaFaceMode = True
        self.assertEqual(fix.RemoveSmallAreaFaceMode, True)

        fix.FixIntersectingWiresMode = True
        self.assertEqual(fix.FixIntersectingWiresMode, True)

        fix.FixLoopWiresMode = True
        self.assertEqual(fix.FixLoopWiresMode, True)

        fix.FixSplitFaceMode = True
        self.assertEqual(fix.FixSplitFaceMode, True)

        fix.AutoCorrectPrecisionMode = True
        self.assertEqual(fix.AutoCorrectPrecisionMode, True)

        fix.FixPeriodicDegeneratedMode = True
        self.assertEqual(fix.FixPeriodicDegeneratedMode, True)

        fix.clearModes()

    def testShapeFix_FaceSurfaceWireHappyPath(self):
        surface = Part.Plane()
        wire = surface.toShape(-1, 1, -1, 1).OuterWire
        fix = Part.ShapeFix.Face(surface, 1e-7, True)
        fix.add(wire)
        fix.perform()
        self.assertTrue(fix.face().isValid())
        self.assertTrue(Part.Face(surface, wire).isValid())

    def testFaceInconsistentSurfaceWireIsHarmless(self):
        plane = Part.Plane()
        wire = plane.toShape(-1, 1, -1, 1).OuterWire
        wire.translate(FreeCAD.Vector(0, 0, 5))
        cylinder = Part.Cylinder()
        cylinder.Radius = 2
        reversedWire = cylinder.toShape(0, 2 * math.pi, -1, 1).OuterWire
        reversedWire.reverse()
        for surface, boundary in ((plane, wire), (cylinder, reversedWire)):
            with self.subTest(surface=surface):
                try:
                    face = Part.Face(surface, boundary)
                except (Part.OCCError, RuntimeError, ValueError):
                    pass
                else:
                    self.assertIsInstance(face, Part.Face)
                    # Validity checking must also remain safe for an inconsistent face.
                    self.assertIsInstance(face.isValid(), bool)
                try:
                    fix = Part.ShapeFix.Face(surface, 1e-7, True)
                    fix.add(boundary)
                    fix.perform()
                    face = fix.face()
                except (Part.OCCError, RuntimeError, ValueError):
                    pass
                else:
                    self.assertIsInstance(face, Part.Shape)
                    self.assertIsInstance(face.isValid(), bool)
        self.assertTrue(Part.Face(plane, plane.toShape(-1, 1, -1, 1).OuterWire).isValid())

    def testShapeFix_FaceOperationsWithoutSurfaceAreRejected(self):
        for method, args in (
                ("perform", ()), ("fixOrientation", ()), ("fixAddNaturalBound", ()),
                ("fixMissingSeam", ()), ("fixSmallAreaWire", (False,)),
                ("fixLoopWire", ()), ("fixIntersectingWires", ()),
                ("fixWiresTwoCoincidentEdges", ()), ("fixPeriodicDegenerated", ())):
            with self.subTest(method=method):
                fix = Part.ShapeFix.Face()
                with self.assertRaises(ValueError):
                    getattr(fix, method)(*args)
                fix.init(Part.Plane().toShape(-1, 1, -1, 1))
                fix.perform()
                self.assertTrue(fix.face().isValid())

    def testShapeFix_FaceNullIsRejected(self):
        with self.assertRaises(ValueError):
            Part.ShapeFix.Face(Part.Face())

    def testShapeFix_FaceInitNullIsRejected(self):
        surface = Part.Plane()
        face = surface.toShape(-1, 1, -1, 1)
        fix = Part.ShapeFix.Face(face)
        with self.assertRaises(ValueError):
            fix.init(Part.Face())
        fix.perform()
        self.assertTrue(fix.face().isValid())

    def testShapeFix_FaceNullWireIsRejectedAndRecovers(self):
        face = Part.Plane().toShape(-1, 1, -1, 1)
        fix = Part.ShapeFix.Face(face)
        with self.assertRaisesRegex(ValueError, "non-null wire"):
            fix.add(Part.Wire())
        fix.perform()
        self.assertTrue(fix.face().isValid())

    def testShapeFix_FaceAddWithoutSurfaceIsRejected(self):
        fix = Part.ShapeFix.Face()
        wire = Part.makePolygon([(0, 0, 0), (1, 0, 0), (1, 1, 0), (0, 0, 0)])
        with self.assertRaises(ValueError):
            fix.add(wire)

    def testShapeFix_Shell(self):
        surface = Part.Plane()
        face = surface.toShape(-1, 1, -1, 1)
        shell = Part.Shell([face])

        Part.ShapeFix.Shell()
        with self.assertRaises(TypeError):
            Part.ShapeFix.Face([])

        fix = Part.ShapeFix.Shell(shell)
        fix.init(shell)
        print(fix)
        fix.perform()
        fix.shell()
        fix.shape()
        fix.fixFaceTool()

        fix.setNonManifoldFlag(True)
        fix.fixFaceOrientation(shell)

        self.assertEqual(len(fix.errorFaces().Faces), 0)

        self.assertEqual(fix.numberOfShells(), 1)

        fix.FixFaceMode = True
        self.assertEqual(fix.FixFaceMode, True)

        fix.FixOrientationMode = True
        self.assertEqual(fix.FixOrientationMode, True)

    def testShapeFix_Solid(self):
        box = Part.makeBox(1, 1, 1)
        with self.assertRaises(TypeError):
            Part.ShapeFix.Solid([])

        fix = Part.ShapeFix.Solid()
        fix.init(box)
        print(fix)

        fix.perform()
        fix.solid()
        fix.shape()
        fix.fixShellTool()
        fix.solidFromShell(box.Shells[0])

        fix.FixShellMode = True
        self.assertEqual(fix.FixShellMode, True)

        fix.FixShellOrientationMode = True
        self.assertEqual(fix.FixShellOrientationMode, True)

        fix.CreateOpenSolidMode = True
        self.assertEqual(fix.CreateOpenSolidMode, True)

    def testShapeFix_Wire(self):
        with self.assertRaises(TypeError):
            Part.ShapeFix.Wire([])

        surface = Part.Plane()
        face = surface.toShape(-1, 1, -1, 1)
        Part.ShapeFix.Wire(face.OuterWire, face, 1e-7)
        fix = Part.ShapeFix.Wire()
        fix.init(face.OuterWire, face, 1e-7)
        fix.load(face.OuterWire)
        fix.setSurface(surface)
        fix.setSurface(surface, face.Placement)
        fix.setFace(face)
        fix.setMaxTailAngle(math.pi)
        fix.setMaxTailWidth(10.0)
        fix.fixEdgeTool()

        self.assertEqual(fix.isLoaded(), True)
        self.assertEqual(fix.isReady(), True)
        self.assertEqual(fix.numberOfEdges(), 4)

        print(fix)
        fix.clearModes()
        fix.clearStatuses()

        fix.wire()
        fix.wireAPIMake()
        fix.face()

        fix.ModifyTopologyMode = True
        self.assertEqual(fix.ModifyTopologyMode, True)

        fix.ModifyGeometryMode = True
        self.assertEqual(fix.ModifyGeometryMode, True)

        fix.ModifyRemoveLoopMode = True
        self.assertEqual(fix.ModifyRemoveLoopMode, True)

        fix.ClosedWireMode = True
        self.assertEqual(fix.ClosedWireMode, True)

        fix.PreferencePCurveMode = True
        self.assertEqual(fix.PreferencePCurveMode, True)

        fix.FixGapsByRangesMode = True
        self.assertEqual(fix.FixGapsByRangesMode, True)

        fix.FixReorderMode = True
        self.assertEqual(fix.FixReorderMode, True)

        fix.FixSmallMode = True
        self.assertEqual(fix.FixSmallMode, True)

        fix.FixConnectedMode = True
        self.assertEqual(fix.FixConnectedMode, True)

        fix.FixEdgeCurvesMode = True
        self.assertEqual(fix.FixEdgeCurvesMode, True)

        fix.FixDegeneratedMode = True
        self.assertEqual(fix.FixDegeneratedMode, True)

        fix.FixSelfIntersectionMode = True
        self.assertEqual(fix.FixSelfIntersectionMode, True)

        fix.FixLackingMode = True
        self.assertEqual(fix.FixLackingMode, True)

        fix.FixGaps3dMode = True
        self.assertEqual(fix.FixGaps3dMode, True)

        fix.FixGaps2dMode = True
        self.assertEqual(fix.FixGaps2dMode, True)

        fix.FixReversed2dMode = True
        self.assertEqual(fix.FixReversed2dMode, True)

        fix.FixRemovePCurveMode = True
        self.assertEqual(fix.FixRemovePCurveMode, True)

        fix.FixAddPCurveMode = True
        self.assertEqual(fix.FixAddPCurveMode, True)

        fix.FixRemoveCurve3dMode = True
        self.assertEqual(fix.FixRemoveCurve3dMode, True)

        fix.FixAddCurve3dMode = True
        self.assertEqual(fix.FixAddCurve3dMode, True)

        fix.FixSeamMode = True
        self.assertEqual(fix.FixSeamMode, True)

        fix.FixShiftedMode = True
        self.assertEqual(fix.FixShiftedMode, True)

        fix.FixSameParameterMode = True
        self.assertEqual(fix.FixSameParameterMode, True)

        fix.FixVertexToleranceMode = True
        self.assertEqual(fix.FixVertexToleranceMode, True)

        fix.FixNotchedEdgesMode = True
        self.assertEqual(fix.FixNotchedEdgesMode, True)

        fix.FixSelfIntersectingEdgeMode = True
        self.assertEqual(fix.FixSelfIntersectingEdgeMode, True)

        fix.FixIntersectingEdgesMode = True
        self.assertEqual(fix.FixIntersectingEdgesMode, True)

        fix.FixNonAdjacentIntersectingEdgesMode = True
        self.assertEqual(fix.FixNonAdjacentIntersectingEdgesMode, True)

        fix.FixTailMode = True
        self.assertEqual(fix.FixTailMode, True)

        fix.perform()
        fix.fixReorder()
        fix.fixSmall(True)
        fix.fixSmall(1, True, 1e-7)
        fix.fixConnected()
        fix.fixConnected(1, True)
        fix.fixEdgeCurves()
        fix.fixDegenerated()
        fix.fixDegenerated(1)
        fix.fixSelfIntersection()
        fix.fixLacking()
        fix.fixLacking(1, False)
        fix.fixClosed()
        fix.fixGaps3d()
        fix.fixGaps2d()
        fix.fixSeam(1)
        fix.fixShifted()
        fix.fixNotchedEdges()
        fix.fixGap3d(1, False)
        fix.fixGap2d(1, False)
        fix.fixTails()

    def _run_shape_fix_wire_child(self, directory, name, body):
        import json
        import os
        import re
        import subprocess
        import sys

        script = (
            "import json, math, Part\n"
            "try:\n"
            + "\n".join("    " + line for line in body.splitlines())
            + "\nexcept BaseException as exc:\n"
            "    payload = {'ok': False, 'exc_type': type(exc).__name__, 'exc_msg': str(exc)}\n"
            "else:\n"
            "    payload = {'ok': True, 'value': result}\n"
            "print('SHAPEFIX_WIRE_RESULT=' + json.dumps(payload, default=repr))\n"
        )
        executable_name = "FreeCADCmd.exe" if sys.platform.startswith("win") else "FreeCADCmd"
        candidates = [
            os.path.join(FreeCAD.getHomePath(), "bin", executable_name),
            os.path.join(os.path.dirname(sys.executable), executable_name),
            os.path.join(FreeCAD.getHomePath(), "bin", executable_name.lower()),
        ]
        executable = next((path for path in candidates if os.path.isfile(path)), candidates[0])
        script_path = os.path.join(directory, f"{name}.py")
        with open(script_path, "w", encoding="utf-8") as handle:
            handle.write(script)
        home = os.path.join(directory, f"home_{name}")
        os.makedirs(home, exist_ok=True)
        env = dict(os.environ, FREECAD_USER_HOME=home)
        proc = subprocess.run(
            [executable, script_path],
            env=env,
            text=True,
            capture_output=True,
            timeout=60,
            check=False,
        )
        self.assertEqual(
            proc.returncode,
            0,
            f"Child exited with code {proc.returncode}:\n{proc.stdout}{proc.stderr}",
        )
        match = re.search(r"SHAPEFIX_WIRE_RESULT=(\{[^\n]*\})", proc.stdout)
        self.assertIsNotNone(match, proc.stdout + proc.stderr)
        return json.loads(match.group(1))

    def testShapeFix_WireEmptyToolMethods(self):
        import os
        import tempfile

        expect_no_wire = ("error", "ValueError", "no wire is loaded")
        cases = (
            ("wire", "fix = Part.ShapeFix.Wire()\nresult = fix.wire()", expect_no_wire),
            (
                "wireAPIMake",
                "fix = Part.ShapeFix.Wire()\nresult = fix.wireAPIMake()",
                expect_no_wire,
            ),
            ("fixGap3d_false", "result = Part.ShapeFix.Wire().fixGap3d(1, False)", ("ok", False)),
            ("fixGap3d_true", "result = Part.ShapeFix.Wire().fixGap3d(1, True)", ("ok", False)),
            ("perform", "result = Part.ShapeFix.Wire().perform()", ("ok", False)),
            ("isLoaded", "result = Part.ShapeFix.Wire().isLoaded()", ("ok", False)),
            ("isReady", "result = Part.ShapeFix.Wire().isReady()", ("ok", False)),
            ("numberOfEdges", "result = Part.ShapeFix.Wire().numberOfEdges()", ("ok", 0)),
            ("face", "result = Part.ShapeFix.Wire().face().isNull()", ("ok", True)),
            (
                "fixEdgeTool",
                "result = isinstance(Part.ShapeFix.Wire().fixEdgeTool(), Part.ShapeFix.Edge)",
                ("ok", True),
            ),
            ("clearModes", "result = Part.ShapeFix.Wire().clearModes() is None", ("ok", True)),
            (
                "clearStatuses",
                "result = Part.ShapeFix.Wire().clearStatuses() is None",
                ("ok", True),
            ),
            (
                "setMaxTailAngle",
                "result = Part.ShapeFix.Wire().setMaxTailAngle(math.pi) is None",
                ("ok", True),
            ),
            (
                "setMaxTailWidth",
                "result = Part.ShapeFix.Wire().setMaxTailWidth(1.0) is None",
                ("ok", True),
            ),
            (
                "setFace",
                "face = Part.Plane().toShape(-1, 1, -1, 1)\n"
                "fix = Part.ShapeFix.Wire()\n"
                "fix.setFace(face)\n"
                "result = [fix.isLoaded(), fix.isReady()]",
                ("ok", [False, False]),
            ),
            (
                "setSurface",
                "fix = Part.ShapeFix.Wire()\n"
                "fix.setSurface(Part.Plane())\n"
                "result = [fix.isLoaded(), fix.isReady()]",
                ("ok", [False, False]),
            ),
            (
                "load_empty",
                "fix = Part.ShapeFix.Wire()\n"
                "fix.load(Part.Wire())\n"
                "result = [fix.isLoaded(), fix.numberOfEdges()]",
                ("ok", [False, 0]),
            ),
            (
                "init_empty",
                "face = Part.Plane().toShape(-1, 1, -1, 1)\n"
                "fix = Part.ShapeFix.Wire()\n"
                "fix.init(Part.Wire(), face, 1e-7)\n"
                "result = [fix.isLoaded(), fix.numberOfEdges()]",
                ("ok", [False, 0]),
            ),
            ("fixReorder", "result = Part.ShapeFix.Wire().fixReorder()", ("ok", False)),
            ("fixSmall_all", "result = Part.ShapeFix.Wire().fixSmall(True)", ("ok", 0)),
            (
                "fixSmall_index",
                "result = Part.ShapeFix.Wire().fixSmall(1, True, 1e-7)",
                ("ok", False),
            ),
            ("fixConnected_all", "result = Part.ShapeFix.Wire().fixConnected()", ("ok", False)),
            (
                "fixConnected_index",
                "result = Part.ShapeFix.Wire().fixConnected(1, 1e-7)",
                ("ok", False),
            ),
            ("fixEdgeCurves", "result = Part.ShapeFix.Wire().fixEdgeCurves()", ("ok", False)),
            ("fixDegenerated_all", "result = Part.ShapeFix.Wire().fixDegenerated()", ("ok", False)),
            (
                "fixDegenerated_index",
                "result = Part.ShapeFix.Wire().fixDegenerated(1)",
                ("ok", False),
            ),
            (
                "fixSelfIntersection",
                "result = Part.ShapeFix.Wire().fixSelfIntersection()",
                ("ok", False),
            ),
            ("fixLacking_all", "result = Part.ShapeFix.Wire().fixLacking()", ("ok", False)),
            (
                "fixLacking_index",
                "result = Part.ShapeFix.Wire().fixLacking(1, False)",
                ("ok", False),
            ),
            ("fixClosed", "result = Part.ShapeFix.Wire().fixClosed()", ("ok", False)),
            ("fixGaps3d", "result = Part.ShapeFix.Wire().fixGaps3d()", ("ok", False)),
            ("fixGaps2d", "result = Part.ShapeFix.Wire().fixGaps2d()", ("ok", False)),
            ("fixGap2d", "result = Part.ShapeFix.Wire().fixGap2d(1, False)", ("ok", False)),
            ("fixSeam", "result = Part.ShapeFix.Wire().fixSeam(1)", ("ok", False)),
            ("fixShifted", "result = Part.ShapeFix.Wire().fixShifted()", ("ok", False)),
            ("fixNotchedEdges", "result = Part.ShapeFix.Wire().fixNotchedEdges()", ("ok", False)),
            ("fixTails", "result = Part.ShapeFix.Wire().fixTails()", ("ok", False)),
            (
                "limitTolerance",
                "result = isinstance(Part.ShapeFix.Wire().limitTolerance(0.25), float)",
                ("ok", True),
            ),
        )
        with tempfile.TemporaryDirectory(dir=os.environ.get("FREECAD_USER_HOME")) as directory:
            for name, body, expected in cases:
                with self.subTest(method=name):
                    payload = self._run_shape_fix_wire_child(directory, name, body)
                    if expected[0] == "error":
                        self.assertFalse(payload["ok"], payload)
                        self.assertEqual(payload["exc_type"], expected[1], payload)
                        self.assertIn(expected[2], payload["exc_msg"].lower(), payload)
                    else:
                        self.assertTrue(payload["ok"], payload)
                        self.assertEqual(payload["value"], expected[1], payload)

    def testShapeFix_WireUnloadedPathsAndRecovery(self):
        import os
        import tempfile

        states = (
            ("shape_fixWireTool", "fix = Part.ShapeFix.Shape().fixWireTool()"),
            ("face_fixWireTool", "fix = Part.ShapeFix.Face().fixWireTool()"),
            (
                "setFace_only",
                "fix = Part.ShapeFix.Wire()\nfix.setFace(Part.Plane().toShape(-1, 1, -1, 1))",
            ),
            ("setSurface_only", "fix = Part.ShapeFix.Wire()\nfix.setSurface(Part.Plane())"),
            ("load_empty_wire", "fix = Part.ShapeFix.Wire()\nfix.load(Part.Wire())"),
        )
        checks = (
            ("wire", "result = fix.wire()", ("error", "ValueError", "no wire is loaded")),
            (
                "wireAPIMake",
                "result = fix.wireAPIMake()",
                ("error", "ValueError", "no wire is loaded"),
            ),
            ("fixGap3d", "result = fix.fixGap3d(1, False)", ("ok", False)),
        )
        with tempfile.TemporaryDirectory(dir=os.environ.get("FREECAD_USER_HOME")) as directory:
            for state_name, setup in states:
                for method_name, call, expected in checks:
                    case_name = f"{state_name}_{method_name}"
                    with self.subTest(state=state_name, method=method_name):
                        payload = self._run_shape_fix_wire_child(
                            directory, case_name, setup + "\n" + call
                        )
                        if expected[0] == "error":
                            self.assertFalse(payload["ok"], payload)
                            self.assertEqual(payload["exc_type"], expected[1], payload)
                            self.assertIn(expected[2], payload["exc_msg"].lower(), payload)
                        else:
                            self.assertTrue(payload["ok"], payload)
                            self.assertEqual(payload["value"], expected[1], payload)

            with self.subTest(state="recovery"):
                body = (
                    "fix = Part.ShapeFix.Wire()\n"
                    "errors = []\n"
                    "for accessor in ('wire', 'wireAPIMake'):\n"
                    "    try:\n"
                    "        getattr(fix, accessor)()\n"
                    "    except ValueError as err:\n"
                    "        errors.append(str(err).lower())\n"
                    "gap_empty = fix.fixGap3d(1, False)\n"
                    "wire = Part.Plane().toShape(-1, 1, -1, 1).OuterWire\n"
                    "fix.load(wire)\n"
                    "result = [\n"
                    "    len(errors) == 2 and all('no wire is loaded' in msg for msg in errors),\n"
                    "    gap_empty,\n"
                    "    fix.isLoaded(),\n"
                    "    fix.wire().isValid(),\n"
                    "    fix.wireAPIMake().isValid(),\n"
                    "    isinstance(fix.fixGap3d(1, False), bool),\n"
                    "]"
                )
                payload = self._run_shape_fix_wire_child(directory, "recovery", body)
                self.assertTrue(payload["ok"], payload)
                self.assertEqual(payload["value"], [True, False, True, True, True, True], payload)


class PartBOPTestContainer(unittest.TestCase):
    def setUp(self):
        self.Doc = FreeCAD.newDocument()

    def testMakeFuse(self):
        box = self.Doc.addObject("Part::Box", "Box")
        cyl = self.Doc.addObject("Part::Cylinder", "Cylinder")
        part = self.Doc.addObject("App::Part", "Part")
        part.addObject(box)
        part.addObject(cyl)
        from BOPTools import BOPFeatures

        bp = BOPFeatures.BOPFeatures(self.Doc)
        fuse = bp.make_multi_fuse([cyl.Name, box.Name])
        self.assertEqual(part, fuse.getParent())

    def testMakeCut(self):
        box = self.Doc.addObject("Part::Box", "Box")
        cyl = self.Doc.addObject("Part::Cylinder", "Cylinder")
        part = self.Doc.addObject("App::Part", "Part")
        part.addObject(box)
        part.addObject(cyl)
        from BOPTools import BOPFeatures

        bp = BOPFeatures.BOPFeatures(self.Doc)
        fuse = bp.make_cut([cyl.Name, box.Name])
        self.assertEqual(part, fuse.getParent())

    def testMakeCommon(self):
        box = self.Doc.addObject("Part::Box", "Box")
        cyl = self.Doc.addObject("Part::Cylinder", "Cylinder")
        part = self.Doc.addObject("App::Part", "Part")
        part.addObject(box)
        part.addObject(cyl)
        from BOPTools import BOPFeatures

        bp = BOPFeatures.BOPFeatures(self.Doc)
        fuse = bp.make_multi_common([cyl.Name, box.Name])
        self.assertEqual(part, fuse.getParent())

    def testMakeCutWithBodyBaseFeature(self):
        # An object used as a PartDesign Body's BaseFeature reports the Body
        # as its parent, but the Body neither lists it in Group nor accepts
        # Part features. The boolean must not try to move anything into it.
        box = self.Doc.addObject("Part::Box", "Box")
        cyl = self.Doc.addObject("Part::Cylinder", "Cylinder")
        body = self.Doc.addObject("PartDesign::Body", "Body")
        body.BaseFeature = box
        self.Doc.recompute()
        from BOPTools import BOPFeatures

        bp = BOPFeatures.BOPFeatures(self.Doc)
        cut = bp.make_cut([cyl.Name, box.Name])
        self.assertIsNone(cut.getParent())
        self.assertEqual(box, body.BaseFeature)

    def testMakeCutWithBodyBaseFeatureAndGroup(self):
        box = self.Doc.addObject("Part::Box", "Box")
        cyl = self.Doc.addObject("Part::Cylinder", "Cylinder")
        part = self.Doc.addObject("App::Part", "Part")
        part.addObject(box)
        body = self.Doc.addObject("PartDesign::Body", "Body")
        body.BaseFeature = cyl
        self.Doc.recompute()
        from BOPTools import BOPFeatures

        bp = BOPFeatures.BOPFeatures(self.Doc)
        cut = bp.make_cut([box.Name, cyl.Name])
        self.assertEqual(part, cut.getParent())
        self.assertEqual(cyl, body.BaseFeature)

    def testMakeCutWithBaseFeatureInPart(self):
        # The input is held by an App::Part and is also a Body's BaseFeature.
        # getParent() may return the Body (first in InList), but the result
        # must go into the Part, the group that actually holds the input.
        box = self.Doc.addObject("Part::Box", "Box")
        cyl = self.Doc.addObject("Part::Cylinder", "Cylinder")
        body = self.Doc.addObject("PartDesign::Body", "Body")
        body.BaseFeature = box
        self.Doc.recompute()
        part = self.Doc.addObject("App::Part", "Part")
        part.addObject(box)
        self.Doc.recompute()
        from BOPTools import BOPFeatures

        bp = BOPFeatures.BOPFeatures(self.Doc)
        cut = bp.make_cut([box.Name, cyl.Name])
        self.assertEqual(part, cut.getParent())
        self.assertEqual(box, body.BaseFeature)

    def tearDown(self):
        FreeCAD.closeDocument(self.Doc.Name)


class BSplineCurve2d(unittest.TestCase):
    def setUp(self):
        vec2 = FreeCAD.Base.Vector2d
        self.pts = [vec2(0, 0), vec2(1, 0)]
        self.bs = Part.Geom2d.BSplineCurve2d()

    def testInterpolate(self):
        self.bs.interpolate(Points=self.pts)

    def testApproximate(self):
        self.bs.approximate(Points=self.pts)


class GeometryCurve(unittest.TestCase):
    def testProject(self):
        line = Part.Line()
        line.projectPoint(FreeCAD.Vector())


class EmptyEdge(unittest.TestCase):
    def testParameterByLength(self):
        with self.assertRaises(ValueError):
            edge = Part.Edge()
            edge.getParameterByLength(0)

    def testValueAt(self):
        with self.assertRaises(ValueError):
            edge = Part.Edge()
            edge.valueAt(0)

    def testParameters(self):
        with self.assertRaises(ValueError):
            edge = Part.Edge()
            face = Part.Face()
            edge.parameters(face)

    def testParameterAt(self):
        with self.assertRaises(ValueError):
            edge = Part.Edge()
            vertex = Part.Vertex(0, 0, 0)
            edge.parameterAt(vertex)

    def testTangentAt(self):
        with self.assertRaises(ValueError):
            edge = Part.Edge()
            edge.tangentAt(0)

    def testCurvatureAt(self):
        with self.assertRaises(ValueError):
            edge = Part.Edge()
            edge.curvatureAt(0)

    def testCenterOfCurvatureAt(self):
        with self.assertRaises(ValueError):
            edge = Part.Edge()
            edge.centerOfCurvatureAt(0)

    def testDerivative1At(self):
        with self.assertRaises(ValueError):
            edge = Part.Edge()
            edge.derivative1At(0)

    def testDerivative2At(self):
        with self.assertRaises(ValueError):
            edge = Part.Edge()
            edge.derivative2At(0)

    def testDerivative3At(self):
        with self.assertRaises(ValueError):
            edge = Part.Edge()
            edge.derivative3At(0)

    def testNormalAt(self):
        with self.assertRaises(ValueError):
            edge = Part.Edge()
            edge.normalAt(0)

    def testFirstVertex(self):
        with self.assertRaises(ValueError):
            edge = Part.Edge()
            edge.firstVertex()

    def testLastVertex(self):
        with self.assertRaises(ValueError):
            edge = Part.Edge()
            edge.lastVertex()

    def testGetTolerance(self):
        with self.assertRaises(ValueError):
            edge = Part.Edge()
            edge.Tolerance

    def testSetTolerance(self):
        with self.assertRaises(ValueError):
            edge = Part.Edge()
            edge.Tolerance = 0.01

    def testLength(self):
        with self.assertRaises(ValueError):
            edge = Part.Edge()
            edge.Length

    def testCurve(self):
        with self.assertRaises(ValueError):
            edge = Part.Edge()
            edge.Curve

    def testParameterRange(self):
        with self.assertRaises(ValueError):
            edge = Part.Edge()
            edge.ParameterRange

    def testFirstParameter(self):
        with self.assertRaises(ValueError):
            edge = Part.Edge()
            edge.FirstParameter

    def testLastParameter(self):
        with self.assertRaises(ValueError):
            edge = Part.Edge()
            edge.LastParameter


class EmptyFace(unittest.TestCase):
    def testMakeOffset(self):
        with self.assertRaises(ValueError):
            face = Part.Face()
            face.makeOffset(1)

    def testValueAt(self):
        with self.assertRaises(ValueError):
            face = Part.Face()
            face.valueAt(0, 0)

    def testNormalAt(self):
        with self.assertRaises(ValueError):
            face = Part.Face()
            face.normalAt(0, 0)

    def testTangentAt(self):
        with self.assertRaises(ValueError):
            face = Part.Face()
            face.tangentAt(0, 0)

    def testCurvatureAt(self):
        with self.assertRaises(ValueError):
            face = Part.Face()
            face.curvatureAt(0, 0)

    def testDerivative1At(self):
        with self.assertRaises(ValueError):
            face = Part.Face()
            face.derivative1At(0, 0)

    def testDerivative2At(self):
        with self.assertRaises(ValueError):
            face = Part.Face()
            face.derivative2At(0, 0)

    def testCutHoles(self):
        with self.assertRaises(ValueError):
            face = Part.Face()
            circle = Part.Circle()
            wire = Part.Wire(Part.Edge(circle))
            face.cutHoles([wire])

    def testUVNodes(self):
        with self.assertRaises(ValueError):
            face = Part.Face()
            face.getUVNodes()

    def testGetTolerance(self):
        with self.assertRaises(ValueError):
            face = Part.Face()
            face.Tolerance

    def testSetTolerance(self):
        with self.assertRaises(ValueError):
            face = Part.Face()
            face.Tolerance = 0.01

    def testParameterRange(self):
        with self.assertRaises(ValueError):
            face = Part.Face()
            face.ParameterRange


class PartExtrusionTests(unittest.TestCase):

    def setUp(self):
        self.Doc = FreeCAD.newDocument("PartExtrusionTest")

    def _make_face_with_hole(self):
        """Create a 10x10 face with a 6x6 centered hole."""
        outer = Part.makePolygon(
            [
                Base.Vector(-5, -5, 0),
                Base.Vector(5, -5, 0),
                Base.Vector(5, 5, 0),
                Base.Vector(-5, 5, 0),
                Base.Vector(-5, -5, 0),
            ]
        )
        inner = Part.makePolygon(
            [
                Base.Vector(-3, -3, 0),
                Base.Vector(3, -3, 0),
                Base.Vector(3, 3, 0),
                Base.Vector(-3, 3, 0),
                Base.Vector(-3, -3, 0),
            ]
        )
        return Part.makeFace([outer, inner], "Part::FaceMakerBullseye")

    @staticmethod
    def _frustum_volume(height, bottom_area, top_area):
        """Volume of a frustum: h/3 * (A1 + A2 + sqrt(A1*A2))."""
        return height / 3 * (bottom_area + top_area + math.sqrt(bottom_area * top_area))

    def testExtrudeTaperInverted(self):
        """With Inverted taper (Part::Extrusion default), the outer grows
        while the hole shrinks."""
        base_feature = self.Doc.addObject("Part::Feature", "Base")
        base_feature.Shape = self._make_face_with_hole()
        extrusion = self.Doc.addObject("Part::Extrusion", "Extrude")
        extrusion.Base = base_feature
        extrusion.LengthFwd = 10
        extrusion.Solid = True
        extrusion.TaperAngle = 10
        self.Doc.recompute()

        self.assertTrue(extrusion.Shape.isValid())
        offset = 10 * math.tan(math.radians(10))
        outer = self._frustum_volume(10, 10 * 10, (10 + 2 * offset) * (10 + 2 * offset))
        hole = self._frustum_volume(10, 6 * 6, (6 - 2 * offset) * (6 - 2 * offset))
        expected_volume = outer - hole  # ~1204
        self.assertAlmostEqual(extrusion.Shape.Volume, expected_volume, places=1)

    def testExtrudeTaperSameAsOuter(self):
        """Regression test for issue #28709: with SameAsOuter taper (the
        PartDesign path), both wires must taper in the same direction."""
        base_feature = self.Doc.addObject("Part::Feature", "Base")
        base_feature.Shape = self._make_face_with_hole()
        extrusion = self.Doc.addObject("Part::Extrusion", "Extrude")
        extrusion.Base = base_feature
        extrusion.LengthFwd = 10
        extrusion.Solid = True
        extrusion.TaperAngle = 10
        extrusion.InnerWireTaper = "SameAsOuter"
        self.Doc.recompute()

        self.assertTrue(extrusion.Shape.isValid())
        offset = 10 * math.tan(math.radians(10))
        outer = self._frustum_volume(10, 10 * 10, (10 + 2 * offset) * (10 + 2 * offset))
        hole = self._frustum_volume(10, 6 * 6, (6 + 2 * offset) * (6 + 2 * offset))
        expected_volume = outer - hole  # ~781
        self.assertAlmostEqual(extrusion.Shape.Volume, expected_volume, places=1)

    def tearDown(self):
        FreeCAD.closeDocument("PartExtrusionTest")


class PartFaceMakerBuildFaceTests(unittest.TestCase):
    """Regression: a Sketch with MakeInternals=True containing two concentric
    ellipses and two short line segments joining them on the right side fails
    to build the internal face. The direct FaceMakerBuildFace call succeeds,
    but SketchObject::buildInternals also calls Part::WireJoiner::getOpenWires,
    which currently throws ('failed to close some wire in iteration N') and
    leaves InternalShape null."""

    def setUp(self):
        self.Doc = FreeCAD.newDocument("FaceMakerBuildFaceTest")

    def tearDown(self):
        FreeCAD.closeDocument("FaceMakerBuildFaceTest")

    def _add_geometry(self, sk):
        outer = Part.Ellipse(Base.Vector(0, 0, 0), 100, 60)
        inner = Part.Ellipse(Base.Vector(0, 0, 0), 50, 30)
        u1, u2 = -math.radians(15), math.radians(15)
        sk.addGeometry(outer, False)
        sk.addGeometry(inner, False)
        sk.addGeometry(Part.LineSegment(outer.value(u1), inner.value(u1)), False)
        sk.addGeometry(Part.LineSegment(outer.value(u2), inner.value(u2)), False)

    def testBuildFaceDirectMakeFace(self):
        """Direct FaceMakerBuildFace on the same wires must produce faces."""
        outer = Part.Ellipse(Base.Vector(0, 0, 0), 100, 60)
        inner = Part.Ellipse(Base.Vector(0, 0, 0), 50, 30)
        u1, u2 = -math.radians(15), math.radians(15)
        wires = [
            Part.Wire([outer.toShape()]),
            Part.Wire([inner.toShape()]),
            Part.Wire([Part.LineSegment(outer.value(u1), inner.value(u1)).toShape()]),
            Part.Wire([Part.LineSegment(outer.value(u2), inner.value(u2)).toShape()]),
        ]
        result = Part.makeFace(wires, "Part::FaceMakerBuildFace")
        self.assertFalse(result.isNull())
        self.assertGreaterEqual(len(result.Faces), 2)

    def testSketchMakeInternalsBuildsFaces(self):
        """The full SketchObject MakeInternals path must produce a non-null
        InternalShape with at least two faces (the annulus regions split by
        the two connecting line segments)."""
        sk = self.Doc.addObject("Sketcher::SketchObject", "Sketch")
        sk.MakeInternals = True
        self._add_geometry(sk)
        self.Doc.recompute()
        self.assertFalse(
            sk.InternalShape.isNull(),
            "SketchObject.InternalShape is null - buildInternals failed",
        )
        self.assertGreaterEqual(
            len(sk.InternalShape.Faces),
            2,
            f"Expected >=2 faces in InternalShape, got {len(sk.InternalShape.Faces)}",
        )


class PartShapeCacheRestrictedCases(unittest.TestCase):
    """Part.getShape() while the document refuses new properties.

    The shape cache is a hidden dynamic property added on first use. Inside a
    collaboration stable boundary the document refuses it, and getShape()
    raised instead of not caching. On CI the GUI action timer asked
    Part_CheckGeometry whether it is active during a commit, the exception
    escaped through Qt and the tree crashed later (TestArchGui).
    """

    def setUp(self):
        self.doc = FreeCAD.newDocument("PartShapeCacheRestricted")
        box = self.doc.addObject("Part::Box", "Box")
        self.group = self.doc.addObject("App::DocumentObjectGroup", "Group")
        self.group.Group = [box]
        self.doc.recompute()

    def tearDown(self):
        FreeCAD.closeDocument(self.doc.Name)

    def testGroupShapeOutsideCommit(self):
        self.assertEqual(len(Part.getShape(self.group).Solids), 1)

    def testGroupShapeInsideRestrictedCommit(self):
        shapes = []

        def read_shape():
            shapes.append(Part.getShape(self.group))

        result = self.doc.commitCompatibilityMutation(read_shape)
        self.assertTrue(result["committed"], result)
        self.assertEqual(len(shapes[0].Solids), 1)


class RationalVolumePropertiesTests(unittest.TestCase):
    """Rational NURBS retain the properties of their analytic solids."""

    def assert_close(self, actual, expected, scale=1.0):
        self.assertAlmostEqual(actual, expected, delta=1e-6 * max(abs(expected), scale))

    def check_shape(self, shape, analytic_volume):
        shape.translate(Base.Vector(3, 5, 7))
        original = shape.Solids[0]
        nurbs = shape.toNurbs().Solids[0]
        self.assert_close(original.Volume, analytic_volume)
        self.assert_close(nurbs.Volume, analytic_volume)
        self.assert_close(nurbs.Mass, original.Mass)
        self.assertLess(nurbs.CenterOfMass.distanceToPoint(original.CenterOfMass), 1e-6)

        original_matrix = original.MatrixOfInertia
        nurbs_matrix = nurbs.MatrixOfInertia
        inertia_scale = max(abs(getattr(original_matrix, f"A{i}{i}")) for i in range(1, 4))
        for row in range(1, 4):
            for column in range(1, 4):
                name = f"A{row}{column}"
                self.assert_close(getattr(nurbs_matrix, name), getattr(original_matrix, name),
                                  inertia_scale)
        for actual, expected in zip(nurbs.StaticMoments, original.StaticMoments):
            self.assert_close(actual, expected, analytic_volume * 30)
        for key in ("Moments", "RadiusOfGyration"):
            actual = sorted(nurbs.PrincipalProperties[key])
            expected = sorted(original.PrincipalProperties[key])
            for value, reference in zip(actual, expected):
                self.assert_close(value, reference)
        axis_point = Base.Vector()
        axis = Base.Vector(0, 0, 1)
        self.assert_close(nurbs.getMomentOfInertia(axis_point, axis),
                          original.getMomentOfInertia(axis_point, axis))
        self.assert_close(nurbs.getRadiusOfGyration(axis_point, axis),
                          original.getRadiusOfGyration(axis_point, axis))

    def test_analytic_and_nurbs_volume_properties(self):
        cases = (
            ("cylinder", Part.makeCylinder(10, 20), math.pi * 10**2 * 20),
            ("sphere", Part.makeSphere(10), 4 * math.pi * 10**3 / 3),
            ("torus", Part.makeTorus(20, 5), 2 * math.pi**2 * 20 * 5**2),
            ("box_nonrational", Part.makeBox(10, 20, 30), 10 * 20 * 30),
        )
        for name, shape, volume in cases:
            with self.subTest(shape=name):
                self.check_shape(shape, volume)


class ShapeFixFaceToleranceWarningTests(unittest.TestCase):
    def run_warning_case(self, radius, kind="Face"):
        # ConsoleObserverStd writes warnings at the C file-descriptor level;
        # isolate capture in a child rather than redirecting the suite's stderr.
        import json
        import os
        import re
        import subprocess
        import tempfile
        import sys

        script = """
import json, math, FreeCAD as App, Part
App.Console.SetStatus('Console', 'Wrn', True)
surface = Part.Cylinder()
surface.Radius = 10
boundary = Part.Cylinder()
boundary.Radius = {radius!r}
wire = boundary.toShape(0, math.pi, 0, 5).OuterWire
face_fix = Part.ShapeFix.Face(surface, 1e-7, True)
face_fix.add(wire)
face = face_fix.face()
kind = {kind!r}
if kind == 'Face':
    fix = face_fix
elif kind == 'Wire':
    fix = Part.ShapeFix.Wire(wire, face, 1e-7)
elif kind == 'Shape':
    fix = Part.ShapeFix.Shape(face)
else:
    shell = Part.Shell()
    shell.add(face)
    if kind == 'Shell':
        fix = Part.ShapeFix.Shell(shell)
    else:
        solid = Part.ShapeFix.Solid().solidFromShell(shell)
        fix = Part.ShapeFix.Solid(solid)
fix.MaxTolerance = 0.0001
status = fix.perform()
result = getattr(fix, {{'Face': 'face', 'Wire': 'wire', 'Shape': 'shape',
                       'Shell': 'shape', 'Solid': 'shape'}}[kind])()
print('SHAPEFIX_REPORT=' + json.dumps({{
    'status': status, 'valid': result.isValid(),
    'max_tolerance': max(edge.Tolerance for edge in result.Edges),
    'limit': fix.MaxTolerance,
}}))
""".format(radius=radius, kind=kind)
        executable_name = "FreeCADCmd.exe" if sys.platform.startswith("win") else "FreeCADCmd"
        candidates = [
            os.path.join(FreeCAD.getHomePath(), "bin", executable_name),
            os.path.join(os.path.dirname(sys.executable), executable_name),
            os.path.join(FreeCAD.getHomePath(), "bin", executable_name.lower()),
        ]
        executable = next((path for path in candidates if os.path.isfile(path)), candidates[0])
        with tempfile.TemporaryDirectory(dir=os.environ.get("FREECAD_USER_HOME")) as directory:
            path = os.path.join(directory, "shapefix_warning.py")
            with open(path, "w", encoding="utf-8") as file:
                file.write(script)
            home = os.path.join(directory, "home")
            os.mkdir(home)
            env = dict(os.environ, FREECAD_USER_HOME=home)
            result = subprocess.run(
                [executable, path], env=env, text=True,
                capture_output=True, timeout=60, check=False,
            )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        match = re.search(r"SHAPEFIX_REPORT=(\{[^\n]*\})", result.stdout)
        self.assertIsNotNone(match, result.stdout + result.stderr)
        return json.loads(match.group(1)), result.stderr

    def test_on_surface_and_off_surface_warning(self):
        good, good_stderr = self.run_warning_case(10.0)
        self.assertIsInstance(good["status"], bool)
        self.assertTrue(good["valid"])
        self.assertLessEqual(good["max_tolerance"], 0.0001)
        self.assertNotIn("ShapeFix.Face: largest edge tolerance", good_stderr)

        bad, bad_stderr = self.run_warning_case(10.5)
        self.assertTrue(bad["status"])
        self.assertTrue(bad["valid"])
        self.assertGreater(bad["max_tolerance"], 0.49)
        import re
        warning = re.search(
            r"ShapeFix\.Face: largest edge tolerance ([0-9.eE+-]+) exceeds MaxTolerance ([0-9.eE+-]+)",
            bad_stderr,
        )
        self.assertIsNotNone(warning, bad_stderr)
        self.assertAlmostEqual(float(warning.group(1)), bad["max_tolerance"], delta=1e-5)
        self.assertAlmostEqual(float(warning.group(2)), 0.0001)

    def test_other_shape_fix_tolerance_warnings(self):
        import re

        for kind in ("Shape", "Shell", "Solid", "Wire"):
            with self.subTest(kind=kind):
                good, good_stderr = self.run_warning_case(10.0, kind)
                self.assertIsInstance(good["status"], bool)
                self.assertLessEqual(good["max_tolerance"], good["limit"])
                self.assertNotIn(f"ShapeFix.{kind}: largest edge tolerance", good_stderr)

                bad, bad_stderr = self.run_warning_case(10.5, kind)
                self.assertIsInstance(bad["status"], bool)
                self.assertGreater(bad["max_tolerance"], bad["limit"])
                warning = re.search(
                    rf"ShapeFix\.{kind}: largest edge tolerance ([0-9.eE+-]+) exceeds MaxTolerance ([0-9.eE+-]+)",
                    bad_stderr,
                )
                self.assertIsNotNone(warning, bad_stderr)
                self.assertAlmostEqual(float(warning.group(1)), bad["max_tolerance"], delta=1e-5)
                self.assertAlmostEqual(float(warning.group(2)), bad["limit"])

    def test_empty_wire_tool_perform_returns_false(self):
        fix = Part.ShapeFix.Wire()
        self.assertFalse(fix.isLoaded())
        self.assertFalse(fix.perform())

    def test_seam_replacement_documents_shared_edge_count(self):
        surface = Part.Cylinder()
        surface.Radius = 10
        edges = [Part.makeCircle(10, FreeCAD.Vector(0, 0, z)) for z in (0, 5)]
        fix = Part.ShapeFix.Face(surface, 1e-7, True)
        for edge in edges:
            fix.add(Part.Wire([edge]))
        before = fix.face().Edges
        self.assertEqual(sum(any(edge.isSame(current) for current in before) for edge in edges), 2)
        self.assertIsInstance(fix.perform(), bool)
        after = fix.result().Edges
        self.assertEqual(sum(any(edge.isSame(current) for current in after) for edge in edges), 0)

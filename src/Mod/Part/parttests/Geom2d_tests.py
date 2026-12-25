# SPDX-License-Identifier: LGPL-2.1-or-later

import FreeCAD

vec2 = FreeCAD.Base.Vector2d
import Part

import math
import unittest


class Geom2dTests(unittest.TestCase):

    def test_toShape(self):
        surf = Part.Cylinder()

        p1 = vec2(1.0, -1.0)
        p2 = vec2(2.0, -1.0)

        l12 = Part.Geom2d.Line2dSegment(p1, p2)

        e1 = l12.toShape()
        e2 = l12.toShape(surf)
        self.assertNotEqual(e1.curveOnSurface(0), None)
        self.assertNotEqual(e2.curveOnSurface(0), None)

    def test_insertKnot(self):
        with self.assertRaises(TypeError):
            curve = Part.Geom2d.BSplineCurve2d()
            curve.insertKnot(0.5, 1, 0.01, 2)

    def test_parameter_circle_arc_endpoints(self):
        circle = Part.Geom2d.Circle2d(vec2(0.0, 0.0), 10.0)
        arc270 = Part.Geom2d.ArcOfCircle2d(circle, 0.0, math.radians(270.0))
        self.assertAlmostEqual(arc270.parameter(vec2(10.0, -5.0)), 0.0, delta=1e-7)
        self.assertAlmostEqual(
            arc270.parameter(vec2(5.0, -10.0)), math.radians(270.0), delta=1e-7
        )

        arc90 = Part.Geom2d.ArcOfCircle2d(circle, 0.0, math.radians(90.0))
        self.assertAlmostEqual(arc90.parameter(vec2(10.0, -5.0)), 0.0, delta=1e-7)
        self.assertAlmostEqual(
            arc90.parameter(vec2(-5.0, 10.0)), math.radians(90.0), delta=1e-7
        )

    def test_parameter_circle_arc_interior(self):
        circle = Part.Geom2d.Circle2d(vec2(0.0, 0.0), 10.0)
        arc = Part.Geom2d.ArcOfCircle2d(circle, 0.0, math.radians(270.0))
        self.assertAlmostEqual(
            arc.parameter(vec2(10.0, 10.0)), math.radians(45.0), delta=1e-7
        )
        self.assertAlmostEqual(
            arc.parameter(vec2(0.0, 10.0)), math.radians(90.0), delta=1e-7
        )

    def test_parameter_open_bspline(self):
        spline = Part.Geom2d.BSplineCurve2d()
        self.assertAlmostEqual(spline.parameter(vec2(0.5, 1.0)), 0.5, delta=1e-7)
        self.assertAlmostEqual(spline.parameter(vec2(-1.0, 1.0)), 0.0, delta=1e-7)
        self.assertAlmostEqual(spline.parameter(vec2(2.0, 1.0)), 1.0, delta=1e-7)

    def test_parameter_unbounded_and_closed(self):
        line = Part.Geom2d.Line2d(vec2(1.0, 2.0), vec2(4.0, 6.0))
        self.assertAlmostEqual(line.parameter(vec2(4.0, 6.0)), 5.0, delta=1e-7)

        circle = Part.Geom2d.Circle2d(vec2(0.0, 0.0), 10.0)
        parameter = circle.parameter(vec2(10.0, -5.0))
        foot = circle.value(parameter)
        scale = 10.0 / math.sqrt(125.0)
        self.assertAlmostEqual(foot.x, 10.0 * scale, delta=1e-7)
        self.assertAlmostEqual(foot.y, -5.0 * scale, delta=1e-7)

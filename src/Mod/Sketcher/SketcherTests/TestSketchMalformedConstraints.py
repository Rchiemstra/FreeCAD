# SPDX-License-Identifier: LGPL-2.1-or-later

# **************************************************************************
#   Copyright (c) 2026 The FreeCAD project                                 *
#                                                                          *
#   This file is part of the FreeCAD CAx development system.               *
#                                                                          *
#   FreeCAD is free software: you can redistribute it and/or modify it     *
#   under the terms of the GNU Lesser General Public License as            *
#   published by the Free Software Foundation, either version 2.1 of the   *
#   License, or (at your option) any later version.                        *
#                                                                          *
#   FreeCAD is distributed in the hope that it will be useful, but         *
#   WITHOUT ANY WARRANTY; without even the implied warranty of             *
#   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU       *
#   Lesser General Public License for more details.                        *
#                                                                          *
#   You should have received a copy of the GNU Lesser General Public       *
#   License along with FreeCAD. If not, see                                *
#   <https://www.gnu.org/licenses/>.                                       *
# **************************************************************************

"""Regression coverage for P11 (doc/mcp-feedback.md): the 1-point DistanceX
constraint form ``Sketcher.Constraint('DistanceX', geoId, value)`` is valid
for Line geometry (PointPos::none is the documented encoding for "length of a
line", see Sketch.cpp) but semantically meaningless for a Point geometry.
Empirically confirmed against a real build: applying it to a Point used to be
accepted silently by ``addConstraint`` -- the sketch only became Invalid on
the *next* recompute, with an opaque "Sketch with malformed constraints"
message that never explained why. ``SketchObjectPyImp::addConstraint`` now
checks the immediate post-add solve for malformed constraints and raises
right away, naming the offending constraint.
"""

import unittest

import FreeCAD
import Part
import Sketcher

App = FreeCAD


class TestSketchMalformedConstraints(unittest.TestCase):
    def setUp(self):
        self.Doc = FreeCAD.newDocument("SketchMalformedConstraintsTest")

    def testOnePointDistanceXOnLineIsValid(self):
        """The 1-point DistanceX form on a Line geometry is the documented
        "horizontal length of a line" encoding and must keep working -- this
        is NOT the P11 bug (an earlier xfail-style repro incorrectly targeted
        this exact scenario; it was never actually broken)."""
        sketch = self.Doc.addObject("Sketcher::SketchObject", "Sketch")
        sketch.addGeometry(Part.LineSegment(App.Vector(0, 0, 0), App.Vector(10, 0, 0)), False)
        self.Doc.recompute()

        idx = sketch.addConstraint(Sketcher.Constraint("DistanceX", 0, 5.0))
        self.Doc.recompute()

        self.assertGreaterEqual(idx, 0)
        self.assertNotIn("Invalid", sketch.State)
        names = [getattr(con, "Name", "") for con in sketch.Constraints]
        self.assertEqual(len(names), 1)

    def testOnePointDistanceXOnPointRaisesImmediately(self):
        """The real P11 papercut: 1-point DistanceX applied to a Point
        geometry is structurally malformed (Sketch::addDistanceXConstraint
        requires a Line for the PointPos::none form) and can never become
        valid by adding more constraints. addConstraint() must now reject it
        immediately instead of silently accepting it and deferring the
        failure to the next document recompute."""
        sketch = self.Doc.addObject("Sketcher::SketchObject", "Sketch")
        sketch.addGeometry(Part.Point(App.Vector(3, 4, 0)), False)
        self.Doc.recompute()

        with self.assertRaises(ValueError):
            sketch.addConstraint(Sketcher.Constraint("DistanceX", 0, 5.0))

    def testRadiusAndCoincidentFormsStillWork(self):
        """Other documented multi-argument constructor forms (unaffected by
        this fix) keep working: Radius (geoId, value) and Coincident
        (geoId1, pos1, geoId2, pos2)."""
        sketch = self.Doc.addObject("Sketcher::SketchObject", "Sketch")
        sketch.addGeometry(Part.Circle(App.Vector(0, 0, 0), App.Vector(0, 0, 1), 2), False)
        sketch.addGeometry(Part.LineSegment(App.Vector(0, 0, 0), App.Vector(10, 0, 0)), False)
        self.Doc.recompute()

        sketch.addConstraint(Sketcher.Constraint("Radius", 0, 2.0))
        sketch.addConstraint(Sketcher.Constraint("Coincident", 1, 1, 0, 3))
        self.Doc.recompute()

        types = {con.Type for con in sketch.Constraints}
        self.assertNotIn("Invalid", sketch.State)
        self.assertEqual(types, {"Radius", "Coincident"})

    def makeTextGroupSketch(self, frame_count=1):
        """Build text handles first, followed by construction frames for groups."""
        sketch = self.Doc.addObject("Sketcher::SketchObject", "TextGroups")
        for y in (0, 10):
            sketch.addGeometry(
                Part.LineSegment(App.Vector(0, y, 0), App.Vector(5, y, 0)), True
            )
        for i in range(frame_count):
            y = 20 + i * 10
            sketch.addGeometry(
                Part.LineSegment(App.Vector(0, y, 0), App.Vector(5, y, 0)), True
            )
        constraints = [
            Sketcher.Constraint("Text", [0, 0], "one", "", True),
            Sketcher.Constraint("Text", [1, 0], "two", "", True),
        ]
        constraints.extend(
            Sketcher.Constraint("Group", [frame, 0, 0, 0, 1, 0])
            for frame in range(2, 2 + frame_count)
        )
        # The list form does not force a solve while building this fixture.
        sketch.addConstraint(constraints)
        return sketch

    def assertTextHandlesRemain(self, sketch):
        self.assertEqual([con.Type for con in sketch.Constraints], ["Text", "Text"])
        self.assertEqual(sketch.Geometry[0].StartPoint.y, 0)
        self.assertEqual(sketch.Geometry[1].StartPoint.y, 10)
        self.assertTrue(sketch.getConstruction(0))
        self.assertTrue(sketch.getConstruction(1))

    def testNestedTextGroupSolves(self):
        sketch = self.makeTextGroupSketch()
        result = sketch.solve()
        with self.subTest("solve status"):
            self.assertEqual(result, 0)
        with self.subTest("malformed constraints"):
            self.assertEqual(list(sketch.MalformedConstraints), [])

    def addOrdinaryConstrainedLine(self, sketch):
        line = sketch.addGeometry(
            Part.LineSegment(App.Vector(0, 100, 0), App.Vector(5, 100, 0)), False
        )
        constraint = sketch.addConstraint([Sketcher.Constraint("Horizontal", line)])[0]
        return constraint

    def assertOrdinaryLineRemains(self, sketch):
        self.assertEqual(sketch.GeometryCount, 3)
        self.assertEqual(sketch.Geometry[2].StartPoint.y, 100)
        self.assertFalse(sketch.getConstruction(2))
        self.assertTextHandlesRemain(sketch)

    def testDeletingGroupRemovesOnlyUnreferencedFrame(self):
        sketch = self.makeTextGroupSketch()
        ordinary_constraint = self.addOrdinaryConstrainedLine(sketch)
        sketch.delConstraint(ordinary_constraint)
        self.assertEqual(sketch.GeometryCount, 4)
        sketch.delConstraint(2)
        self.assertOrdinaryLineRemains(sketch)

    def testBatchDeletingGroupsRemovesUnreferencedFrames(self):
        sketch = self.makeTextGroupSketch(frame_count=3)
        ordinary_constraint = self.addOrdinaryConstrainedLine(sketch)
        sketch.delConstraints([2, 3, 4, ordinary_constraint])
        self.assertOrdinaryLineRemains(sketch)

    def testDeletingGroupKeepsReferencedFrame(self):
        sketch = self.makeTextGroupSketch()
        # A second group uses the same frame and keeps it alive.
        sketch.addConstraint([Sketcher.Constraint("Group", [2, 0, 0, 0, 1, 0])])
        sketch.delConstraint(2)
        self.assertEqual(sketch.GeometryCount, 3)
        self.assertEqual([con.Type for con in sketch.Constraints], ["Text", "Text", "Group"])
        self.assertEqual(sketch.Geometry[0].StartPoint.y, 0)
        self.assertEqual(sketch.Geometry[1].StartPoint.y, 10)
        self.assertEqual(sketch.Geometry[2].StartPoint.y, 20)

    def testGroupWithNonLineFrameIsMalformed(self):
        sketch = self.Doc.addObject("Sketcher::SketchObject", "NonLineFrame")
        sketch.addGeometry(Part.Circle(App.Vector(0, 0, 0), App.Vector(0, 0, 1), 2), True)
        sketch.addGeometry(Part.LineSegment(App.Vector(5, 0, 0), App.Vector(10, 0, 0)), True)
        sketch.addConstraint([Sketcher.Constraint("Group", [0, 0, 1, 0])])
        result = sketch.solve()
        with self.subTest("solve status"):
            self.assertNotEqual(result, 0)
        with self.subTest("malformed constraints"):
            self.assertEqual(list(sketch.MalformedConstraints), [1])
        sketch.delConstraint(0)
        self.assertEqual(sketch.GeometryCount, 2)

    def testDeletingGroupPreservesNonConstructionFrame(self):
        sketch = self.Doc.addObject("Sketcher::SketchObject", "OrdinaryFrame")
        sketch.addGeometry(Part.LineSegment(App.Vector(0, 0, 0), App.Vector(5, 0, 0)), False)
        sketch.addGeometry(Part.LineSegment(App.Vector(0, 10, 0), App.Vector(5, 10, 0)), True)
        sketch.addConstraint([Sketcher.Constraint("Group", [0, 0, 1, 0])])
        sketch.delConstraint(0)
        self.assertEqual(sketch.GeometryCount, 2)
        self.assertFalse(sketch.getConstruction(0))
        self.assertEqual(sketch.Geometry[0].StartPoint.y, 0)

    def makeGroupMemberOperationSketch(self):
        sketch = self.Doc.addObject("Sketcher::SketchObject", "OperationGroup")
        sketch.addGeometry(Part.LineSegment(App.Vector(0, 20, 0), App.Vector(10, 20, 0)), True)
        sketch.addGeometry(Part.LineSegment(App.Vector(0, 0, 0), App.Vector(10, 0, 0)), False)
        sketch.addGeometry(Part.LineSegment(App.Vector(5, -5, 0), App.Vector(5, 5, 0)), False)
        sketch.addConstraint([Sketcher.Constraint("Group", [0, 0, 1, 0])])
        return sketch

    def assertConstraintGeoIdsValid(self, sketch):
        for constraint in sketch.Constraints:
            for geo_id in (constraint.First, constraint.Second, constraint.Third):
                self.assertLess(geo_id, sketch.GeometryCount)

    def testSplitGroupMemberRemapsGeometry(self):
        sketch = self.makeGroupMemberOperationSketch()
        sketch.split(1, App.Vector(5, 0, 0))
        self.assertEqual(sketch.GeometryCount, 3)
        horizontal = [g for g in sketch.Geometry if abs(g.StartPoint.y) < 1e-7 and abs(g.EndPoint.y) < 1e-7]
        self.assertEqual(len(horizontal), 2)
        self.assertEqual(sorted(round(g.length()) for g in horizontal), [5, 5])
        self.assertEqual(sketch.solve(), 0)
        self.assertConstraintGeoIdsValid(sketch)

        # A derived Parallel constraint must not keep referring to the removed frame.
        parallel = self.makeGroupMemberOperationSketch()
        parallel.addConstraint([Sketcher.Constraint("Parallel", 0, 1)])
        parallel.split(1, App.Vector(5, 0, 0))
        self.assertEqual(parallel.GeometryCount, 3)
        self.assertFalse(any(c.Type == "Parallel" for c in parallel.Constraints))
        self.assertTrue(any(c.Type == "Tangent" and {c.First, c.Second} == {0, 2}
                            for c in parallel.Constraints))
        self.assertEqual(parallel.solve(), 0)

    def makeGroupMemberBeforeFrame(self):
        sketch = self.Doc.addObject("Sketcher::SketchObject", "MemberBeforeFrame")
        sketch.addGeometry(Part.LineSegment(App.Vector(0, 0, 0), App.Vector(10, 0, 0)), False)
        sketch.addGeometry(Part.LineSegment(App.Vector(0, 20, 0), App.Vector(10, 20, 0)), True)
        sketch.addGeometry(Part.LineSegment(App.Vector(5, -5, 0), App.Vector(5, 5, 0)), False)
        sketch.addConstraint([Sketcher.Constraint("Group", [1, 0, 0, 0])])
        return sketch

    def testSplitGroupMemberBeforeFrame(self):
        sketch = self.makeGroupMemberBeforeFrame()
        sketch.split(0, App.Vector(5, 0, 0))
        self.assertEqual(sketch.GeometryCount, 3)
        pieces = [g for g in sketch.Geometry if abs(g.StartPoint.y) < 1e-7
                  and abs(g.EndPoint.y) < 1e-7]
        self.assertEqual(sorted(round(g.length()) for g in pieces), [5, 5])
        self.assertEqual(sketch.solve(), 0)
        self.assertConstraintGeoIdsValid(sketch)

    def testTrimGroupMemberBeforeFrame(self):
        sketch = self.makeGroupMemberBeforeFrame()
        sketch.trim(0, App.Vector(8, 0, 0))
        self.assertEqual(sketch.GeometryCount, 2)
        self.assertAlmostEqual(sketch.Geometry[0].length(), 5)
        self.assertEqual(sketch.solve(), 0)
        self.assertConstraintGeoIdsValid(sketch)

    def testTrimGroupMemberCutByRemovedFrame(self):
        sketch = self.Doc.addObject("Sketcher::SketchObject", "FrameCutter")
        sketch.addGeometry(Part.LineSegment(App.Vector(5, -5, 0), App.Vector(5, 5, 0)), True)
        sketch.addGeometry(Part.LineSegment(App.Vector(0, 0, 0), App.Vector(10, 0, 0)), False)
        sketch.addConstraint([Sketcher.Constraint("Group", [0, 0, 1, 0])])
        sketch.trim(1, App.Vector(8, 0, 0))
        self.assertEqual(sketch.GeometryCount, 1)
        self.assertAlmostEqual(sketch.Geometry[0].length(), 5)
        self.assertEqual(sketch.solve(), 0)
        self.assertEqual(list(sketch.Constraints), [])

    def testSplitGroupFrameKeepsOperatedGeometry(self):
        sketch = self.makeGroupMemberOperationSketch()
        sketch.split(0, App.Vector(5, 20, 0))
        self.assertEqual(sketch.GeometryCount, 4)
        pieces = [g for g in sketch.Geometry if abs(g.StartPoint.y - 20) < 1e-7
                  and abs(g.EndPoint.y - 20) < 1e-7]
        self.assertEqual(len(pieces), 2)
        self.assertEqual(sketch.solve(), 0)

    def testTrimGroupMemberRemapsGeometry(self):
        sketch = self.makeGroupMemberOperationSketch()
        sketch.trim(1, App.Vector(8, 0, 0))
        self.assertEqual(sketch.GeometryCount, 2)
        self.assertAlmostEqual(sketch.Geometry[0].StartPoint.x, 0)
        self.assertAlmostEqual(sketch.Geometry[0].EndPoint.x, 5)
        self.assertEqual(sketch.solve(), 0)
        self.assertConstraintGeoIdsValid(sketch)

        # A closed conic must also be replaced at its remapped index.
        circle = self.Doc.addObject("Sketcher::SketchObject", "CircleGroup")
        circle.addGeometry(Part.LineSegment(App.Vector(0, 20, 0), App.Vector(10, 20, 0)), True)
        circle.addGeometry(Part.Circle(App.Vector(0, 0, 0), App.Vector(0, 0, 1), 5), False)
        circle.addGeometry(Part.LineSegment(App.Vector(0, -10, 0), App.Vector(0, 10, 0)), False)
        circle.addConstraint([Sketcher.Constraint("Group", [0, 0, 1, 0])])
        circle.trim(1, App.Vector(5, 0, 0))
        self.assertEqual(circle.GeometryCount, 2)
        self.assertIsInstance(circle.Geometry[0], Part.ArcOfCircle)
        self.assertConstraintGeoIdsValid(circle)
        self.assertEqual(circle.solve(), 0)

    def tearDown(self):
        FreeCAD.closeDocument("SketchMalformedConstraintsTest")

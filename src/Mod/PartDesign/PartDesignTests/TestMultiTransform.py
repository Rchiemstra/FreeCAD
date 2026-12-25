# SPDX-License-Identifier: LGPL-2.1-or-later

# ***************************************************************************
# *   Copyright (c) 2011 Juergen Riegel <FreeCAD@juergen-riegel.net>        *
# *                                                                         *
# *   This program is free software; you can redistribute it and/or modify  *
# *   it under the terms of the GNU Lesser General Public License (LGPL)    *
# *   as published by the Free Software Foundation; either version 2 of     *
# *   the License, or (at your option) any later version.                   *
# *   for detail see the LICENCE text file.                                 *
# *                                                                         *
# *   This program is distributed in the hope that it will be useful,       *
# *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
# *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
# *   GNU Library General Public License for more details.                  *
# *                                                                         *
# *   You should have received a copy of the GNU Library General Public     *
# *   License along with this program; if not, write to the Free Software   *
# *   Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  *
# *   USA                                                                   *
# *                                                                         *
# ***************************************************************************

import unittest
import math

import FreeCAD
import Part
import TestSketcherApp

App = FreeCAD


class TestMultiTransform(unittest.TestCase):
    def setUp(self):
        self.Doc = FreeCAD.newDocument("PartDesignTestMultiTransform")
        FreeCAD.ConfigSet("SuppressRecomputeRequiredDialog", "True")

    def testMultiTransform(self):
        self.Body = self.Doc.addObject("PartDesign::Body", "Body")
        # Make first offset cube Pad
        self.PadSketch = self.Doc.addObject("Sketcher::SketchObject", "SketchPad")
        self.Body.addObject(self.PadSketch)
        TestSketcherApp.CreateRectangleSketch(self.PadSketch, (0, 0), (10, 10))
        self.Doc.recompute()
        self.Pad = self.Doc.addObject("PartDesign::Pad", "Pad")
        self.Body.addObject(self.Pad)
        self.Pad.Profile = self.PadSketch
        self.Pad.Length = 10
        self.Doc.recompute()
        self.MultiTransform = self.Doc.addObject("PartDesign::MultiTransform", "MultiTransform")
        self.Doc.recompute()
        self.MultiTransform.Originals = [self.Pad]
        self.MultiTransform.Shape = self.Pad.Shape
        self.Body.addObject(self.MultiTransform)
        self.Doc.recompute()
        self.Mirrored = self.Doc.addObject("PartDesign::Mirrored", "Mirrored")
        self.Mirrored.MirrorPlane = (self.PadSketch, ["H_Axis"])
        self.Body.addObject(self.Mirrored)
        self.LinearPattern = self.Doc.addObject("PartDesign::LinearPattern", "LinearPattern")
        self.LinearPattern.Direction = (self.PadSketch, ["H_Axis"])
        self.LinearPattern.Length = 20
        self.LinearPattern.Occurrences = 3
        self.Body.addObject(self.LinearPattern)
        self.PolarPattern = self.Doc.addObject("PartDesign::PolarPattern", "PolarPattern")
        self.PolarPattern.Axis = (self.PadSketch, ["N_Axis"])
        self.PolarPattern.Angle = 360
        self.PolarPattern.Occurrences = 4
        self.Body.addObject(self.PolarPattern)
        self.MultiTransform.Transformations = [self.Mirrored, self.LinearPattern, self.PolarPattern]
        self.Doc.recompute()
        self.assertAlmostEqual(self.MultiTransform.Shape.Volume, 20000)

    def testMultiTransformDressup(self):
        # Arrange
        Doc = self.Doc
        Body = Doc.addObject("PartDesign::Body", "Body")
        Body.AllowCompound = False
        # Make first offset cube Pad
        PadSketch = Doc.addObject("Sketcher::SketchObject", "SketchPad")
        Body.addObject(PadSketch)
        xw = yw = zw = 10
        TestSketcherApp.CreateRectangleSketch(PadSketch, (0, 0), (xw, yw))
        Doc.recompute()
        Pad = Doc.addObject("PartDesign::Pad", "Pad")
        Body.addObject(Pad)
        Pad.Profile = PadSketch
        Pad.Length = zw
        Doc.recompute()
        MultiTransform = Doc.addObject("PartDesign::MultiTransform", "MultiTransform")
        Doc.recompute()
        MultiTransform.Originals = [Pad]
        MultiTransform.Shape = Pad.Shape
        Body.addObject(MultiTransform)
        Doc.recompute()
        Mirrored = Doc.addObject("PartDesign::Mirrored", "Mirrored")
        Mirrored.MirrorPlane = (Doc.getObject("XY_Plane"), [""])
        Mirrored.Refine = True
        Body.addObject(Mirrored)
        Mirrored2 = Doc.addObject("PartDesign::Mirrored", "Mirrored")
        Mirrored2.MirrorPlane = (Doc.getObject("XZ_Plane"), [""])
        Mirrored2.Refine = True
        Body.addObject(Mirrored2)
        MultiTransform.Transformations = [Mirrored, Mirrored2]
        MultiTransform.Refine = True
        Doc.recompute()
        Fillet = Doc.addObject("PartDesign::Fillet", "Fillet")
        Fillet.Base = (MultiTransform, ["Face1", "Face2"])
        radius = 3
        Fillet.Radius = radius
        Body.addObject(Fillet)
        # Broken out calculation of volume with two adjacent filleted faces = 5 long edges, 2 short edges,
        # 2 fully rounded corners and 4 corners with only 2 fillets meeting
        cubeVolume = xw * yw * zw * 2 * 2  # Mirrored and mirrored again.
        filletOuter = radius**2 * (xw - radius * 2)  # Volume of the rect prisms the fillets are in.
        filletCorner = radius**3  # Volume of the rect prism corners
        qRoundArea = math.pi * radius**2 / 4  # Area of the quarter round fillet profile
        filletPrism = qRoundArea * (xw - radius * 2)  # Volume of fillet minus corners
        fillet3Corner = (
            math.pi * radius**3 * 4 / 3 / 8
        )  # Volume of a fully rounded corner ( Sphere / 8 )
        fillet2Corner = radius**2 * 2  # Volume of corner with two fillets intersecting
        fillet1Corner = (
            math.pi * radius**2 / 4 * radius
        )  # Volume of corner with stopped single fillet
        extraFillet = qRoundArea * xw  # extra fillet in a mirrored direction
        filletOuterExt = radius**2 * 10  # extra rect prim surrounding fillet
        rectBox = (
            cubeVolume - (4 + 3) * (filletOuter + filletCorner) - 5 * filletOuterExt + filletCorner
        )
        fillets = (
            (4 + 3) * filletPrism
            + 5 * extraFillet
            + fillet3Corner * 2
            + fillet2Corner * 4
            + fillet1Corner * 0
        )
        volume = rectBox + fillets
        # Act
        Link = Doc.addObject("App::Link", "Link001")
        Link.setLink(Doc.Body)
        Link.Label = "Body001"
        Doc.recompute()
        # Assert
        self.assertAlmostEqual(abs(Body.Shape.Volume), volume, 6)
        self.assertAlmostEqual(abs(Link.Shape.Volume), volume, 6)

    def testMultiTransformBody(self):
        pass
        # TODO:  Someone who understands the second mode added to transform needs to
        #  write a test here.  Maybe close to  testMultiTransform but with
        #  self.Mirrored.TransformMode="Transform body"  instead of
        #  self.Mirrored.TransformMode="Transform tools"

    def _origin_feature(self, body, role):
        for feature in body.Origin.OriginFeatures:
            if feature.Role == role:
                return feature
        raise AssertionError(f"Origin role {role} not found")

    def _add_base_pad(self, body):
        sketch = self.Doc.addObject("Sketcher::SketchObject", "BaseSketch")
        body.addObject(sketch)
        sketch.AttachmentSupport = (self._origin_feature(body, "XY_Plane"), [""])
        sketch.MapMode = "FlatFace"
        TestSketcherApp.CreateRectangleSketch(sketch, (-40, -40), (180, 80))
        pad = self.Doc.addObject("PartDesign::Pad", "BasePad")
        body.addObject(pad)
        pad.Profile = sketch
        pad.Length = 20
        return pad

    def _add_cylinder_loft(self, body, z0, z1, subtractive, rational):
        circle = Part.Circle(FreeCAD.Vector(3, -4, 0), FreeCAD.Vector(0, 0, 1), 10)
        curve = circle.toShape().toNurbs().Edges[0].Curve if rational else circle
        xy_plane = self._origin_feature(body, "XY_Plane")

        sketches = []
        for index, z in enumerate((z0, z1)):
            sketch = self.Doc.addObject("Sketcher::SketchObject", f"Section{index}")
            body.addObject(sketch)
            sketch.AttachmentSupport = (xy_plane, [""])
            sketch.MapMode = "FlatFace"
            sketch.AttachmentOffset = FreeCAD.Placement(
                FreeCAD.Vector(0, 0, z), FreeCAD.Rotation()
            )
            sketch.addGeometry(curve, False)
            sketches.append(sketch)

        feature_type = "PartDesign::SubtractiveLoft" if subtractive else "PartDesign::AdditiveLoft"
        loft = self.Doc.addObject(feature_type, "CylinderLoft")
        body.addObject(loft)
        loft.Profile = sketches[0]
        loft.Sections = [sketches[1]]
        return loft

    def _has_rational_bspline_face(self, shape):
        return any(
            isinstance(face.Surface, Part.BSplineSurface)
            and (face.Surface.isURational() or face.Surface.isVRational())
            for face in shape.Faces
        )

    def testScaledRationalBSplineMatchesAnalytic(self):
        for subtractive, factor in ((False, 2.0), (True, 1.5)):
            with self.subTest(subtractive=subtractive):
                analytic_body = self.Doc.addObject("PartDesign::Body", "AnalyticBody")
                rational_body = self.Doc.addObject("PartDesign::Body", "RationalBody")
                if subtractive:
                    self._add_base_pad(analytic_body)
                    self._add_base_pad(rational_body)

                analytic_loft = self._add_cylinder_loft(
                    analytic_body, 0, 20, subtractive, False
                )
                rational_loft = self._add_cylinder_loft(
                    rational_body, 0, 20, subtractive, True
                )

                analytic_scaled = self.Doc.addObject("PartDesign::Scaled", "AnalyticScaled")
                analytic_body.addObject(analytic_scaled)
                analytic_scaled.Originals = [analytic_loft]
                analytic_scaled.Factor = factor
                analytic_scaled.Occurrences = 2

                rational_scaled = self.Doc.addObject("PartDesign::Scaled", "RationalScaled")
                rational_body.addObject(rational_scaled)
                rational_scaled.Originals = [rational_loft]
                rational_scaled.Factor = factor
                rational_scaled.Occurrences = 2

                self.Doc.recompute()

                self.assertFalse(self._has_rational_bspline_face(analytic_loft.AddSubShape))
                self.assertTrue(self._has_rational_bspline_face(rational_loft.AddSubShape))
                self.assertLess(
                    rational_scaled.Shape.Solids[0].CenterOfMass.distanceToPoint(
                        analytic_scaled.Shape.Solids[0].CenterOfMass
                    ),
                    1e-6,
                )

    def testMultiTransformScaledRationalBSplineMatchesAnalytic(self):
        for subtractive, z_range, factor in (
            (False, (20, 40), 2.0),
            (True, (0, 20), 1.5),
        ):
            with self.subTest(subtractive=subtractive):
                analytic_body = self.Doc.addObject("PartDesign::Body", "AnalyticBody")
                rational_body = self.Doc.addObject("PartDesign::Body", "RationalBody")
                self._add_base_pad(analytic_body)
                self._add_base_pad(rational_body)

                analytic_loft = self._add_cylinder_loft(
                    analytic_body, z_range[0], z_range[1], subtractive, False
                )
                rational_loft = self._add_cylinder_loft(
                    rational_body, z_range[0], z_range[1], subtractive, True
                )

                def add_mt(body, original):
                    mt = self.Doc.addObject("PartDesign::MultiTransform", "MultiTransform")
                    body.addObject(mt)
                    mt.Originals = [original]
                    pattern = self.Doc.addObject("PartDesign::LinearPattern", "LinearPattern")
                    body.addObject(pattern)
                    pattern.Direction = (self._origin_feature(body, "X_Axis"), [""])
                    pattern.Length = 50
                    pattern.Occurrences = 2
                    scaled = self.Doc.addObject("PartDesign::Scaled", "Scaled")
                    body.addObject(scaled)
                    scaled.Factor = factor
                    scaled.Occurrences = 2
                    mt.Transformations = [pattern, scaled]
                    return mt

                analytic_mt = add_mt(analytic_body, analytic_loft)
                rational_mt = add_mt(rational_body, rational_loft)

                self.Doc.recompute()

                self.assertFalse(self._has_rational_bspline_face(analytic_loft.AddSubShape))
                self.assertTrue(self._has_rational_bspline_face(rational_loft.AddSubShape))
                self.assertLess(
                    rational_mt.Shape.Solids[0].CenterOfMass.distanceToPoint(
                        analytic_mt.Shape.Solids[0].CenterOfMass
                    ),
                    1e-6,
                )

    def tearDown(self):
        # closing doc
        FreeCAD.closeDocument("PartDesignTestMultiTransform")
        FreeCAD.ConfigSet("SuppressRecomputeRequiredDialog", "")
        # print ("omit closing document for debugging")

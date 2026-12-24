// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <BRep_Tool.hxx>
#include <BRepGProp.hxx>
#include <GProp_GProps.hxx>
#include <Geom_BSplineSurface.hxx>
#include <Geom_RectangularTrimmedSurface.hxx>
#include <TopAbs_ShapeEnum.hxx>
#include <TopExp_Explorer.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Shape.hxx>
#include <TopLoc_Location.hxx>

namespace Part::Internal
{
// Rational B-spline faces need adaptive integration for accurate mass and inertia.
inline void volumeProperties(const TopoDS_Shape& shape, GProp_GProps& properties)
{
    for (TopExp_Explorer it(shape, TopAbs_FACE); it.More(); it.Next()) {
        TopLoc_Location location;
        Handle(Geom_Surface) surface = BRep_Tool::Surface(TopoDS::Face(it.Current()), location);
        while (Handle(Geom_RectangularTrimmedSurface) trimmed =
                   Handle(Geom_RectangularTrimmedSurface)::DownCast(surface)) {
            surface = trimmed->BasisSurface();
        }
        const Handle(Geom_BSplineSurface) spline = Handle(Geom_BSplineSurface)::DownCast(surface);
        if (!spline.IsNull() && (spline->IsURational() || spline->IsVRational())) {
            // A tighter tolerance is needed for inertia as well as volume.
            BRepGProp::VolumeProperties(shape, properties, 1e-12);
            return;
        }
    }
    BRepGProp::VolumeProperties(shape, properties);
}
} // namespace Part::Internal

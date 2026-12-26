// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <algorithm>

#include <BRep_Tool.hxx>
#include <TopExp_Explorer.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Shape.hxx>

#include <Base/Console.h>

namespace Part
{
inline void warnShapeFixTolerance(const char* name, const TopoDS_Shape& result, double maxTolerance)
{
    double largestTolerance = 0.0;
    if (!result.IsNull()) {
        for (TopExp_Explorer edges(result, TopAbs_EDGE); edges.More(); edges.Next()) {
            largestTolerance
                = std::max(largestTolerance, BRep_Tool::Tolerance(TopoDS::Edge(edges.Current())));
        }
    }
    if (largestTolerance > maxTolerance) {
        Base::Console().warning(
            "ShapeFix.{}: largest edge tolerance {} exceeds MaxTolerance {}\n",
            name,
            largestTolerance,
            maxTolerance
        );
    }
}
}  // namespace Part

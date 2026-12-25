# SPDX-License-Identifier: LGPL-2.1-or-later

from __future__ import annotations

from Base.Metadata import export
from GeometrySurface import GeometrySurface

@export(
    Twin="GeomOffsetSurface",
    TwinPointer="GeomOffsetSurface",
    PythonName="Part.OffsetSurface",
    FatherInclude="Mod/Part/App/GeometrySurfacePy.h",
    Include="Mod/Part/App/Geometry.h",
    Constructor=True,
)
class OffsetSurface(GeometrySurface):
    """
    OffsetSurface(surface, distance) requires a C1-continuous surface. For a
    B-spline with a C0 corner, make two copies and use segment(u1, u2, v1, v2)
    on each to split the parameter range at the corner. Offset each smooth piece.

    Author: Werner Mayer (wmayer@users.sourceforge.net)
    Licence: LGPL
    """

    OffsetValue: float = 0.0
    """Sets or gets the offset value to offset the underlying surface."""

    BasisSurface: object = ...
    """Sets or gets the basic surface."""

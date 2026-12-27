# SPDX-License-Identifier: LGPL-2.1-or-later

# ***************************************************************************
# *                                                                         *
# *   Copyright (c) 2019 Dion Moult <dion@thinkmoult.com>                   *
# *   Copyright (c) 2019 Yorik van Havre <yorik@uncreated.net>              *
# *   Copyright (c) 2019 FreeCAD Developers                                 *
# *                                                                         *
# *   This file is part of FreeCAD.                                         *
# *                                                                         *
# *   FreeCAD is free software: you can redistribute it and/or modify it    *
# *   under the terms of the GNU Lesser General Public License as           *
# *   published by the Free Software Foundation, either version 2.1 of the  *
# *   License, or (at your option) any later version.                       *
# *                                                                         *
# *   FreeCAD is distributed in the hope that it will be useful, but        *
# *   WITHOUT ANY WARRANTY; without even the implied warranty of            *
# *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU      *
# *   Lesser General Public License for more details.                       *
# *                                                                         *
# *   You should have received a copy of the GNU Lesser General Public      *
# *   License along with FreeCAD. If not, see                               *
# *   <https://www.gnu.org/licenses/>.                                      *
# *                                                                         *
# ***************************************************************************

"""Provides the IFC schema data as dicts, by loading the JSON schema files.

Provides the data as IfcContexts, IfcProducts and IfcTypes.
"""

import json
import os
from functools import lru_cache

import FreeCAD

from draftutils import params

ifcVersions = ["IFC4", "IFC2X3"]


def get_ifc_version():
    """Return the configured IFC schema version from Mod/Arch preferences."""
    version_index = params.get_param_arch("IfcVersion")
    if isinstance(version_index, int) and 0 <= version_index < len(ifcVersions):
        return ifcVersions[version_index]
    return ifcVersions[0]


@lru_cache(maxsize=None)
def get_ifc_products(schema):
    """Return the IFC products table for the given schema version."""
    if schema not in ifcVersions:
        schema = ifcVersions[0]
    with open(
        os.path.join(
            FreeCAD.getResourceDir(), "Mod", "BIM", "Presets", "ifc_products_" + schema + ".json"
        )
    ) as f:
        return json.load(f)


IfcVersion = get_ifc_version()

with open(
    os.path.join(
        FreeCAD.getResourceDir(), "Mod", "BIM", "Presets", "ifc_contexts_" + IfcVersion + ".json"
    )
) as f:
    IfcContexts = json.load(f)

IfcProducts = get_ifc_products(IfcVersion)

with open(
    os.path.join(
        FreeCAD.getResourceDir(), "Mod", "BIM", "Presets", "ifc_types_" + IfcVersion + ".json"
    )
) as f:
    IfcTypes = json.load(f)

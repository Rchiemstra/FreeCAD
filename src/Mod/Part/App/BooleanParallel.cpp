// SPDX-License-Identifier: LGPL-2.1-or-later

/***************************************************************************
 *   Copyright (c) 2026 Rchiemstra <rchiemstra.rh@gmail.com>               *
 *                                                                         *
 *   This file is part of FreeCAD.                                         *
 *                                                                         *
 *   FreeCAD is free software: you can redistribute it and/or modify it    *
 *   under the terms of the GNU Lesser General Public License as           *
 *   published by the Free Software Foundation, either version 2.1 of the  *
 *   License, or (at your option) any later version.                       *
 *                                                                         *
 *   FreeCAD is distributed in the hope that it will be useful, but        *
 *   WITHOUT ANY WARRANTY; without even the implied warranty of            *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU      *
 *   Lesser General Public License for more details.                       *
 *                                                                         *
 *   You should have received a copy of the GNU Lesser General Public      *
 *   License along with FreeCAD. If not, see                               *
 *   <https://www.gnu.org/licenses/>.                                      *
 *                                                                         *
 **************************************************************************/

#include "BooleanParallel.h"

#include <BOPAlgo_Options.hxx>
#include <Standard_Version.hxx>

// Policy, races, measurements and retirement rule: BooleanParallel.h.

bool Part::booleanRunParallel(bool requested)
{
    if (!requested) {
        return false;
    }
    // 7.9 mutex race and OCCT 8 myState race. Older versions honor requested.
#if OCC_VERSION_HEX >= 0x070900
    return false;
#else
    return true;
#endif
}

void Part::setBooleanParallelMode(bool requested)
{
    BOPAlgo_Options::SetParallelMode(booleanRunParallel(requested));
}

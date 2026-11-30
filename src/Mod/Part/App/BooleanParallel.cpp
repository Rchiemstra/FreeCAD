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

// Policy, race and retirement rule: BooleanParallel.h. OCCT issue: TBD.

bool Part::booleanRunParallel(bool)
{
    // OCCT 7.9.2 parallel Common races Standard_Mutex construction: the caller
    // runs pthread_mutex_init while a libTKBO worker runs pthread_mutex_lock.
    // ThreadSanitizer reported that from classifyCommon on pipeline 1288.
    // OCCT 8 has a separate non-atomic TopoDS_TShape::myState race. Stay serial
    // on every current version until a fixed release is verified.
    return false;
}

void Part::setBooleanParallelMode(bool requested)
{
    BOPAlgo_Options::SetParallelMode(booleanRunParallel(requested));
}

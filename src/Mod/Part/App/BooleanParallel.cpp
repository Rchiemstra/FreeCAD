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
#include <OSD_Parallel.hxx>
#include <Standard_Version.hxx>

// Policy, races, measurements and retirement rule: BooleanParallel.h.

#if defined(__SANITIZE_THREAD__)
# define FC_PART_THREAD_SANITIZER 1
#elif defined(__has_feature)
# if __has_feature(thread_sanitizer)
#  define FC_PART_THREAD_SANITIZER 1
# endif
#endif

namespace
{
#if defined(FC_PART_THREAD_SANITIZER)
constexpr bool underThreadSanitizer = true;
#else
constexpr bool underThreadSanitizer = false;
#endif

// ThreadSanitizer cannot see TBB's task handoff, because libtbb is not
// instrumented. On a TBB-built OCCT every parallel algorithm then shows up as
// calloc/free and Standard_Mutex init/lock races between the caller and a
// worker (pipeline 1328, OCCT 7.6.3, Part::classifyCommon). OCCT's own pool
// hands tasks over through pthread conditions, which ThreadSanitizer
// intercepts. makeElementBoolean switches production to that pool on its
// first call. A ThreadSanitizer build switches when Part loads, so a parallel
// algorithm that runs before any makeElementBoolean is checked as well. Every
// other build keeps the pool that OCCT chose.
const bool usesOcctThreads = [] {
    OSD_Parallel::SetUseOcctThreads(underThreadSanitizer || OSD_Parallel::ToUseOcctThreads());
    return OSD_Parallel::ToUseOcctThreads();
}();
}  // namespace

bool Part::booleanRunParallel(bool requested)
{
    // 7.9 mutex race and OCCT 8 myState race. Older versions honor requested.
    return requested && OCC_VERSION_HEX < 0x070900;
}

void Part::setBooleanParallelMode(bool requested)
{
    BOPAlgo_Options::SetParallelMode(booleanRunParallel(requested));
}

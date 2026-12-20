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
#include <OSD_ThreadPool.hxx>
#include <Standard_Version.hxx>

#if defined(__linux__)
# include <sched.h>
#endif

// Policy, races, measurements and retirement rule: BooleanParallel.h.

namespace
{
int processAffinityProcessorCount() noexcept
{
    int count = 0;
#if defined(__linux__)
    cpu_set_t mask;
    CPU_ZERO(&mask);
    if (sched_getaffinity(0, sizeof(mask), &mask) == 0) {
        count = CPU_COUNT(&mask);
    }
#endif
    return count;
}

// Configure OCCT to use its own single process-wide OSD_ThreadPool sized to
// the process's usable CPU affinity mask when Part loads.
//
// Previously, only ThreadSanitizer builds switched OSD_Parallel at load time
// while other builds stayed on TBB until the first makeElementBoolean() call:
//  - oneTBB spawned per-DocumentExecutionLane worker threads and tore them
//    down asynchronously after App::closeDocument() joined the lane.
//  - Nested GeomLib_CheckCurveOnSurface calls inside parallel BOPAlgo runs
//    lazily grew OSD_ThreadPool::DefaultPool() (which sizes itself from
//    sysconf(_SC_NPROCESSORS_ONLN), ignoring sched_getaffinity) whenever
//    outer TBB threads overlapped, producing intermittent +1 thread deltas.
// Routing OSD_Parallel through a single affinity-sized OSD_ThreadPool avoids
// TBB worker churn, keeps ThreadSanitizer visibility on all builds, and lets
// nested Launchers serialize cleanly while the outer Launcher holds the pool.
[[maybe_unused]] const int configuredOcctThreadCount = [] {
    return Part::configureOcctThreadPool();
}();
}  // namespace

int Part::occtThreadPoolSize(int logicalProcessors, int affinityProcessors) noexcept
{
    const int available = logicalProcessors > 0 ? logicalProcessors : 1;
    if (affinityProcessors > 0 && affinityProcessors < available) {
        return affinityProcessors;
    }
    return available;
}

int Part::configureOcctThreadPool()
{
    OSD_Parallel::SetUseOcctThreads(Standard_True);
    const int target = occtThreadPoolSize(
        OSD_Parallel::NbLogicalProcessors(),
        processAffinityProcessorCount());
    const Handle(OSD_ThreadPool)& pool = OSD_ThreadPool::DefaultPool(target);
    if (pool->NbThreads() != target && !pool->IsInUse()) {
        pool->Init(target);
    }
    return pool->NbThreads();
}

bool Part::booleanRunParallel(bool requested)
{
    // 7.9 mutex race and OCCT 8 myState race. Older versions honor requested.
    return requested && OCC_VERSION_HEX < 0x070900;
}

void Part::setBooleanParallelMode(bool requested)
{
    BOPAlgo_Options::SetParallelMode(booleanRunParallel(requested));
}

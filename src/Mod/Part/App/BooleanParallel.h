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

#pragma once

#include <Mod/Part/PartGlobal.h>

namespace Part
{

/**
 * Whether a Boolean-family OCCT algorithm may use OCCT's internal thread pool.
 *
 * @p requested false stays serial on every version. True is honored below
 * OCCT 7.9 and forced serial from 7.9 onward.
 *
 * OCCT 7.9.2 parallel Common races Standard_Mutex construction inside
 * BOPTools_Parallel: pthread_mutex_init on the calling thread against
 * pthread_mutex_lock in libTKBO on a worker, reported by ThreadSanitizer
 * from Part::classifyCommon on pipeline 1288. That mutex is a
 * Standard_Mutex in the 7.9 header and a std::mutex on current OCCT 8
 * master, so the 7.9 finding is not by itself a reason to turn 7.8 off.
 *
 * Pipeline 1328 showed the same init/lock pair, plus calloc/free pairs, on
 * OCCT 7.6.3 from the same caller. All of them went away once OCCT used its
 * own thread pool instead of TBB. ThreadSanitizer cannot see TBB's task
 * handoff, so the 7.9 report may be the same false positive. The 7.9 rule
 * stays until a ThreadSanitizer run on OCCT threads shows otherwise. A
 * ThreadSanitizer build now runs on OCCT threads; see BooleanParallel.cpp.
 *
 * OCCT 8 keeps TopoDS_TShape::myState as a non-atomic uint16_t. setBit is a
 * read-modify-write. Parallel cut, fuse and common race it. Master still
 * has that setBit as of 2026-11 (OCCT 8.0.0-rc5's thread-safety work did
 * not make it atomic). 7.0 through 7.8 store the same flags in a non-atomic
 * Standard_Integer myFlags. Those older versions keep the caller's request:
 * they were the production parallel default, and their only failing
 * ThreadSanitizer run (1328) was the TBB false positive above.
 *
 * On OCCT 7.9.2, 80 overlapping box fuse/common/cut runs were slightly
 * faster serial than parallel (about 595-601 ms serial, 609-660 ms
 * parallel). Eight fuses of two 24-box compounds took 7095 ms serial and
 * 5968 ms parallel. Eight commons of those compounds took 4311 ms serial
 * and 3216 ms parallel. Both modes reported the same child counts. The
 * assembly-scale speedup is why versions below 7.9 stay parallel. The 7.9
 * and 8 races are why those versions stay serial anyway.
 *
 * Retirement: allow true again only for a release whose shape-flag update
 * is atomic, verified with an OCC-only ThreadSanitizer program (parallel
 * cut, fuse and common, zero TopoDS_TShape warnings) and with the FreeCAD
 * ThreadSanitizer proof (Part Cut, Fuse and Common, a PartDesign Pocket, a
 * generalFuse, and a Shape.check(True) BOP check, with no warning whose
 * stack has a BOPAlgo_, BOPTools_ or IntTools_ frame or a TopoDS_TShape
 * frame). Then raise the version bound to that release.
 *
 * @param requested The flag the caller would have passed before this
 *        mitigation. False stays serial.
 */
PartExport bool booleanRunParallel(bool requested = true);

/**
 * Process-wide BOPAlgo_Options parallel default.
 *
 * Every later-constructed BOP algorithm, including algorithms OCCT builds
 * internally (offset, fillet, feature), copies this default into its own
 * RunParallel flag. This is the only FreeCAD call site of
 * BOPAlgo_Options::SetParallelMode. The default is set from
 * booleanRunParallel(). See that comment for which OCCT versions stay
 * serial, the measured cost, and the retirement rule.
 */
PartExport void setBooleanParallelMode(bool requested = true);

/**
 * Target size for OCCT's process-wide OSD_ThreadPool::DefaultPool().
 *
 * Uses @p affinityProcessors when positive and smaller than
 * @p logicalProcessors, and clamps non-positive processor counts to 1.
 */
PartExport int occtThreadPoolSize(int logicalProcessors, int affinityProcessors) noexcept;

/**
 * Route OCCT parallel algorithms through OCCT's own OSD_ThreadPool sized to
 * the process's usable CPU affinity mask, and return the resulting pool size.
 *
 * Called automatically when Part loads so OCCT does not mix per-lane TBB
 * workers with a lazily growing OSD_ThreadPool::DefaultPool() that ignores
 * sched_getaffinity. Leaves an in-use pool untouched.
 */
PartExport int configureOcctThreadPool();

}  // namespace Part

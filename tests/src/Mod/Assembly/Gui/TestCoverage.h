// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#ifdef __linux__
extern "C" [[gnu::weak]] void fcSaveNativeTestCoverage();
#ifdef FC_DIFFCOV_GCOV_DUMP
extern "C" void __gcov_dump();
#endif
#endif

namespace AssemblyGui::Test
{
inline void saveCoverage()
{
#ifdef __linux__
    // When this runner was instrumented, save its executable's own counters.
#ifdef FC_DIFFCOV_GCOV_DUMP
    __gcov_dump();
#endif
    // The diff-coverage runner supplies this hook only for instrumented runs.
    if (fcSaveNativeTestCoverage) {
        fcSaveNativeTestCoverage();
    }
#endif
}
}  // namespace AssemblyGui::Test

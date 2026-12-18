// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#ifdef __linux__
extern "C" [[gnu::weak]] void fcSaveNativeTestCoverage();
#endif

namespace AssemblyGui::Test
{
inline void saveCoverage()
{
#ifdef __linux__
    // The diff-coverage runner supplies this hook only for instrumented runs.
    if (fcSaveNativeTestCoverage) {
        fcSaveNativeTestCoverage();
    }
#endif
}
}  // namespace AssemblyGui::Test

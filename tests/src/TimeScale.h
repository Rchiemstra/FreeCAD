// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <algorithm>
#include <chrono>
#include <cstdlib>

namespace tests
{

/// FREECAD_TEST_TIME_SCALE, or 1 when it is not set.
///
/// Read before main() and not on first use: the first use can be in a second thread, and Helgrind
/// does not see the guard of a function-local static and reports its value as a data race.
inline const long timeScale = [] {
    const char* value = std::getenv("FREECAD_TEST_TIME_SCALE");
    return std::clamp(value ? std::strtol(value, nullptr, 10) : 1L, 1L, 100L);
}();

/// Stretches a deadline by timeScale.
///
/// The Valgrind runner sets it, because the same code takes many times longer there. Use it for
/// deadlines that only a hang should reach: a hang is still caught, just later. Do not use it for
/// short waits that prove that something has not happened yet.
inline std::chrono::milliseconds scaledTimeout(const std::chrono::milliseconds timeout)
{
    return timeout * timeScale;
}

}  // namespace tests

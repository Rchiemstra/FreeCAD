// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <algorithm>
#include <chrono>

namespace App::Internal
{

class RecomputeWaitBackoff
{
public:
    template<typename Sleep>
    void afterPoll(bool progressed, Sleep&& sleep)
    {
        using namespace std::chrono_literals;
        if (progressed) {
            idleDelay = 125us;
        }
        else {
            sleep(idleDelay);
            idleDelay = std::min(idleDelay * 2, 2000us);
        }
    }

private:
    std::chrono::microseconds idleDelay {125};
};

}  // namespace App::Internal

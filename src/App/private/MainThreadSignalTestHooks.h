// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <App/MainThreadSignal.h>

// Test-only interface. The implementation is exported by FreeCADApp only
// when developer tests are enabled; the production class is unchanged.
namespace App::Test
{
struct MainThreadSignalHooks
{
    MainThreadSignalConfig::IsMainThreadFn isMainThread;
    MainThreadSignalConfig::InvokeFn invoke;
    MainThreadSignalConfig::ServiceFn service;
};

[[nodiscard]] AppExport MainThreadSignalHooks currentMainThreadSignalHooks() noexcept;

// Install before test senders start; restore only after they have stopped.
[[nodiscard]] AppExport MainThreadSignalHooks
exchangeMainThreadSignalHooks(MainThreadSignalHooks hooks) noexcept;

class ScopedMainThreadSignalHooks
{
public:
    ScopedMainThreadSignalHooks() noexcept
        : previous(currentMainThreadSignalHooks())
    {}

    ~ScopedMainThreadSignalHooks()
    {
        restore();
    }

    ScopedMainThreadSignalHooks(const ScopedMainThreadSignalHooks&) = delete;
    ScopedMainThreadSignalHooks& operator=(const ScopedMainThreadSignalHooks&) = delete;

    void restore() noexcept
    {
        if (active) {
            (void)exchangeMainThreadSignalHooks(previous);
            active = false;
        }
    }

private:
    MainThreadSignalHooks previous;
    bool active {true};
};
}  // namespace App::Test

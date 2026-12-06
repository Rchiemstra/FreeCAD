// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <App/MainThreadSignal.h>
#include <App/private/MainThreadSignalTestHooks.h>

namespace tests
{

/// Replaces the main-thread hooks for one test and puts the previous ones back.
///
/// Gui::Application installs its hooks once, and all Gui tests of a program share that application.
/// A test that clears the hooks instead of restoring them makes every later test deliver signals on
/// the document's worker thread, where they change live widgets and corrupt Qt's timer list.
class ScopedMainThreadHooks
{
public:
    /// Keeps the service hook that is already installed.
    ScopedMainThreadHooks(
        App::MainThreadSignalConfig::IsMainThreadFn isMainThread,
        App::MainThreadSignalConfig::InvokeFn invoke
    )
        : previous {App::Test::exchangeMainThreadSignalHooks({isMainThread, invoke, nullptr})}
    {
        App::MainThreadSignalConfig::setServiceHook(previous.service);
    }

    ScopedMainThreadHooks(
        App::MainThreadSignalConfig::IsMainThreadFn isMainThread,
        App::MainThreadSignalConfig::InvokeFn invoke,
        App::MainThreadSignalConfig::ServiceFn service
    )
        : previous {App::Test::exchangeMainThreadSignalHooks({isMainThread, invoke, service})}
    {}

    ~ScopedMainThreadHooks()
    {
        static_cast<void>(App::Test::exchangeMainThreadSignalHooks(previous));
    }

    ScopedMainThreadHooks(const ScopedMainThreadHooks&) = delete;
    ScopedMainThreadHooks& operator=(const ScopedMainThreadHooks&) = delete;

private:
    App::Test::MainThreadSignalHooks previous;
};

}  // namespace tests

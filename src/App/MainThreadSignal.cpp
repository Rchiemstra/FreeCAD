// SPDX-License-Identifier: LGPL-2.1-or-later
// SPDX-FileCopyrightText: 2026 Joao Matos
// SPDX-FileNotice: Part of the FreeCAD project.

/******************************************************************************
 *                                                                            *
 *   FreeCAD is free software: you can redistribute it and/or modify          *
 *   it under the terms of the GNU Lesser General Public License as           *
 *   published by the Free Software Foundation, either version 2.1            *
 *   of the License, or (at your option) any later version.                   *
 *                                                                            *
 *   FreeCAD is distributed in the hope that it will be useful,               *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty              *
 *   of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.                  *
 *   See the GNU Lesser General Public License for more details.              *
 *                                                                            *
 *   You should have received a copy of the GNU Lesser General Public         *
 *   License along with FreeCAD. If not, see https://www.gnu.org/licenses     *
 *                                                                            *
 ******************************************************************************/

#include "PreCompiled.h"

#include "MainThreadSignal.h"
#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
#include "private/MainThreadSignalTestHooks.h"
#endif

#include <atomic>
#include <thread>

using namespace App;

namespace
{
// One definition, in one module. The hooks are installed by Gui or by a test
// and read by App, so a per-module copy would silently disconnect the two.
// Function-local statics are equivalent only when they live in this TU; the
// service hook and blocking-invoke depth live here with them.
// Atomics synchronize concurrent reads on document owner threads with hook
// installation/teardown on the main thread.
std::atomic<MainThreadSignalConfig::IsMainThreadFn> gIsMainThread {nullptr};
std::atomic<MainThreadSignalConfig::InvokeFn> gInvoke {nullptr};
std::atomic<MainThreadSignalConfig::ServiceFn> gService {nullptr};
thread_local int gBlockingInvokeDepth {0};
}  // namespace

void MainThreadSignalConfig::setHooks(const IsMainThreadFn isMainThread, const InvokeFn invoke)
{
    gIsMainThread.store(isMainThread, std::memory_order_release);
    gInvoke.store(invoke, std::memory_order_release);
}

void MainThreadSignalConfig::setServiceHook(const ServiceFn service)
{
    gService.store(service, std::memory_order_release);
}

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
App::Test::MainThreadSignalHooks App::Test::currentMainThreadSignalHooks() noexcept
{
    return {
        gIsMainThread.load(std::memory_order_acquire),
        gInvoke.load(std::memory_order_acquire),
        gService.load(std::memory_order_acquire)
    };
}

App::Test::MainThreadSignalHooks
App::Test::exchangeMainThreadSignalHooks(const MainThreadSignalHooks hooks) noexcept
{
    const MainThreadSignalHooks previous {gIsMainThread, gInvoke, gService};
    gIsMainThread = hooks.isMainThread;
    gInvoke = hooks.invoke;
    gService = hooks.service;
    return previous;
}
#endif

bool MainThreadSignalConfig::serviceMarshalledTasks(const std::chrono::milliseconds maxWait)
{
    const auto service = gService.load(std::memory_order_acquire);
    if (service == nullptr) {
        std::this_thread::sleep_for(maxWait);
        return false;
    }
    service(maxWait);
    return true;
}

bool MainThreadSignalConfig::insideBlockingInvoke() noexcept
{
    return gBlockingInvokeDepth > 0;
}

MainThreadSignalConfig::BlockingInvokeScope::BlockingInvokeScope() noexcept
{
    ++gBlockingInvokeDepth;
}

MainThreadSignalConfig::BlockingInvokeScope::~BlockingInvokeScope()
{
    --gBlockingInvokeDepth;
}

bool MainThreadSignalConfig::isMainThread()
{
    const auto fn = gIsMainThread.load(std::memory_order_acquire);
    return fn != nullptr ? fn() : true;
}

bool MainThreadSignalConfig::hasHooks()
{
    return gIsMainThread.load(std::memory_order_acquire) != nullptr
        && gInvoke.load(std::memory_order_acquire) != nullptr;
}

void MainThreadSignalConfig::invoke(std::function<void()>&& fn, const bool blocking)
{
    if (const auto invokeFn = gInvoke.load(std::memory_order_acquire); invokeFn != nullptr) {
        invokeFn(std::move(fn), blocking);
        return;
    }
    fn();
}

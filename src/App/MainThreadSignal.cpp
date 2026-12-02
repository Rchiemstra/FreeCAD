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

#include <thread>

using namespace App;

namespace
{
// One definition, in one module. The hooks are installed by Gui or by a test
// and read by App, so a per-module copy would silently disconnect the two.
// Function-local statics are equivalent only when they live in this TU; the
// service hook and blocking-invoke depth live here with them.
MainThreadSignalConfig::IsMainThreadFn gIsMainThread {nullptr};
MainThreadSignalConfig::InvokeFn gInvoke {nullptr};
MainThreadSignalConfig::ServiceFn gService {nullptr};
thread_local int gBlockingInvokeDepth {0};
}  // namespace

void MainThreadSignalConfig::setHooks(const IsMainThreadFn isMainThread, const InvokeFn invoke)
{
    gIsMainThread = isMainThread;
    gInvoke = invoke;
}

void MainThreadSignalConfig::setServiceHook(const ServiceFn service)
{
    gService = service;
}

#if defined(FREECAD_DOCUMENTFILEWRITER_TEST_API)
App::Test::MainThreadSignalHooks App::Test::currentMainThreadSignalHooks() noexcept
{
    return {gIsMainThread, gInvoke, gService};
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
    if (gService == nullptr) {
        std::this_thread::sleep_for(maxWait);
        return false;
    }
    gService(maxWait);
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
    return gIsMainThread != nullptr ? gIsMainThread() : true;
}

bool MainThreadSignalConfig::hasHooks()
{
    return gIsMainThread != nullptr && gInvoke != nullptr;
}

void MainThreadSignalConfig::invoke(std::function<void()>&& fn, const bool blocking)
{
    if (gInvoke != nullptr) {
        gInvoke(std::move(fn), blocking);
        return;
    }
    fn();
}

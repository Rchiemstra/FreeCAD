// SPDX-License-Identifier: LGPL-2.1-or-later

#pragma once

#include <Gui/GuiPythonGate.h>

#include <Python.h>

#include <chrono>

namespace Gui
{
class GuiPythonGateTestAccess
{
public:
    static void setProbeHook(
        void (*hook)(detail::GilProbePhase),
        std::chrono::milliseconds timeout = std::chrono::milliseconds {2})
    {
        GuiPythonGate::setProbeHook(hook, timeout);
    }

    static PyObject* invokeProbeShutdownAtExit()
    {
        return GuiPythonGate::invokeProbeShutdownAtExitForTest();
    }
};
}  // namespace Gui

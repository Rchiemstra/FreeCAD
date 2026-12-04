// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <App/DocumentRevisionIndex.h>

#include <FCGlobal.h>

#include <chrono>
#include <cstddef>
#include <functional>
#include <string>

namespace App
{
class Document;
class DocumentObject;
}  // namespace App

namespace Gui
{

class ViewProvider;

namespace detail
{
enum class GilProbePhase
{
    Requested,
    Released,
    Completed,
    TimedOut,
    BeforeAcquire,
    BeforeProbeAcquire
};
}  // namespace detail

/** Classification for GUI-side Python admission. */
enum class GuiPythonGateCallbackKind
{
    /** UI-only work that never touches live model state. May be queued. */
    NonModel,
    /** Python document observer delivery using copied value payloads only. */
    ObserverDelivery,
    /** Any callback that may read or mutate live App model state. */
    ModelTouching
};

enum class GuiPythonGateAdmissionResult
{
    Executed,
    Queued,
    RejectedGilBusy,
    RejectedDocumentBusy,
    RejectedUnsupported,
    RejectedNotOnGuiThread
};

struct GuiExport GuiPythonGateAdmissionOutcome
{
    GuiPythonGateAdmissionResult result {GuiPythonGateAdmissionResult::RejectedUnsupported};
    std::string diagnostic;

    [[nodiscard]] bool executed() const noexcept
    {
        return result == GuiPythonGateAdmissionResult::Executed;
    }

    [[nodiscard]] bool queued() const noexcept
    {
        return result == GuiPythonGateAdmissionResult::Queued;
    }
};

/** Pointer-free queued observer notification (no live model references). */
struct GuiExport GuiPythonObserverValueEvent
{
    App::DocumentRevisionIdentityBinding document;
    std::string observerToken;
    std::string eventKind;
    std::string payloadJson;
};

using GuiPythonGateCallback = std::function<void()>;
using GuiPythonObserverValueEventHandler =
    std::function<void(const GuiPythonObserverValueEvent&)>;

/**
 * Central gate for GUI-thread Python entry.
 *
 * Admission on the GUI thread uses a bounded GIL probe, then PyGILState_Ensure.
 * For that gap, Base::GilGuiHandoff makes Base::PyGILStateLocker and
 * Base::PyGILStateRelease yield instead of taking the interpreter. Observer
 * delivery and non-model callbacks are queued off the GUI thread, or when the
 * document lane or the probe says the GIL is busy. Model-touching work on the
 * GUI thread is rejected in those cases.
 *
 * A thread that acquires the interpreter with raw CPython calls, or that
 * restores a saved thread state outside these wrappers, is outside this
 * reservation and can still block the GUI thread's own acquisition.
 */
class GuiExport GuiPythonGate
{
public:
    [[nodiscard]] static GuiPythonGateAdmissionOutcome tryAdmit(
        GuiPythonGateCallbackKind kind,
        GuiPythonGateCallback callback,
        const App::Document* document = nullptr);

    /** Run deferred non-model callbacks when the GIL is available. */
    [[nodiscard]] static std::size_t pumpQueuedCallbacks(std::size_t maxCallbacks = 8);

    [[nodiscard]] static bool gilAvailableForNonBlockingAcquire() noexcept;

    [[nodiscard]] static bool documentModelIngressAvailable(
        const App::Document& document) noexcept;

    [[nodiscard]] static GuiPythonGateAdmissionOutcome verifyFeaturePythonExecution(
        const App::DocumentObject& object);

    [[nodiscard]] static GuiPythonGateAdmissionOutcome verifyViewProviderPythonExecution(
        const ViewProvider& provider);

    static void enqueueObserverValueEvent(GuiPythonObserverValueEvent event);

    /** Optional delivery sink for queued pointer-free observer value events. */
    static void setObserverValueEventHandler(GuiPythonObserverValueEventHandler handler);

    /**
     * Stop admitting probes and join the helper while Python is still alive.
     * A caller that holds the GIL must already have released it, or this
     * method releases and restores that state around the join.
     */
    static void shutdownProbeService();

    /**
     * Register shutdownProbeService with Python's atexit module.
     * A host that imports FreeCADGui never calls App::Application::destruct,
     * so the CleanupProcess hook does not run. atexit runs from Py_FinalizeEx
     * while the interpreter can still release the GIL. Py_AtExit runs only
     * after that, which is too late to join the helper.
     */
    static void registerProbeShutdownAtExit();

private:
    friend class GuiPythonGateTestAccess;
    static void setProbeHook(void (*hook)(detail::GilProbePhase), std::chrono::milliseconds timeout);
    static void setScheduledPumpHook(void (*hook)(std::size_t));
};

}  // namespace Gui

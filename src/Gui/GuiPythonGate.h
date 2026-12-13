// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once

#include <App/DocumentRevisionIndex.h>

#include <FCGlobal.h>

#include <chrono>
#include <cstddef>
#include <functional>
#include <string>

struct _object;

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
/** Observable points of the GUI-side GIL probe, used by the regression tests. */
enum class GilProbePhase
{
    /** An admission reserved the handoff and published its probe request. */
    Requested,
    /** The probe helper is about to enter PyGILState_Ensure. */
    ProbeBeforeAcquire,
    /** The probe helper released the GIL after its probe. */
    Released,
    /** The probe helper published the successful probe result. */
    ProbeReady,
    /** An admission woke with a successful probe and is about to check shutdown. */
    BeforeAdmit,
    /** An admitted caller is about to enter PyGILState_Ensure. */
    BeforeAcquire,
    /** A shutdown caller is joining the helper. */
    ShutdownStarted,
    /** A concurrent shutdown caller is waiting for the joining caller. */
    ShutdownWaitEntered,
    /** Shutdown is waiting for admitted callers to leave PyGILState_Ensure. */
    ShutdownWaitsAdmitted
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
 * Checks document and GIL availability before acquisition. Observer delivery
 * and non-model callbacks that wrap GUI Python objects are queued when called
 * off the GUI thread (or when the GIL is held by document Python).
 * Model-touching work on the GUI thread is rejected immediately when the
 * document lane or GIL is busy. The native GUI event loop never blocks waiting
 * for the GIL.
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
     * Stop admitting GIL probes, join the helper thread and leave the service
     * permanently closed. Must run before Python is finalized. If the caller
     * holds the GIL it is released across the join, because a helper already
     * inside PyGILState_Ensure needs it to make progress.
     */
    static void shutdownProbeService();

    /**
     * Register shutdownProbeService with Python's atexit module so a host that
     * finalizes the interpreter without App::Application::destruct still joins
     * the helper while Python can run its exit callbacks.
     */
    static void registerProbeShutdownAtExit();

private:
    friend class GuiPythonGateTestAccess;
    static void setProbeHook(void (*hook)(detail::GilProbePhase), std::chrono::milliseconds timeout);
    static _object* invokeProbeShutdownAtExitForTest();
};

}  // namespace Gui

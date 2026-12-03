// SPDX-License-Identifier: LGPL-2.1-or-later

#include "GuiPythonGate.h"

#include <App/Application.h>
#include <App/Document.h>
#include <App/DocumentExecutionLane.h>
#include <App/DocumentObject.h>
#include <App/DocumentWouldBlock.h>
#include <Base/Interpreter.h>

#include "Utilities.h"
#include "ViewProvider.h"

#include <Python.h>

#include <QCoreApplication>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace Gui
{
namespace
{

using detail::GilProbePhase;
std::atomic<void (*)(GilProbePhase)> g_probeHook {nullptr};
std::atomic<void (*)(bool, bool, bool)> g_completionHook {nullptr};
std::atomic<std::chrono::milliseconds> g_probeTimeout {std::chrono::milliseconds(2)};
std::atomic<void (*)(std::size_t)> g_scheduledPumpHook {nullptr};
std::mutex g_queueMutex;
bool g_pumpScheduled {false};
std::deque<GuiPythonGateCallback> g_deferredCallbacks;
std::deque<GuiPythonObserverValueEvent> g_deferredObserverEvents;
GuiPythonObserverValueEventHandler g_observerHandler;

bool anyDocumentExecutionLaneBusy() noexcept
{
    for (auto* document : App::GetApplication().getDocuments()) {
        if (!document) {
            continue;
        }
        const auto* lane = document->executionLane();
        if (lane && !lane->isIdle()) {
            return true;
        }
    }
    return false;
}

void notifyProbeHook(GilProbePhase phase)
{
    if (auto hook = g_probeHook.load()) {
        hook(phase);
    }
}

/**
 * M6: Single long-lived GIL probe thread.
 *
 * Replaces the per-attempt OrphanGilProbe approach. Only one probe is in
 * flight at a time: concurrent callers receive false immediately instead of
 * piling up blocked threads.
 *
 * Handshake: the probe calls PyGILState_Ensure(), then immediately releases
 * and signals the GUI thread. The GUI calls PyGILState_Ensure() right after
 * waking, minimising the check-then-act window without needing CPython
 * internals.
 */
class GilProbeService
{
public:
    GilProbeService() : _thread([this] { threadMain(); }) {}

    ~GilProbeService()
    {
        {
            std::lock_guard<std::mutex> lock(_mutex);
            _shutdown = true;
            _settledCv.notify_all();
        }
        _cv.notify_one();
        if (_thread.joinable()) {
            _thread.join();
        }
    }

    /**
     * Block until the latest published generation has finished its completion
     * hooks. onWait runs only when that generation is still in flight. When no
     * request has been published, the settled generation already matches and
     * the wait returns without blocking.
     */
    bool waitUntilSettled(void (*onWait)(), const std::chrono::milliseconds timeout)
    {
        std::unique_lock<std::mutex> lock(_mutex);
        auto published = _generation;
        if (_settledGeneration < published && !_shutdown && onWait) {
            lock.unlock();
            onWait();
            lock.lock();
            published = _generation;
        }
        return _settledCv.wait_for(lock, timeout, [this, &published] {
            return _settledGeneration >= published || _shutdown;
        });
    }

    /**
     * Probe whether the GIL is available within @p timeout. On success the
     * GIL is now held by the calling thread (*outState from PyGILState_Ensure).
     * Returns false if the probe timed out, the probe is busy, or Python is
     * not initialised.
     *
     * The handoff is reserved before the request is published, so a
     * PyGILStateRelease cannot restore in the gap between waking the probe and
     * the reservation. A timed-out request stays busy until the helper
     * acknowledges it, and only that request's generation can be consumed.
     */
    bool tryAcquire(PyGILState_STATE* outState,
                    const std::chrono::milliseconds timeout) noexcept
    {
        std::uint64_t myGeneration = 0;
        {
            std::lock_guard<std::mutex> lock(_mutex);
            if (_busy || _shutdown) {
                return false;
            }
            Base::GilGuiHandoff::reserve();
            ++_generation;
            myGeneration = _generation;
            _cancelled = false;
            _busy = true;
            _probeReady = false;
            _probeResult = false;
        }
        struct ReleaseHandoff
        {
            ~ReleaseHandoff()
            {
                Base::GilGuiHandoff::release();
            }
        } releaseHandoff;
        _cv.notify_one();
        notifyProbeHook(GilProbePhase::Requested);

        bool ready = false;
        bool accepted = false;
        {
            std::unique_lock<std::mutex> lock(_mutex);
            ready = _cv.wait_for(lock, timeout, [this] { return _probeReady; });
            accepted = ready && _probeResult && !_cancelled && _generation == myGeneration;
            if (!accepted && _generation == myGeneration && _busy) {
                // The helper can still be inside Ensure, or between its release
                // and this result. Leave the slot occupied until it notices.
                _cancelled = true;
            }
        }
        if (!ready) {
            notifyProbeHook(GilProbePhase::TimedOut);
        }
        if (!accepted) {
            return false;
        }

        notifyProbeHook(GilProbePhase::BeforeAcquire);
        // Probe has acquired and released the GIL; call Ensure now on our thread.
        *outState = PyGILState_Ensure();

        {
            std::lock_guard<std::mutex> lock(_mutex);
            if (_generation == myGeneration) {
                _busy = false;
                _cancelled = false;
            }
        }
        _cv.notify_one();
        return true;
    }

private:
    void markSettled(std::uint64_t generation)
    {
        if (generation > _settledGeneration) {
            _settledGeneration = generation;
        }
        _settledCv.notify_all();
    }

    void threadMain()
    {
        while (true) {
            std::uint64_t generation = 0;
            {
                std::unique_lock<std::mutex> lock(_mutex);
                _cv.wait(lock, [this] { return _busy || _shutdown; });
                if (auto hook = g_probeHook.load(); hook && !_shutdown) {
                    lock.unlock();
                    hook(GilProbePhase::BeforeConsume);
                    lock.lock();
                }
                if (_shutdown) {
                    _settledCv.notify_all();
                    break;
                }
                generation = _generation;
            }

            if (!Py_IsInitialized()) {
                // Python already finalized; cannot acquire GIL.
                {
                    std::lock_guard<std::mutex> lock(_mutex);
                    if (_generation == generation) {
                        _probeResult = false;
                        _probeReady = true;
                        _busy = false;
                        _cancelled = false;
                    }
                    markSettled(generation);
                }
                _cv.notify_one();
                continue;
            }

            PyGILState_STATE probeState = PyGILState_Ensure();
            PyGILState_Release(probeState);
            notifyProbeHook(GilProbePhase::Released);

            bool cancelled = false;
            {
                std::lock_guard<std::mutex> lock(_mutex);
                if (_generation == generation) {
                    cancelled = _cancelled;
                    if (cancelled) {
                        _probeResult = false;
                        _probeReady = true;
                        _busy = false;
                        _cancelled = false;
                    }
                    else {
                        _probeResult = true;
                        _probeReady = true;
                    }
                }
                else {
                    cancelled = true;
                }
            }
            _cv.notify_one();
            notifyProbeHook(GilProbePhase::Completed);

            // The caller can finish and publish a new request before the helper
            // observes the slot becoming idle. Settle only the generation this
            // pass finished, after its completion hooks have returned.
            if (!cancelled) {
                std::unique_lock<std::mutex> lock(_mutex);
                const auto canAdvance = [this, generation] {
                    return _shutdown || !_busy || _generation != generation;
                };
                if (auto hook = g_completionHook.load()) {
                    hook(_busy, _generation != generation, canAdvance());
                }
                _cv.wait(lock, canAdvance);
                markSettled(generation);
            }
            else {
                std::lock_guard<std::mutex> lock(_mutex);
                markSettled(generation);
            }
        }
    }

    std::mutex _mutex;
    std::condition_variable _cv;
    std::condition_variable _settledCv;
    bool _busy {false};
    bool _shutdown {false};
    bool _cancelled {false};
    bool _probeReady {false};
    bool _probeResult {false};
    std::uint64_t _generation {0};
    std::uint64_t _settledGeneration {0};
    // Declared last so all state members are initialized before the constructor starts the thread.
    std::thread _thread;
};

GilProbeService& gilProbeService()
{
    static GilProbeService instance;
    return instance;
}

bool tryAcquireGilWithoutBlocking(PyGILState_STATE* state) noexcept
{
    return gilProbeService().tryAcquire(state, g_probeTimeout.load());
}

/**
 * GIL ownership for GUI admission.
 *
 * On the GUI thread, do not block while a document lane is pumping Qt. When
 * lanes are idle and pumping is inactive, a bounded probe acquires the GIL.
 * That probe does not cover a raw CPython acquisition that wins after the
 * probe releases. Off the GUI thread, PyGILState_Ensure is used only when
 * every document lane is idle.
 */
class GilTryLock
{
public:
    explicit GilTryLock(const bool acquire)
    {
        if (!Py_IsInitialized()) {
            _owns = true;
            return;
        }
        if (PyGILState_Check()) {
            _owns = true;
            return;
        }
        if (!acquire) {
            return;
        }
        const bool onGui = App::DocumentWouldBlock::isGuiThread();
        if (onGui) {
            if (App::documentExecutionLaneGuiDispatchPumpActive()) {
                return;
            }
            if (anyDocumentExecutionLaneBusy()) {
                return;
            }
            if (!tryAcquireGilWithoutBlocking(&_state)) {
                return;
            }
            _owns = true;
            _usedEnsure = true;
            return;
        }
        if (anyDocumentExecutionLaneBusy()) {
            return;
        }
        _state = PyGILState_Ensure();
        _owns = true;
        _usedEnsure = true;
    }

    ~GilTryLock()
    {
        if (!_owns) {
            return;
        }
        if (_usedEnsure) {
            PyGILState_Release(_state);
        }
    }

    [[nodiscard]] bool owns() const noexcept
    {
        return _owns;
    }

    GilTryLock(const GilTryLock&) = delete;
    GilTryLock& operator=(const GilTryLock&) = delete;

private:
    PyGILState_STATE _state {};
    bool _owns {false};
    bool _usedEnsure {false};
};

GuiPythonGateAdmissionOutcome makeOutcome(
    const GuiPythonGateAdmissionResult result,
    const char* diagnostic = nullptr)
{
    GuiPythonGateAdmissionOutcome outcome;
    outcome.result = result;
    if (diagnostic) {
        outcome.diagnostic = diagnostic;
    }
    return outcome;
}

void runWithGil(GuiPythonGateCallback& callback)
{
    if (!Py_IsInitialized()) {
        callback();
        return;
    }
    if (PyGILState_Check()) {
        callback();
        return;
    }
    Base::PyGILStateLocker lock;
    callback();
}

void scheduleQueuedCallbackPump(int delayMs = 0);

bool queueCallback(GuiPythonGateCallback callback)
{
    {
        std::lock_guard lock(g_queueMutex);
        g_deferredCallbacks.push_back(std::move(callback));
    }
    scheduleQueuedCallbackPump();
    return true;
}

void deliverObserverEvent(const GuiPythonObserverValueEvent& event)
{
    GuiPythonObserverValueEventHandler handler;
    {
        std::lock_guard lock(g_queueMutex);
        handler = g_observerHandler;
    }
    if (handler) {
        handler(event);
    }
}

void scheduleQueuedCallbackPump(int delayMs)
{
    // One outstanding timer. Callers enqueue outside this lock, then arm it.
    if (!QCoreApplication::instance()) {
        return;
    }
    {
        std::lock_guard lock(g_queueMutex);
        if (g_pumpScheduled || (g_deferredCallbacks.empty() && g_deferredObserverEvents.empty())) {
            return;
        }
        g_pumpScheduled = true;
    }
    scheduleGuiSingleShot(delayMs, []() {
        {
            std::lock_guard lock(g_queueMutex);
            g_pumpScheduled = false;
        }
        const auto processed = GuiPythonGate::pumpQueuedCallbacks(64);
        if (auto hook = g_scheduledPumpHook.load()) {
            hook(processed);
        }
    });
}

}  // namespace

void GuiPythonGate::setProbeHook(void (*hook)(detail::GilProbePhase), std::chrono::milliseconds timeout)
{
    g_probeTimeout.store(timeout);
    g_probeHook.store(hook);
}

bool GuiPythonGate::waitForProbeIdle(void (*onWait)(), const std::chrono::milliseconds timeout)
{
    // A cancelled probe blocks in PyGILState_Ensure until this thread drops the GIL.
    std::unique_ptr<Base::PyGILStateRelease> releaseGil;
    if (Py_IsInitialized() && PyGILState_Check()) {
        releaseGil = std::make_unique<Base::PyGILStateRelease>();
    }
    return gilProbeService().waitUntilSettled(onWait, timeout);
}

void GuiPythonGate::setCompletionHook(void (*hook)(bool, bool, bool))
{
    g_completionHook.store(hook);
}

void GuiPythonGate::setScheduledPumpHook(void (*hook)(std::size_t))
{
    g_scheduledPumpHook.store(hook);
}

bool GuiPythonGate::gilAvailableForNonBlockingAcquire() noexcept
{
    if (!Py_IsInitialized()) {
        return true;
    }
    if (PyGILState_Check()) {
        return true;
    }
    if (App::DocumentWouldBlock::isGuiThread()
        && App::documentExecutionLaneGuiDispatchPumpActive()) {
        return false;
    }
    return !anyDocumentExecutionLaneBusy();
}

bool GuiPythonGate::documentModelIngressAvailable(const App::Document& document) noexcept
{
    const auto* lane = document.executionLane();
    if (!lane) {
        return true;
    }
    return lane->isIdle();
}

GuiPythonGateAdmissionOutcome GuiPythonGate::verifyFeaturePythonExecution(
    const App::DocumentObject& object)
{
    if (!object.requiresDocumentThreadExecutionDeclaration()) {
        return makeOutcome(GuiPythonGateAdmissionResult::Executed);
    }
    if (!object.declaresDocumentThreadExecution()) {
        return makeOutcome(
            GuiPythonGateAdmissionResult::RejectedUnsupported,
            "Python feature must declare supportsDocumentThreadExecution() before lane execution");
    }
    return makeOutcome(GuiPythonGateAdmissionResult::Executed);
}

GuiPythonGateAdmissionOutcome GuiPythonGate::verifyViewProviderPythonExecution(
    const ViewProvider& provider)
{
    if (!provider.requiresAsyncPresentationDeclaration()) {
        return makeOutcome(GuiPythonGateAdmissionResult::Executed);
    }
    if (!provider.declaresAsyncPresentation()) {
        return makeOutcome(
            GuiPythonGateAdmissionResult::RejectedUnsupported,
            "Python view provider must declare supportsAsyncPresentation() before async GUI "
            "presentation");
    }
    return makeOutcome(GuiPythonGateAdmissionResult::Executed);
}

void GuiPythonGate::enqueueObserverValueEvent(GuiPythonObserverValueEvent event)
{
    {
        std::lock_guard lock(g_queueMutex);
        g_deferredObserverEvents.push_back(std::move(event));
    }
    // Always nudge a GUI pump. Off-thread admissions otherwise wait for an
    // unrelated MainWindow tick; on-thread GIL-busy queues need a later pass.
    scheduleQueuedCallbackPump();
}

void GuiPythonGate::setObserverValueEventHandler(GuiPythonObserverValueEventHandler handler)
{
    std::lock_guard lock(g_queueMutex);
    g_observerHandler = std::move(handler);
}

GuiPythonGateAdmissionOutcome GuiPythonGate::tryAdmit(
    GuiPythonGateCallbackKind kind,
    GuiPythonGateCallback callback,
    const App::Document* document)
{
    if (!callback) {
        return makeOutcome(GuiPythonGateAdmissionResult::RejectedUnsupported,
                           "GuiPythonGate callback is empty");
    }

    // Observer / UI Python wraps Gui::Document and ViewProviderDocumentObject
    // Python objects. Those getPyObject paths require the GUI thread; never
    // invoke them from the document owner. Queue pointer-free value events
    // (ObserverDelivery) or the callback itself (NonModel) for later pump.
    if (!App::DocumentWouldBlock::isGuiThread()) {
        if (kind == GuiPythonGateCallbackKind::ObserverDelivery) {
            return makeOutcome(
                GuiPythonGateAdmissionResult::Queued,
                "observer delivery deferred to the GUI thread");
        }
        if (kind == GuiPythonGateCallbackKind::NonModel) {
            queueCallback(std::move(callback));
            return makeOutcome(
                GuiPythonGateAdmissionResult::Queued,
                "non-model Python callback deferred to the GUI thread");
        }
        // ModelTouching on an owner/worker thread may run with the GIL.
        runWithGil(callback);
        return makeOutcome(GuiPythonGateAdmissionResult::Executed);
    }

    if (kind == GuiPythonGateCallbackKind::ModelTouching) {
        if (document && !documentModelIngressAvailable(*document)) {
            return makeOutcome(
                GuiPythonGateAdmissionResult::RejectedDocumentBusy,
                "document execution lane is busy");
        }
        GilTryLock gilLock(true);
        if (!gilLock.owns()) {
            return makeOutcome(
                GuiPythonGateAdmissionResult::RejectedGilBusy,
                "GUI Python cannot wait for the GIL while document Python is running");
        }
        callback();
        return makeOutcome(GuiPythonGateAdmissionResult::Executed);
    }

    if (kind == GuiPythonGateCallbackKind::ObserverDelivery) {
        if (!gilAvailableForNonBlockingAcquire()) {
            return makeOutcome(GuiPythonGateAdmissionResult::Queued,
                               "observer delivery deferred until the GIL is available");
        }
        GilTryLock gilLock(true);
        if (!gilLock.owns()) {
            return makeOutcome(GuiPythonGateAdmissionResult::Queued,
                               "observer delivery deferred until the GIL is available");
        }
        callback();
        return makeOutcome(GuiPythonGateAdmissionResult::Executed);
    }

    // NonModel
    if (!gilAvailableForNonBlockingAcquire()) {
        queueCallback(std::move(callback));
        return makeOutcome(GuiPythonGateAdmissionResult::Queued,
                           "non-model Python callback deferred until the GIL is available");
    }
    GilTryLock gilLock(true);
    if (!gilLock.owns()) {
        queueCallback(std::move(callback));
        return makeOutcome(GuiPythonGateAdmissionResult::Queued,
                           "non-model Python callback deferred until the GIL is available");
    }
    callback();
    return makeOutcome(GuiPythonGateAdmissionResult::Executed);
}

std::size_t GuiPythonGate::pumpQueuedCallbacks(const std::size_t maxCallbacks)
{
    if (!App::DocumentWouldBlock::isGuiThread()) {
        return 0;
    }

    std::size_t processed = 0;
    if (gilAvailableForNonBlockingAcquire()) {
        while (processed < maxCallbacks) {
            GuiPythonGateCallback callback;
            {
                std::lock_guard lock(g_queueMutex);
                if (g_deferredCallbacks.empty()) {
                    break;
                }
                callback = std::move(g_deferredCallbacks.front());
                g_deferredCallbacks.pop_front();
            }
            if (!callback) {
                continue;
            }
            GilTryLock gilLock(true);
            if (!gilLock.owns()) {
                std::lock_guard lock(g_queueMutex);
                g_deferredCallbacks.push_front(std::move(callback));
                break;
            }
            callback();
            ++processed;
        }

        while (processed < maxCallbacks) {
            GuiPythonObserverValueEvent event;
            {
                std::lock_guard lock(g_queueMutex);
                if (g_deferredObserverEvents.empty()) {
                    break;
                }
                event = std::move(g_deferredObserverEvents.front());
                g_deferredObserverEvents.pop_front();
            }
            GilTryLock gilLock(true);
            if (!gilLock.owns()) {
                std::lock_guard lock(g_queueMutex);
                g_deferredObserverEvents.push_front(std::move(event));
                break;
            }
            deliverObserverEvent(event);
            ++processed;
        }
    }

    if (maxCallbacks > 0) {
        bool pending = false;
        {
            std::lock_guard lock(g_queueMutex);
            pending = !g_deferredCallbacks.empty() || !g_deferredObserverEvents.empty();
        }
        if (pending) {
            // A full batch still has work, so run again immediately. A short pass
            // or a failed admission waits briefly for the holder to drop the GIL.
            scheduleQueuedCallbackPump(processed >= maxCallbacks ? 0 : 10);
        }
    }

    return processed;
}

}  // namespace Gui

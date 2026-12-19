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
#include <cstddef>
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
constexpr int kQueuedCallbackRearmDelayMs = 50;
constexpr std::size_t kScheduledPumpBatchSize = 64;
std::atomic<void (*)(GilProbePhase)> g_probeHook {nullptr};
std::atomic<std::chrono::milliseconds::rep> g_probeTimeoutMs {2};
std::mutex g_queueMutex;
std::deque<GuiPythonGateCallback> g_deferredCallbacks;
std::deque<GuiPythonObserverValueEvent> g_deferredObserverEvents;
GuiPythonObserverValueEventHandler g_observerHandler;
bool g_pumpScheduled {false};

void notifyProbeHook(GilProbePhase phase)
{
    if (auto hook = g_probeHook.load(std::memory_order_acquire)) {
        hook(phase);
    }
}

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
        shutdown();
    }

    /**
     * Close admission permanently and join the helper. Every caller returns
     * only after the join is complete. The join itself runs outside _mutex so
     * the helper can observe _shutdown and leave its waits; concurrent callers
     * wait on a completion barrier instead of seeing the swapped-out _thread.
     */
    void shutdown()
    {
        std::thread worker;
        bool waitForCompletion = false;
        {
            std::unique_lock<std::mutex> lock(_mutex);
            if (_shutdownComplete) {
                return;
            }
            _shutdown = true;
            if (_shutdownInProgress) {
                waitForCompletion = true;
            }
            else {
                _shutdownInProgress = true;
                worker.swap(_thread);
            }
        }
        if (waitForCompletion) {
            notifyProbeHook(detail::GilProbePhase::ShutdownWaitEntered);
            std::unique_lock<std::mutex> lock(_mutex);
            _shutdownCv.wait(lock, [this] { return _shutdownComplete; });
            return;
        }

        _cv.notify_all();
        if (worker.joinable()) {
            notifyProbeHook(detail::GilProbePhase::ShutdownStarted);
            worker.join();
        }
        {
            std::unique_lock<std::mutex> lock(_mutex);
            if (_admittedCallers != 0) {
                lock.unlock();
                notifyProbeHook(detail::GilProbePhase::ShutdownWaitsAdmitted);
                lock.lock();
                _admittedCv.wait(lock, [this] { return _admittedCallers == 0; });
            }
            _shutdownComplete = true;
        }
        _shutdownCv.notify_all();
    }

    /**
     * Probe whether the GIL is available within @p timeout. On success the
     * GIL is now held by the calling thread (*outState from PyGILState_Ensure).
     * Returns false if the probe timed out, the probe is busy, or Python is
     * not initialised.
     */
    bool tryAcquire(PyGILState_STATE* outState,
                    const std::chrono::milliseconds timeout) noexcept
    {
        {
            std::lock_guard<std::mutex> lock(_mutex);
            if (_busy || _shutdown) {
                return false;
            }
            // Reserve before publishing the request. A worker that restores a
            // saved thread state after the notification but before this
            // reservation would hold the GIL and defeat the handoff.
            Base::GilGuiHandoff::reserve();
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

        bool signalled = false;
        bool probeSucceeded = false;
        {
            std::unique_lock<std::mutex> lock(_mutex);
            signalled = _cv.wait_for(lock, timeout, [this] { return _probeReady || _shutdown; });
            probeSucceeded = signalled && _probeReady && _probeResult && !_shutdown;
            if (!probeSucceeded) {
                _busy = false;
            }
        }
        if (!probeSucceeded) {
            _cv.notify_one();
            return false;
        }

        notifyProbeHook(GilProbePhase::BeforeAdmit);
        // Probe has acquired and released the GIL; call Ensure now on our thread.
        // Shutdown may have started after the wait, so refuse the entry while
        // the interpreter is still guaranteed to be alive.
        {
            std::lock_guard<std::mutex> lock(_mutex);
            if (_shutdown) {
                _busy = false;
                _cv.notify_one();
                return false;
            }
            ++_admittedCallers;
        }
        notifyProbeHook(GilProbePhase::BeforeAcquire);
        *outState = PyGILState_Ensure();

        {
            std::lock_guard<std::mutex> lock(_mutex);
            --_admittedCallers;
            _busy = false;
        }
        _admittedCv.notify_all();
        _cv.notify_one();
        return true;
    }

private:
    void threadMain()
    {
        while (true) {
            {
                std::unique_lock<std::mutex> lock(_mutex);
                _cv.wait(lock, [this] { return _busy || _shutdown; });
                if (_shutdown) {
                    break;
                }
            }

            if (!Py_IsInitialized()) {
                // Python already finalized; cannot acquire GIL.
                std::lock_guard<std::mutex> lock(_mutex);
                _probeResult = false;
                _probeReady = true;
                _busy = false;
                _cv.notify_one();
                continue;
            }

            notifyProbeHook(GilProbePhase::ProbeBeforeAcquire);
            PyGILState_STATE probeState = PyGILState_Ensure();
            PyGILState_Release(probeState);
            notifyProbeHook(GilProbePhase::Released);

            {
                std::lock_guard<std::mutex> lock(_mutex);
                _probeResult = true;
                _probeReady = true;
            }
            _cv.notify_one();
            notifyProbeHook(GilProbePhase::ProbeReady);

            // Wait briefly for the caller to acquire before accepting a new request.
            {
                std::unique_lock<std::mutex> lock(_mutex);
                _cv.wait_for(lock, std::chrono::milliseconds(50),
                             [this] { return !_busy || _shutdown; });
            }
        }
    }

    std::mutex _mutex;
    std::condition_variable _cv;
    std::condition_variable _shutdownCv;
    std::condition_variable _admittedCv;
    std::size_t _admittedCallers {0};
    bool _busy {false};
    bool _shutdown {false};
    bool _shutdownInProgress {false};
    bool _shutdownComplete {false};
    bool _probeReady {false};
    bool _probeResult {false};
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
    return gilProbeService().tryAcquire(state, std::chrono::milliseconds(g_probeTimeoutMs.load()));
}

}  // namespace

void GuiPythonGate::shutdownProbeService()
{
    GilProbeService& service = gilProbeService();
    // Finalization restores the main thread state directly. Join the helper
    // only after this thread has dropped the GIL, then put that state back.
    if (Py_IsInitialized() && PyGILState_Check()) {
        PyThreadState* saved = PyEval_SaveThread();
        service.shutdown();
        PyEval_RestoreThread(saved);
        return;
    }
    service.shutdown();
}

namespace
{
PyObject* callShutdownProbeAtExit(PyObject* /*self*/, PyObject* /*args*/)
{
    GuiPythonGate::shutdownProbeService();
    return Py_NewRef(Py_None);
}

PyMethodDef makeShutdownProbeAtExitDef()
{
    PyMethodDef definition {};
    definition.ml_name = "_gui_shutdown_probe_service";
    definition.ml_meth = &callShutdownProbeAtExit;
    definition.ml_flags = METH_NOARGS;
    definition.ml_doc = nullptr;
    return definition;
}

PyMethodDef& callShutdownProbeAtExitDef()
{
    static PyMethodDef definition = makeShutdownProbeAtExitDef();
    return definition;
}
}  // namespace

PyObject* GuiPythonGate::invokeProbeShutdownAtExitForTest()
{
    return callShutdownProbeAtExit(nullptr, nullptr);
}

void GuiPythonGate::registerProbeShutdownAtExit()
{
    if (!Py_IsInitialized()) {
        return;
    }
    // initApplication runs both with the GIL held (FreeCADGui import) and
    // after InterpreterSingleton::init has released it (MainGui).
    Base::PyGILStateLocker lock;

    PyObject* atexit = PyImport_ImportModule("atexit");
    if (!atexit) {
        throw Base::PyException();
    }
    PyObject* callback = PyCFunction_New(&callShutdownProbeAtExitDef(), nullptr);
    if (!callback) {
        Py_DecRef(atexit);
        throw Base::PyException();
    }
    PyObject* registered = PyObject_CallMethod(atexit, "register", "O", callback);
    Py_DecRef(callback);
    Py_DecRef(atexit);
    if (!registered) {
        throw Base::PyException();
    }
    Py_DecRef(registered);
}

namespace
{

/**
 * Non-blocking GIL ownership for GUI admission.
 *
 * On the GUI thread, never block on the GIL while dispatchToOwner is pumping
 * Qt (deadlock with BlockingQueued MainThreadSignal). When lanes are idle and
 * pumping is inactive, acquire via a non-blocking probe (Python 3.12+) or
 * PyEval_TryAcquireLock (older). Off the GUI thread, PyGILState_Ensure is used
 * only when every document lane is idle.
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

void scheduleQueuedCallbackPump(const int delayMs = 0)
{
    {
        std::lock_guard lock(g_queueMutex);
        if (!QCoreApplication::instance()) {
            g_pumpScheduled = false;
            return;
        }
        if (g_pumpScheduled || (g_deferredCallbacks.empty() && g_deferredObserverEvents.empty())) {
            return;
        }
        g_pumpScheduled = true;
    }
    scheduleGuiSingleShot(delayMs, [] {
        {
            std::lock_guard lock(g_queueMutex);
            g_pumpScheduled = false;
        }
        // The timer is bound to the Qt application, which cancels delivery on destruction.
        if (!App::DocumentWouldBlock::isGuiThread()) {
            return;
        }
        static_cast<void>(GuiPythonGate::pumpQueuedCallbacks(kScheduledPumpBatchSize));
        // Retry only while work remains, including after a busy GIL or a full batch.
        scheduleQueuedCallbackPump(kQueuedCallbackRearmDelayMs);
    });
}

bool queueCallback(GuiPythonGateCallback callback)
{
    std::lock_guard lock(g_queueMutex);
    g_deferredCallbacks.push_back(std::move(callback));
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

}  // namespace

void GuiPythonGate::setProbeHook(
    void (*hook)(detail::GilProbePhase),
    const std::chrono::milliseconds timeout)
{
    g_probeTimeoutMs.store(timeout.count(), std::memory_order_release);
    g_probeHook.store(hook, std::memory_order_release);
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
            scheduleQueuedCallbackPump();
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
        scheduleQueuedCallbackPump();
        return makeOutcome(GuiPythonGateAdmissionResult::Queued,
                           "non-model Python callback deferred until the GIL is available");
    }
    GilTryLock gilLock(true);
    if (!gilLock.owns()) {
        queueCallback(std::move(callback));
        scheduleQueuedCallbackPump();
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
    if (!gilAvailableForNonBlockingAcquire()) {
        return 0;
    }

    std::size_t processed = 0;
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

    return processed;
}

}  // namespace Gui

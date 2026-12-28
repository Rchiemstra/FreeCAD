// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <QApplication>
#include <QEvent>
#include <QScopeGuard>
#include <QThread>
#include <QTimer>

#include <App/Application.h>
#include <App/Document.h>
#include <App/DocumentCommandHandle.h>
#include <App/DocumentExecutionLane.h>
#include <App/DocumentObject.h>
#include <App/MainThreadSignal.h>
#include <App/RecomputeHandle.h>
#include <Base/Interpreter.h>
#include <Gui/Application.h>
#include <Gui/Document.h>
#include <Gui/DocumentObserverPython.h>
#include <Gui/GuiPythonGate.h>
#include <Gui/ViewProvider.h>
#include <Gui/ViewProviderDocumentObject.h>
#include "GuiPythonGateTestAccess.h"
#include "QtApplicationEnvironment.h"

#include <Python.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;

namespace Gui {
class DocumentObserverPythonLifetimeTestAccess
{
public:
    static std::string token(PyObject* object)
    { return DocumentObserverPython::observerTokenForTest(object); }
};
}

namespace App::Internal
{
class DocumentCollaborationServiceTestAccess
{
public:
    static void setPreClosingHook(void (*hook)())
    {
        App::Application::_preCollaborationClosingTestHook.store(hook, std::memory_order_release);
    }
};
}

namespace
{

// Run for every fixture setup, before any document or Python observers exist.
// The fixture uses the hooks of Gui::Application; a test before it must not have
// cleared or replaced them.
::testing::AssertionResult verifyObserverTestDispatch()
{
    if (QThread::currentThread() != qApp->thread()) {
        return ::testing::AssertionFailure() << "Fixture must run on the Qt GUI thread";
    }
    const auto guiThread = std::this_thread::get_id();
    std::thread::id callbackThread;
    std::thread::id exceptionThread;
    std::thread::id asyncThread;
    bool blockingScope = false;
    bool senderRecognizedAsWorker = false;
    bool completedBeforeReturn = false;
    bool exceptionReturnedToSender = false;
    std::exception_ptr failure;
    std::atomic<bool> finished {false};

    App::MainThreadSignal<int(int&)> signal;
    auto connection = signal.connect([&](int& value) {
        callbackThread = std::this_thread::get_id();
        blockingScope = App::MainThreadSignalConfig::insideBlockingInvoke();
        value = 42;
        return 43;
    });
    App::MainThreadSignal<void()> throwingSignal;
    auto throwingConnection = throwingSignal.connect([&] {
        exceptionThread = std::this_thread::get_id();
        throw std::runtime_error("observer fixture dispatch probe");
    });
    {
        std::thread sender([&] {
            try {
                senderRecognizedAsWorker = !App::MainThreadSignalConfig::isMainThread();
                // Exercise MainThreadSignal's actual self/reference/stack-result
                // captures, including its GIL release around blocking dispatch.
                Base::PyGILStateLocker gil;
                int value = 0;
                const auto result = signal(value);
                completedBeforeReturn = value == 42 && result && *result == 43;
                try {
                    throwingSignal();
                }
                catch (const std::runtime_error& error) {
                    exceptionReturnedToSender =
                        std::string(error.what()) == "observer fixture dispatch probe";
                }
                App::MainThreadSignalConfig::invoke(
                    [&] { asyncThread = std::this_thread::get_id(); }, false);
            }
            catch (...) {
                failure = std::current_exception();
            }
            finished.store(true, std::memory_order_release);
        });
        auto joinAndDrain = qScopeGuard([&] {
            // No assertions/timeout can abandon sender or queued stack captures.
            // Only dispatch Qt meta-calls; no unrelated timer/input re-entry.
            while (!finished.load(std::memory_order_acquire)) {
                QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
                std::this_thread::yield();
            }
            sender.join();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
        });
    }
    if (failure || !senderRecognizedAsWorker || !completedBeforeReturn || !blockingScope
        || !exceptionReturnedToSender || callbackThread != guiThread
        || exceptionThread != guiThread || asyncThread != guiThread) {
        return ::testing::AssertionFailure()
            << "GUI dispatch must complete on the GUI thread, propagate exceptions, "
               "and preserve MainThreadSignal reference/result captures";
    }
    return ::testing::AssertionSuccess();
}

PyObject* pyPumpOneObserverEvent(PyObject* /*self*/, PyObject* /*args*/)
{
    return PyLong_FromSize_t(Gui::GuiPythonGate::pumpQueuedCallbacks(1));
}

PyMethodDef g_pumpOneMethodDef {
    "pump_one",
    &pyPumpOneObserverEvent,
    METH_NOARGS,
    "Pump one deferred GuiPythonGate callback recursively."
};

std::string fetchPythonError()
{
    PyObject* type = nullptr;
    PyObject* value = nullptr;
    PyObject* traceback = nullptr;
    PyErr_Fetch(&type, &value, &traceback);
    PyErr_NormalizeException(&type, &value, &traceback);
    std::string message;
    if (value) {
        PyObject* text = PyObject_Str(value);
        if (text && PyUnicode_Check(text)) {
            message = PyUnicode_AsUTF8(text);
        }
        Py_XDECREF(text);
    }
    Py_XDECREF(type);
    Py_XDECREF(value);
    Py_XDECREF(traceback);
    return message.empty() ? "Python execution failed" : message;
}

Gui::GuiPythonObserverValueEvent makeCreatedObjectEvent(
    const std::string& documentName,
    const std::string& objectName,
    const std::string& token)
{
    Gui::GuiPythonObserverValueEvent event;
    event.observerToken = token;
    event.eventKind = "CreatedObject";
    event.payloadJson = std::string(R"({"document":")") + documentName + R"(","object":")"
        + objectName + R"("})";
    return event;
}

std::size_t pumpOneWithinDeadline()
{
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < deadline) {
        const std::size_t pumped = Gui::GuiPythonGate::pumpQueuedCallbacks(1);
        if (pumped > 0) {
            return pumped;
        }
        std::this_thread::sleep_for(1ms);
    }
    return 0;
}

// Holds the GIL on a worker thread until released (or until the bounded
// watchdog elapses) so tests can deterministically force ObserverDelivery
// deferral without timing luck or hung worker threads on assertion failure.
class ScopedGilHolderThread
{
public:
    explicit ScopedGilHolderThread(std::function<void()> beforeRelease = {})
        : _beforeRelease(std::move(beforeRelease))
        , _thread([this] {
            Base::PyGILStateLocker gil;
            {
                std::lock_guard lock(_mutex);
                _holding = true;
            }
            _cv.notify_all();
            {
                std::unique_lock lock(_mutex);
                _cv.wait_for(lock, 5s, [this] { return _releaseRequested; });
            }
            if (_beforeRelease) {
                _beforeRelease();
            }
        })
    {
        std::unique_lock lock(_mutex);
        _cv.wait_for(lock, 5s, [this] { return _holding; });
    }

    ~ScopedGilHolderThread()
    {
        release();
    }

    ScopedGilHolderThread(const ScopedGilHolderThread&) = delete;
    ScopedGilHolderThread& operator=(const ScopedGilHolderThread&) = delete;

    bool holding() const
    {
        std::lock_guard lock(_mutex);
        return _holding;
    }

    void release()
    {
        {
            std::lock_guard lock(_mutex);
            _releaseRequested = true;
        }
        _cv.notify_all();
        if (_thread.joinable()) {
            _thread.join();
        }
    }

private:
    mutable std::mutex _mutex;
    std::condition_variable _cv;
    bool _holding {false};
    bool _releaseRequested {false};
    std::function<void()> _beforeRelease;
    std::thread _thread;
};

using EventLog = std::vector<std::pair<std::string, std::string>>;

struct PinFailurePumpState
{
    std::size_t pumped {0};
};

PinFailurePumpState* g_pinFailurePumpState = nullptr;

void pumpDeferredDuringClosing()
{
    if (g_pinFailurePumpState) {
        // The default 2 ms probe limit can end before the interpreter lock is free.
        // Wait for the lock itself, so that this single pump must deliver.
        Gui::GuiPythonGateTestAccess::setProbeHook(nullptr, 5s);
        const auto restoreLimit = qScopeGuard([] {
            Gui::GuiPythonGateTestAccess::setProbeHook(nullptr);
        });
        g_pinFailurePumpState->pumped = Gui::GuiPythonGate::pumpQueuedCallbacks(1);
    }
}

class GuiDocumentObserverPythonTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        if (!QApplication::instance()) {
            static int argc = 1;
            static char name[] = "DocumentObserverPython";
            static char* argv[] = {name, nullptr};
            new QApplication(argc, argv);
        }
        Gui::Test::ensureGuiApplication();
    }

    void SetUp() override
    {
        ASSERT_TRUE(verifyObserverTestDispatch());
        Gui::DocumentObserverPython::installValueEventHandler();

        App::DocumentInitFlags flags;
        flags.createView = false;
        _docName = App::GetApplication().getUniqueDocumentName("GuiObsPy");
        _document = App::GetApplication().newDocument(_docName.c_str(), "testUser", flags);
        ASSERT_NE(_document, nullptr);
        _guiDocument = Gui::Application::Instance->getDocument(_document);
        ASSERT_NE(_guiDocument, nullptr);

        _firstObject = _document->addObject("App::FeatureTest", "FirstObj");
        _secondObject = _document->addObject("App::FeatureTest", "SecondObj");
        ASSERT_NE(_firstObject, nullptr);
        ASSERT_NE(_secondObject, nullptr);
        ASSERT_NE(_guiDocument->getViewProvider(_firstObject), nullptr);
        ASSERT_NE(_guiDocument->getViewProvider(_secondObject), nullptr);

        drainQueue();
        {
            Base::PyGILStateLocker gil;
            _ns.emplace();
            _ns->setItem("__builtins__", Py::Object(PyEval_GetBuiltins()));
        }
    }

    void TearDown() override
    {
        if (_ns.has_value()) {
            Base::PyGILStateLocker gil;
            auto clearNamespace = qScopeGuard([this] { _ns.reset(); });
            try {
                if (_ns->hasKey("cleanup")) {
                    Py::List observers(_ns->getItem("cleanup"));
                    for (Py::Sequence::size_type i = 0; i < observers.size(); ++i) {
                        Gui::DocumentObserverPython::removeObserver(Py::Object(observers[i]));
                    }
                }
                for (const char* weakKey : {"weak_a", "weak_e", "weak_g", "weak_h"}) {
                    if (_ns->hasKey(weakKey)) {
                        Py::Callable weakRef(_ns->getItem(weakKey));
                        Py::Object target = weakRef.apply(Py::Tuple());
                        if (!target.isNone()) {
                            Gui::DocumentObserverPython::removeObserver(target);
                        }
                    }
                }
            }
            catch (const Py::Exception&) {
                ADD_FAILURE() << "Observer cleanup failed: " << fetchPythonError();
            }
            _ns.reset();
        }
        drainQueue();
        QApplication::processEvents();
        if (!_docName.empty()) {
            if (App::GetApplication().getDocument(_docName.c_str())) {
                App::GetApplication().closeDocument(_docName.c_str());
            }
            _docName.clear();
        }
        QApplication::processEvents();
        drainQueue();
    }

    static void drainQueue()
    {
        for (int pass = 0; pass < 32; ++pass) {
            if (Gui::GuiPythonGate::pumpQueuedCallbacks(64) == 0) {
                break;
            }
        }
    }

    std::string tokenFor(const char* key, bool weak = false)
    {
        Base::PyGILStateLocker gil;
        Py::Object object = _ns->getItem(key);
        if (weak) {
            Py::Callable ref(object);
            object = ref.apply(Py::Tuple());
        }
        const auto token = Gui::DocumentObserverPythonLifetimeTestAccess::token(object.ptr());
        EXPECT_FALSE(token.empty()) << key;
        return token;
    }

    void enqueueFor(const std::string& object, const std::string& token)
    {
        auto event = makeCreatedObjectEvent(_docName, object, token);
        if (_document) {
            event.document = _document->collaborationRevisions().documentIdentity().value_or(
                App::DocumentRevisionIdentityBinding {});
            if (auto* liveObject = _document->getObject(object.c_str())) {
                event.payloadJson.pop_back();
                event.payloadJson += R"(,"objectIdentity":")"
                    + _document->collaborationObjectIdentity(*liveObject) + R"("})";
            }
        }
        Gui::GuiPythonGate::enqueueObserverValueEvent(std::move(event));
    }

    std::size_t pumpCount(std::size_t count)
    {
        std::size_t processed = 0;
        while (processed < count) {
            const auto one = pumpOneWithinDeadline();
            if (!one) break;
            processed += one;
        }
        return processed;
    }

    // Caller must hold the GIL.
    EventLog readLogAndClear(const char* key = "log")
    {
        EventLog entries;
        if (!_ns.has_value() || !_ns->hasKey(key)) {
            ADD_FAILURE() << "Missing Python test global: " << key;
            return entries;
        }
        Py::List pyLog(_ns->getItem(key));
        for (Py::Sequence::size_type i = 0; i < pyLog.size(); ++i) {
            Py::Tuple pair(pyLog[i]);
            entries.emplace_back(
                static_cast<std::string>(Py::String(pair[0])),
                static_cast<std::string>(Py::String(pair[1])));
        }
        pyLog.setSlice(0, static_cast<Py_ssize_t>(pyLog.size()), Py::List());
        return entries;
    }

    // Caller must hold the GIL.
    ::testing::AssertionResult runScript(const char* script)
    {
        PyObject* result = PyRun_String(script, Py_file_input, _ns->ptr(), _ns->ptr());
        if (!result) {
            return ::testing::AssertionFailure() << fetchPythonError();
        }
        Py_DECREF(result);
        return ::testing::AssertionSuccess();
    }

    std::string _docName;
    App::Document* _document {nullptr};
    Gui::Document* _guiDocument {nullptr};
    App::DocumentObject* _firstObject {nullptr};
    App::DocumentObject* _secondObject {nullptr};
    std::optional<Py::Dict> _ns;
};

}  // namespace

TEST_F(GuiDocumentObserverPythonTest, PythonRecomputeWaitDoesNotReenterQtTimers)
{
    bool timerRan = false;
    QTimer timer;
    timer.setSingleShot(true);
    QObject::connect(&timer, &QTimer::timeout, [&] { timerRan = true; });
    Base::PyGILStateLocker gil;
    _ns->setItem("doc", Py::Object(_document->getPyObject(), true));
    timer.start(0);
    ASSERT_TRUE(runScript(R"(
handle = doc.recomputeAsync([doc.FirstObj], True)
status = handle.wait(10.0)
assert status['state'] == 'completed', status
assert handle.done() and handle.poll(), status
)"));
    EXPECT_FALSE(timerRan) << "recompute wait reentered an unrelated Qt timer";
    QApplication::processEvents();
    EXPECT_TRUE(timerRan);
}

TEST_F(GuiDocumentObserverPythonTest, NativeRecomputeWaitReleasesGilForPythonExecution)
{
    std::optional<App::DocumentCommandHandle> command;
    auto drain = qScopeGuard([&] {
        const auto deadline = std::chrono::steady_clock::now() + 10s;
        while (command && !command->status().terminal()
               && std::chrono::steady_clock::now() < deadline) {
            App::MainThreadSignalConfig::serviceMarshalledTasks(2ms);
        }
        EXPECT_TRUE(!command || command->status().terminal());
    });
    Base::PyGILStateLocker gil;
    _ns->setItem("doc", Py::Object(_document->getPyObject(), true));
    ASSERT_TRUE(runScript(R"(
calls = []
class Probe:
    def execute(self, obj):
        calls.append(obj.Name)
probe = doc.addObject('App::FeaturePython', 'PythonProbe')
probe.Proxy = Probe()
)"));
    auto execution = _document->executionHandle();
    App::DocumentCommand request;
    request.kind = App::DocumentCommandKind::Recompute;
    request.document = execution.identity();
    request.recompute.emplace();
    request.recompute->featureIds = {"PythonProbe"};
    request.recompute->force = true;
    const auto outcome = execution.trySubmit(std::move(request));
    ASSERT_TRUE(outcome.accepted()) << outcome.diagnostic;
    command.emplace(outcome.commandId, execution.identity());
    const auto admitted = command->status();
    ASSERT_TRUE(admitted.recompute);
    App::RecomputeHandle handle(
        *_document, App::RecomputeCommandHandle(*command, admitted.recompute->id));
    // The feature needs this thread's GIL. The C++ facade must release it,
    // even when its caller did not pass through RecomputeHandlePy::wait().
    const auto snapshot = handle.wait(10s);
    EXPECT_EQ(snapshot.state, App::DocumentRecomputeState::Completed) << snapshot.diagnostic;
    EXPECT_TRUE(command->status().terminal());
    ASSERT_TRUE(runScript("assert calls == ['PythonProbe'], calls\n"));
}

TEST_F(GuiDocumentObserverPythonTest, DeferredDeliveryHandlesRemoveOtherSelfRemoveAndAdd)
{
    {
        Base::PyGILStateLocker gil;
        ASSERT_TRUE(runScript(
            "import FreeCADGui as Gui\n"
            "log = []\n"
            "cleanup = []\n"
            "\n"
            "class RecordingObserver:\n"
            "    def __init__(self, tag):\n"
            "        self.tag = tag\n"
            "    def slotCreatedObject(self, vp):\n"
            "        log.append((self.tag, vp.Object.Name))\n"
            "\n"
            "class RelabelOnlyObserver:\n"
            "    def slotRelabelDocument(self, doc):\n"
            "        pass\n"
            "\n"
            "class MutatingObserver:\n"
            "    def __init__(self, obs_b, obs_c):\n"
            "        self.obs_b = obs_b\n"
            "        self.obs_c = obs_c\n"
            "        self.mutated = False\n"
            "    def slotCreatedObject(self, vp):\n"
            "        name = vp.Object.Name\n"
            "        log.append(('A', name))\n"
            "        if not self.mutated:\n"
            "            self.mutated = True\n"
            "            Gui.removeDocumentObserver(self.obs_b)\n"
            "            Gui.removeDocumentObserver(self)\n"
            "            Gui.addDocumentObserver(self.obs_c)\n"
            "            for _ in range(64):\n"
            "                pad = RelabelOnlyObserver()\n"
            "                cleanup.append(pad)\n"
            "                Gui.addDocumentObserver(pad)\n"
            "        log.append(('A-done', name))\n"
            "\n"
            "obs_b = RecordingObserver('B')\n"
            "obs_c = RecordingObserver('C')\n"
            "obs_d = RecordingObserver('D')\n"
            "obs_a = MutatingObserver(obs_b, obs_c)\n"
            "cleanup.extend([obs_a, obs_b, obs_c, obs_d])\n"
            "Gui.addDocumentObserver(obs_a)\n"
            "Gui.addDocumentObserver(obs_b)\n"
            "Gui.addDocumentObserver(obs_d)\n"));
    }

    // Event 1: A runs, removes B, removes itself, adds C + 64 padding observers
    // (which do not implement slotCreatedObject). Eligibility for Event 1: A and
    // D receive Event 1; removed B and newly added C do not.
    const auto a = tokenFor("obs_a");
    const auto b = tokenFor("obs_b");
    const auto d = tokenFor("obs_d");
    enqueueFor("FirstObj", a);
    enqueueFor("FirstObj", b);
    enqueueFor("FirstObj", d);
    EXPECT_EQ(pumpCount(3), 3U);

    EventLog firstEventLog;
    {
        Base::PyGILStateLocker gil;
        firstEventLog = readLogAndClear();
    }
    const EventLog expectedFirst {
        {"A", "FirstObj"},
        {"A-done", "FirstObj"},
        {"D", "FirstObj"},
    };
    EXPECT_EQ(firstEventLog, expectedFirst);

    // Event 2: A and B remain ineligible; D and C are eligible and receive Event 2.
    enqueueFor("SecondObj", tokenFor("obs_d"));
    enqueueFor("SecondObj", tokenFor("obs_c"));
    EXPECT_EQ(pumpCount(2), 2U);

    EventLog secondEventLog;
    {
        Base::PyGILStateLocker gil;
        secondEventLog = readLogAndClear();
    }
    const EventLog expectedSecond {
        {"D", "SecondObj"},
        {"C", "SecondObj"},
    };
    EXPECT_EQ(secondEventLog, expectedSecond);
}

TEST_F(
    GuiDocumentObserverPythonTest,
    DeferredSelfRemovalPreservesLifetimeThroughExceptionFinalizerAndReRegistration)
{
    {
        Base::PyGILStateLocker gil;
        ASSERT_TRUE(runScript(
            "import gc, weakref\n"
            "import FreeCADGui as Gui\n"
            "log = []\n"
            "cleanup = []\n"
            "\n"
            "class RecordingObserver:\n"
            "    def __init__(self, tag):\n"
            "        self.tag = tag\n"
            "    def slotCreatedObject(self, vp):\n"
            "        log.append((self.tag, vp.Object.Name))\n"
            "\n"
            "class WrapperLifetimeProbe:\n"
            "    def __init__(self, tag, obs_to_remove=None, obs_to_add=None):\n"
            "        self.tag = tag\n"
            "        self.obs_to_remove = obs_to_remove\n"
            "        self.obs_to_add = obs_to_add\n"
            "    def __call__(self, doc):\n"
            "        pass\n"
            "    def __del__(self):\n"
            "        log.append((self.tag, ''))\n"
            "        if self.obs_to_remove is not None:\n"
            "            Gui.removeDocumentObserver(self.obs_to_remove)\n"
            "        if self.obs_to_add is not None:\n"
            "            Gui.addDocumentObserver(self.obs_to_add)\n"
            "\n"
            "class ThrowingSelfRemovingObserver:\n"
            "    def __init__(self, obs_b):\n"
            "        self.obs_b = obs_b\n"
            "    def slotCreatedObject(self, vp):\n"
            "        name = vp.Object.Name\n"
            "        log.append(('A-enter', name))\n"
            "        Gui.removeDocumentObserver(self)\n"
            "        Gui.removeDocumentObserver(self.obs_b)\n"
            "        Gui.addDocumentObserver(self.obs_b)\n"
            "        log.append(('A-after-self-remove', name))\n"
            "        raise RuntimeError('intentional deferred observer failure')\n"
            "\n"
            "class ReentrantEqObserver:\n"
            "    def __init__(self, side_obs):\n"
            "        self.side_obs = side_obs\n"
            "        self.mutated = False\n"
            "    def __eq__(self, other):\n"
            "        if not self.mutated and other is not self:\n"
            "            self.mutated = True\n"
            "            Gui.addDocumentObserver(self.side_obs)\n"
            "            Gui.removeDocumentObserver(self.side_obs)\n"
            "        return self is other\n"
            "\n"
            "obs_b = RecordingObserver('B')\n"
            "obs_d = RecordingObserver('D')\n"
            "obs_e = RecordingObserver('E')\n"
            "obs_f = RecordingObserver('F')\n"
            "obs_a = ThrowingSelfRemovingObserver(obs_b)\n"
            "# Attach a callable whose sole remaining reference after registration is\n"
            "# DocumentObserverPython::pyDeletedDocument.py so __del__ observes the\n"
            "# exact moment ~DocumentObserverPython() runs.\n"
            "probe = WrapperLifetimeProbe('A-wrapper-destroyed', obs_e, obs_f)\n"
            "obs_a.slotDeletedDocument = probe\n"
            "weak_a = weakref.ref(obs_a)\n"
            "cleanup.extend([obs_b, obs_d, obs_e, obs_f])\n"
            "Gui.addDocumentObserver(obs_a)\n"
            "del obs_a.slotDeletedDocument\n"
            "del probe\n"
            "Gui.addDocumentObserver(obs_b)\n"
            "Gui.addDocumentObserver(obs_d)\n"
            "Gui.addDocumentObserver(obs_e)\n"
            "del obs_a\n"));
    }

    // Event 1: A removes itself, removes and re-registers B (new registration ID),
    // and raises. The C++ wrapper must stay alive past A-after-self-remove and
    // exception reporting, then destroy before D runs; its __del__ finalizer
    // safely removes E and adds F.
    const auto a = tokenFor("weak_a", true);
    const auto b = tokenFor("obs_b");
    const auto d = tokenFor("obs_d");
    const auto e = tokenFor("obs_e");
    enqueueFor("FirstObj", a);
    enqueueFor("FirstObj", b);
    enqueueFor("FirstObj", d);
    enqueueFor("FirstObj", e);
    EXPECT_EQ(pumpCount(4), 4U);

    EventLog firstEventLog;
    bool tracebackRetainsA = false;
    {
        Base::PyGILStateLocker gil;
        firstEventLog = readLogAndClear();
        ASSERT_TRUE(runScript(
            "import sys\n"
            "def callback_frames_holding_a(tb):\n"
            "    frames = []\n"
            "    while tb is not None:\n"
            "        frame = tb.tb_frame\n"
            "        if (frame.f_code is ThrowingSelfRemovingObserver.slotCreatedObject.__code__ and\n"
            "                frame.f_locals.get('self') is weak_a() and weak_a() is not None):\n"
            "            frames.append(frame)\n"
            "        tb = tb.tb_next\n"
            "    return frames\n"
            "gc.collect()\n"
            "reported_traceback = getattr(sys, 'last_traceback', None)\n"
            "callback_frames = callback_frames_holding_a(reported_traceback)\n"
            "a_retained_by_traceback = bool(callback_frames)\n"));
        tracebackRetainsA = static_cast<bool>(Py::Boolean(_ns->getItem("a_retained_by_traceback")));
    }
    const EventLog expectedFirst {
        {"A-enter", "FirstObj"},
        {"A-after-self-remove", "FirstObj"},
        {"A-wrapper-destroyed", ""},
        {"D", "FirstObj"},
    };
    EXPECT_EQ(firstEventLog, expectedFirst);
    EXPECT_TRUE(tracebackRetainsA);

    // Exception reporting intentionally retains the traceback for debugging.
    // Its completed callback frame owns `self` independently of the C++
    // wrapper. Inspecting f_locals above can materialize a dict that itself
    // retains self on CPython versions with cached frame-locals dictionaries.
    // Clear that exact callback frame and its materialized dict, then verify no
    // observer or callable reference remains. Other frames and the traceback
    // object remain available for debugging.
    bool aReleased = false;
    bool tracebackPreserved = false;
    std::string aReferrerKinds;
    {
        Base::PyGILStateLocker gil;
        ASSERT_TRUE(runScript(
            "def clear_callback_frame(frame):\n"
            "    frame_locals = frame.f_locals\n"
            "    frame.clear()\n"
            "    if isinstance(frame_locals, dict):\n"
            "        frame_locals.clear()\n"
            "for callback_frame in callback_frames:\n"
            "    clear_callback_frame(callback_frame)\n"
            "gc.collect()\n"
            "a_released = (weak_a() is None)\n"
            "def referrer_kinds(ref):\n"
            "    target = ref()\n"
            "    if target is None:\n"
            "        return ''\n"
            "    return ', '.join(sorted(\n"
            "        'dict[self]' if isinstance(item, dict) and item.get('self') is target\n"
            "        else type(item).__name__ for item in gc.get_referrers(target)))\n"
            "a_referrer_kinds = '' if a_released else referrer_kinds(weak_a)\n"
            "traceback_preserved = (getattr(sys, 'last_traceback', None) is reported_traceback)\n"));
        aReleased = static_cast<bool>(Py::Boolean(_ns->getItem("a_released")));
        aReferrerKinds = static_cast<std::string>(Py::String(_ns->getItem("a_referrer_kinds")));
        tracebackPreserved = static_cast<bool>(Py::Boolean(_ns->getItem("traceback_preserved")));
    }
    EXPECT_TRUE(aReleased) << "GC-visible referrer kinds: " << aReferrerKinds;
    EXPECT_TRUE(tracebackPreserved);

    // Event 2: D, re-registered B, and finalizer-added F receive Event 2; removed
    // A and finalizer-removed E do not.
    enqueueFor("SecondObj", tokenFor("obs_d"));
    enqueueFor("SecondObj", tokenFor("obs_b"));
    enqueueFor("SecondObj", tokenFor("obs_f"));
    EXPECT_EQ(pumpCount(3), 3U);

    EventLog secondEventLog;
    {
        Base::PyGILStateLocker gil;
        secondEventLog = readLogAndClear();
    }
    const EventLog expectedSecond {
        {"D", "SecondObj"},
        {"B", "SecondObj"},
        {"F", "SecondObj"},
    };
    EXPECT_EQ(secondEventLog, expectedSecond);

    // Verify removeObserver() tolerates re-entrant registry mutation inside __eq__.
    {
        Base::PyGILStateLocker gil;
        ASSERT_TRUE(runScript(
            "side_obs = RecordingObserver('Side')\n"
            "eq_obs = ReentrantEqObserver(side_obs)\n"
            "target_obs = RecordingObserver('Target')\n"
            "cleanup.extend([side_obs, eq_obs, target_obs])\n"
            "Gui.addDocumentObserver(eq_obs)\n"
            "Gui.addDocumentObserver(target_obs)\n"
            "Gui.removeDocumentObserver(target_obs)\n"
            "Gui.removeDocumentObserver(eq_obs)\n"
            "eq_mutated = eq_obs.mutated\n"));
        EXPECT_TRUE(static_cast<bool>(Py::Boolean(_ns->getItem("eq_mutated"))));
    }
}

TEST_F(GuiDocumentObserverPythonTest, DeferredRecursiveDeliveryHonorsImmediateRemovalAndNewAdditions)
{
    {
        Base::PyGILStateLocker gil;
        _ns->setItem("pump_one", Py::Object(PyCFunction_New(&g_pumpOneMethodDef, nullptr), true));
        ASSERT_TRUE(runScript(
            "import FreeCADGui as Gui\n"
            "log = []\n"
            "cleanup = []\n"
            "recursive_pumped = 0\n"
            "\n"
            "class RecordingObserver:\n"
            "    def __init__(self, tag):\n"
            "        self.tag = tag\n"
            "    def slotCreatedObject(self, vp):\n"
            "        log.append((self.tag, vp.Object.Name))\n"
            "\n"
            "class RecursiveObserver:\n"
            "    def __init__(self, obs_b, obs_c):\n"
            "        self.obs_b = obs_b\n"
            "        self.obs_c = obs_c\n"
            "    def slotCreatedObject(self, vp):\n"
            "        global recursive_pumped\n"
            "        name = vp.Object.Name\n"
            "        log.append(('A-enter', name))\n"
            "        Gui.removeDocumentObserver(self.obs_b)\n"
            "        Gui.removeDocumentObserver(self)\n"
            "        Gui.addDocumentObserver(self.obs_c)\n"
            "        recursive_pumped = pump_one()\n"
            "        log.append(('A-exit', name))\n"
            "\n"
            "obs_b = RecordingObserver('B')\n"
            "obs_c = RecordingObserver('C')\n"
            "obs_d = RecordingObserver('D')\n"
            "obs_a = RecursiveObserver(obs_b, obs_c)\n"
            "cleanup.extend([obs_a, obs_b, obs_c, obs_d])\n"
            "Gui.addDocumentObserver(obs_a)\n"
            "Gui.addDocumentObserver(obs_b)\n"
            "Gui.addDocumentObserver(obs_d)\n"));
    }

    // Interleave targeted copies from two already-emitted signals. A removes
    // itself and B, adds C and recursively pumps D's second-event copy. C must
    // not inherit either earlier event; stale A/B copies are skipped.
    const auto a = tokenFor("obs_a");
    const auto b = tokenFor("obs_b");
    const auto d = tokenFor("obs_d");
    enqueueFor("FirstObj", a);
    enqueueFor("SecondObj", d);
    enqueueFor("FirstObj", b);
    enqueueFor("SecondObj", a);
    enqueueFor("SecondObj", b);
    enqueueFor("FirstObj", d);
    EXPECT_EQ(pumpOneWithinDeadline(), 1U);
    EXPECT_EQ(pumpCount(4), 4U);
    // A later signal does include C, which was registered by A.
    enqueueFor("FirstObj", tokenFor("obs_d"));
    enqueueFor("FirstObj", tokenFor("obs_c"));
    EXPECT_EQ(pumpCount(2), 2U);

    EventLog combinedLog;
    long recursivePumped = 0;
    {
        Base::PyGILStateLocker gil;
        combinedLog = readLogAndClear();
        recursivePumped = static_cast<long>(Py::Long(_ns->getItem("recursive_pumped")));
    }
    EXPECT_EQ(recursivePumped, 1L);
    const EventLog expected {
        {"A-enter", "FirstObj"},
        {"D", "SecondObj"},
        {"A-exit", "FirstObj"},
        {"D", "FirstObj"},
        {"D", "FirstObj"},
        {"C", "FirstObj"},
    };
    EXPECT_EQ(combinedLog, expected);
}

TEST_F(GuiDocumentObserverPythonTest, DeferredDocumentEventRejectsReplacementWithSameName)
{
    {
        Base::PyGILStateLocker gil;
        ASSERT_TRUE(runScript(
            "import FreeCADGui as Gui\n"
            "log = []\n"
            "cleanup = []\n"
            "\n"
            "class RecordingObserver:\n"
            "    def slotRelabelDocument(self, doc):\n"
            "        log.append((doc.Document.Label, doc.Document.Name))\n"
            "\n"
            "obs = RecordingObserver()\n"
            "cleanup.append(obs)\n"
            "Gui.addDocumentObserver(obs)\n"));
    }
    const auto token = tokenFor("obs");

    ASSERT_FALSE(PyGILState_Check());
    {
        App::DocumentExecutionLaneGuiDispatchPumpScope pumpScope;
        ASSERT_FALSE(Gui::GuiPythonGate::gilAvailableForNonBlockingAcquire());
        Gui::Application::Instance->signalRelabelDocument(*_guiDocument);
    }

    // Close the document after its event was queued, then recreate another
    // document with the same name and a distinct identity.
    ASSERT_TRUE(App::GetApplication().closeDocument(_docName.c_str()));
    ASSERT_EQ(App::GetApplication().getDocument(_docName.c_str()), nullptr);
    _document = nullptr;
    _guiDocument = nullptr;

    App::DocumentInitFlags flags;
    flags.createView = false;
    _document = App::GetApplication().newDocument(_docName.c_str(), "ReplacementDoc", flags);
    ASSERT_NE(_document, nullptr);
    ASSERT_STREQ(_document->getName(), _docName.c_str());
    _guiDocument = Gui::Application::Instance->getDocument(_document);
    ASSERT_NE(_guiDocument, nullptr);

    EXPECT_EQ(pumpOneWithinDeadline(), 1U);
    {
        Base::PyGILStateLocker gil;
        EXPECT_TRUE(readLogAndClear().empty());
    }

    // An event without a live instance/generation binding must not fall back
    // to resolving the document by name.
    {
        Gui::GuiPythonObserverValueEvent unbound;
        unbound.observerToken = token;
        unbound.eventKind = "RelabelDocument";
        unbound.payloadJson = std::string(R"({"document":")") + _docName + R"("})";
        Gui::GuiPythonGate::enqueueObserverValueEvent(std::move(unbound));
    }
    EXPECT_EQ(pumpOneWithinDeadline(), 1U);
    {
        Base::PyGILStateLocker gil;
        EXPECT_TRUE(readLogAndClear().empty());
    }

    // The replacement still receives its own identity-bound event.
    {
        App::DocumentExecutionLaneGuiDispatchPumpScope pumpScope;
        ASSERT_FALSE(Gui::GuiPythonGate::gilAvailableForNonBlockingAcquire());
        Gui::Application::Instance->signalRelabelDocument(*_guiDocument);
    }
    EXPECT_EQ(pumpOneWithinDeadline(), 1U);
    {
        Base::PyGILStateLocker gil;
        EXPECT_EQ(readLogAndClear(), (EventLog {{"ReplacementDoc", _docName}}));
    }
}

TEST_F(GuiDocumentObserverPythonTest, DeferredCreatedObjectRejectsReplacementWithSameName)
{
    {
        Base::PyGILStateLocker gil;
        ASSERT_TRUE(runScript(
            "import FreeCADGui as Gui\n"
            "log = []\n"
            "cleanup = []\n"
            "class RecordingObserver:\n"
            "    def slotCreatedObject(self, vp):\n"
            "        log.append((vp.Object.Name, vp.Object.Label))\n"
            "obs = RecordingObserver()\n"
            "cleanup.append(obs)\n"
            "Gui.addDocumentObserver(obs)\n"));
    }

    std::string originalIdentity;
    {
        App::DocumentExecutionLaneGuiDispatchPumpScope pumpScope;
        ASSERT_FALSE(Gui::GuiPythonGate::gilAvailableForNonBlockingAcquire());
        auto* original = _document->addObject("App::FeatureTest", "Reused");
        ASSERT_NE(original, nullptr);
        originalIdentity = _document->collaborationObjectIdentity(*original);
        ASSERT_FALSE(originalIdentity.empty());
    }
    _document->removeObject("Reused");
    {
        Base::PyGILStateLocker gil;
        auto* replacement = _document->addObject("App::FeatureTest", "Reused");
        ASSERT_NE(replacement, nullptr);
        ASSERT_STREQ(replacement->getNameInDocument(), "Reused");
        EXPECT_NE(_document->collaborationObjectIdentity(*replacement), originalIdentity);
        EXPECT_EQ(readLogAndClear(), (EventLog {{"Reused", "Reused"}}));
    }
    EXPECT_EQ(pumpOneWithinDeadline(), 1U);
    {
        Base::PyGILStateLocker gil;
        EXPECT_TRUE(readLogAndClear().empty());
    }

    const auto token = tokenFor("obs");
    auto unbound = makeCreatedObjectEvent(_docName, "Reused", token);
    unbound.document = _document->collaborationRevisions().documentIdentity().value_or(
        App::DocumentRevisionIdentityBinding {});
    Gui::GuiPythonGate::enqueueObserverValueEvent(std::move(unbound));
    EXPECT_EQ(pumpOneWithinDeadline(), 1U);
    {
        Base::PyGILStateLocker gil;
        EXPECT_TRUE(readLogAndClear().empty());
    }

    enqueueFor("Reused", token);
    EXPECT_EQ(pumpOneWithinDeadline(), 1U);
    {
        Base::PyGILStateLocker gil;
        EXPECT_EQ(readLogAndClear(), (EventLog {{"Reused", "Reused"}}));
    }

    std::string removedIdentity;
    {
        Base::PyGILStateLocker gil;
        auto* removed = _document->addObject("App::FeatureTest", "Removed");
        ASSERT_NE(removed, nullptr);
        removedIdentity = _document->collaborationObjectIdentity(*removed);
        EXPECT_EQ(readLogAndClear(), (EventLog {{"Removed", "Removed"}}));
    }
    _document->removeObject("Removed");
    auto removedEvent = makeCreatedObjectEvent(_docName, "Removed", token);
    removedEvent.document = _document->collaborationRevisions().documentIdentity().value_or(
        App::DocumentRevisionIdentityBinding {});
    removedEvent.payloadJson.pop_back();
    removedEvent.payloadJson += R"(,"objectIdentity":")" + removedIdentity + R"("})";
    Gui::GuiPythonGate::enqueueObserverValueEvent(std::move(removedEvent));
    EXPECT_EQ(pumpOneWithinDeadline(), 1U);
    {
        Base::PyGILStateLocker gil;
        EXPECT_TRUE(readLogAndClear().empty());
    }
}

TEST_F(GuiDocumentObserverPythonTest, DeferredPropertyEventKeepsDocumentIdentity)
{
    {
        Base::PyGILStateLocker gil;
        ASSERT_TRUE(runScript(
            "import FreeCADGui as Gui\n"
            "log = []\n"
            "cleanup = []\n"
            "\n"
            "class RecordingObserver:\n"
            "    def slotChangedObject(self, vp, prop):\n"
            "        log.append((vp.Object.Name, prop))\n"
            "\n"
            "obs = RecordingObserver()\n"
            "cleanup.append(obs)\n"
            "Gui.addDocumentObserver(obs)\n"));
    }
    auto* viewProvider = _guiDocument->getViewProvider(_firstObject);
    ASSERT_NE(viewProvider, nullptr);
    auto* property = viewProvider->getPropertyByName("Visibility");
    ASSERT_NE(property, nullptr);

    ASSERT_FALSE(PyGILState_Check());
    {
        App::DocumentExecutionLaneGuiDispatchPumpScope pumpScope;
        ASSERT_FALSE(Gui::GuiPythonGate::gilAvailableForNonBlockingAcquire());
        Gui::Application::Instance->signalChangedObject(*viewProvider, *property);
    }
    EXPECT_EQ(pumpOneWithinDeadline(), 1U);
    {
        Base::PyGILStateLocker gil;
        EXPECT_EQ(
            readLogAndClear(),
            (EventLog {{"FirstObj", "Visibility"}}));
    }
}

TEST_F(GuiDocumentObserverPythonTest, DeferredDeliverySkipsSealedDocument)
{
    {
        Base::PyGILStateLocker gil;
        ASSERT_TRUE(runScript(
            "import FreeCADGui as Gui\n"
            "log = []\n"
            "cleanup = []\n"
            "\n"
            "class RecordingObserver:\n"
            "    def slotRelabelDocument(self, doc):\n"
            "        log.append((doc.Document.Label, doc.Document.Name))\n"
            "\n"
            "obs = RecordingObserver()\n"
            "cleanup.append(obs)\n"
            "Gui.addDocumentObserver(obs)\n"));
    }

    ASSERT_FALSE(PyGILState_Check());
    {
        App::DocumentExecutionLaneGuiDispatchPumpScope pumpScope;
        ASSERT_FALSE(Gui::GuiPythonGate::gilAvailableForNonBlockingAcquire());
        Gui::Application::Instance->signalRelabelDocument(*_guiDocument);
    }

    PinFailurePumpState state;
    g_pinFailurePumpState = &state;
    struct ClearHook
    {
        ~ClearHook()
        {
            g_pinFailurePumpState = nullptr;
            App::Internal::DocumentCollaborationServiceTestAccess::setPreClosingHook(nullptr);
        }
    } clearHook;
    App::Internal::DocumentCollaborationServiceTestAccess::setPreClosingHook(
        &pumpDeferredDuringClosing);

    ASSERT_TRUE(App::GetApplication().closeDocument(_docName.c_str()));
    EXPECT_EQ(state.pumped, 1U);
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), nullptr);
    {
        Base::PyGILStateLocker gil;
        EXPECT_TRUE(readLogAndClear().empty());
    }
    _document = nullptr;
    _guiDocument = nullptr;
}

TEST_F(GuiDocumentObserverPythonTest, DeferredInEditObserverCanCloseDocument)
{
    {
        Base::PyGILStateLocker gil;
        const std::string script =
            "import FreeCAD\n"
            "import FreeCADGui as Gui\n"
            "log = []\n"
            "cleanup = []\n"
            "\n"
            "class ClosingObserver:\n"
            "    def slotInEdit(self, vp):\n"
            "        try:\n"
            "            FreeCAD.closeDocument('" + _docName + "')\n"
            "            log.append(('closed', '" + _docName + "'))\n"
            "        except Exception as error:\n"
            "            log.append(('error', str(error)))\n"
            "\n"
            "obs = ClosingObserver()\n"
            "cleanup.append(obs)\n"
            "Gui.addDocumentObserver(obs)\n";
        ASSERT_TRUE(runScript(script.c_str()));
    }
    auto* viewProvider = dynamic_cast<Gui::ViewProviderDocumentObject*>(
        _guiDocument->getViewProvider(_firstObject));
    ASSERT_NE(viewProvider, nullptr);

    ASSERT_FALSE(PyGILState_Check());
    {
        App::DocumentExecutionLaneGuiDispatchPumpScope pumpScope;
        ASSERT_FALSE(Gui::GuiPythonGate::gilAvailableForNonBlockingAcquire());
        Gui::Application::Instance->signalInEdit(*viewProvider);
    }

    EXPECT_EQ(pumpOneWithinDeadline(), 1U);
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), nullptr);
    {
        Base::PyGILStateLocker gil;
        EXPECT_EQ(readLogAndClear(), (EventLog {{"closed", _docName}}));
    }
    _document = nullptr;
    _guiDocument = nullptr;
}

TEST_F(GuiDocumentObserverPythonTest, SynchronousAndDeferredNativeSignalLifecycleIsGilSafe)
{
    {
        Base::PyGILStateLocker gil;
        ASSERT_TRUE(runScript(
            "import gc, weakref\n"
            "import FreeCADGui as Gui\n"
            "log = []\n"
            "cleanup = []\n"
            "\n"
            "class RecordingObserver:\n"
            "    def __init__(self, tag):\n"
            "        self.tag = tag\n"
            "    def slotRelabelDocument(self, doc):\n"
            "        log.append((self.tag, doc.Document.Name))\n"
            "\n"
            "class WrapperLifetimeProbe:\n"
            "    def __init__(self, tag):\n"
            "        self.tag = tag\n"
            "    def __call__(self, doc):\n"
            "        pass\n"
            "    def __del__(self):\n"
            "        log.append((self.tag, ''))\n"
            "\n"
            "class SyncMutatingObserver:\n"
            "    def __init__(self, obs_b, obs_c):\n"
            "        self.obs_b = obs_b\n"
            "        self.obs_c = obs_c\n"
            "    def slotRelabelDocument(self, doc):\n"
            "        name = doc.Document.Name\n"
            "        log.append(('A-enter', name))\n"
            "        Gui.removeDocumentObserver(self.obs_b)\n"
            "        Gui.removeDocumentObserver(self)\n"
            "        Gui.addDocumentObserver(self.obs_c)\n"
            "        log.append(('A-exit', name))\n"
            "\n"
            "class OneShotObserver:\n"
            "    def __init__(self, tag):\n"
            "        self.tag = tag\n"
            "    def slotRelabelDocument(self, doc):\n"
            "        name = doc.Document.Name\n"
            "        log.append((self.tag + '-enter', name))\n"
            "        Gui.removeDocumentObserver(self)\n"
            "        log.append((self.tag + '-exit', name))\n"
            "\n"
            "obs_b = RecordingObserver('B')\n"
            "obs_c = RecordingObserver('C')\n"
            "obs_d = RecordingObserver('D')\n"
            "obs_a = SyncMutatingObserver(obs_b, obs_c)\n"
            "probe_a = WrapperLifetimeProbe('A-wrapper-destroyed')\n"
            "obs_a.slotDeletedDocument = probe_a\n"
            "weak_a = weakref.ref(obs_a)\n"
            "cleanup.extend([obs_b, obs_c, obs_d])\n"
            "Gui.addDocumentObserver(obs_a)\n"
            "del obs_a.slotDeletedDocument\n"
            "del probe_a\n"
            "Gui.addDocumentObserver(obs_b)\n"
            "Gui.addDocumentObserver(obs_d)\n"
            "del obs_a\n"));
    }

    // 1. Deterministic immediate synchronous path (caller holds the GIL).
    // A must remain alive through A-exit and destroy its wrapper inside the
    // admitted GIL scope before D and C run, with zero pump calls needed.
    {
        Base::PyGILStateLocker gil;
        Gui::Application::Instance->signalRelabelDocument(*_guiDocument);
    }

    EventLog firstSyncLog;
    bool aReleased = false;
    {
        Base::PyGILStateLocker gil;
        firstSyncLog = readLogAndClear();
        ASSERT_TRUE(runScript("gc.collect()\na_released = (weak_a() is None)\n"));
        aReleased = static_cast<bool>(Py::Boolean(_ns->getItem("a_released")));
    }
    const EventLog expectedFirst {
        {"A-enter", _docName},
        {"A-exit", _docName},
        {"A-wrapper-destroyed", ""},
        {"D", _docName},
        {"C", _docName},
    };
    EXPECT_EQ(firstSyncLog, expectedFirst);
    EXPECT_TRUE(aReleased);

    // Subsequent synchronous emission delivers only to D and C.
    {
        Base::PyGILStateLocker gil;
        Gui::Application::Instance->signalRelabelDocument(*_guiDocument);
    }

    EventLog secondSyncLog;
    {
        Base::PyGILStateLocker gil;
        secondSyncLog = readLogAndClear();
    }
    const EventLog expectedSecond {
        {"D", _docName},
        {"C", _docName},
    };
    EXPECT_EQ(secondSyncLog, expectedSecond);

    // 2. Deterministic deferred native signal via worker holding the GIL:
    // the real connected slot must defer without blocking or touching Python,
    // and pumpQueuedCallbacks must deliver E and release its wrapper under the
    // pump's GIL.
    {
        Base::PyGILStateLocker gil;
        ASSERT_TRUE(runScript(
            "Gui.removeDocumentObserver(obs_c)\n"
            "Gui.removeDocumentObserver(obs_d)\n"
            "obs_e = OneShotObserver('E')\n"
            "probe_e = WrapperLifetimeProbe('E-wrapper-destroyed')\n"
            "obs_e.slotDeletedDocument = probe_e\n"
            "weak_e = weakref.ref(obs_e)\n"
            "Gui.addDocumentObserver(obs_e)\n"
            "del obs_e.slotDeletedDocument\n"
            "del probe_e\n"
            "del obs_e\n"));
    }

    {
        ScopedGilHolderThread holder;
        ASSERT_TRUE(holder.holding());
        Gui::Application::Instance->signalRelabelDocument(*_guiDocument);
        holder.release();
    }

    EventLog beforePumpLog;
    bool eReleasedBeforePump = false;
    {
        Base::PyGILStateLocker gil;
        beforePumpLog = readLogAndClear();
        ASSERT_TRUE(runScript("gc.collect()\ne_released = (weak_e() is None)\n"));
        eReleasedBeforePump = static_cast<bool>(Py::Boolean(_ns->getItem("e_released")));
    }
    EXPECT_TRUE(beforePumpLog.empty());
    EXPECT_FALSE(eReleasedBeforePump);

    EXPECT_EQ(pumpOneWithinDeadline(), 1U);

    EventLog afterPumpLog;
    bool eReleasedAfterPump = false;
    {
        Base::PyGILStateLocker gil;
        afterPumpLog = readLogAndClear();
        ASSERT_TRUE(runScript("gc.collect()\ne_released = (weak_e() is None)\n"));
        eReleasedAfterPump = static_cast<bool>(Py::Boolean(_ns->getItem("e_released")));
    }
    const EventLog expectedDeferred {
        {"E-enter", _docName},
        {"E-exit", _docName},
        {"E-wrapper-destroyed", ""},
    };
    EXPECT_EQ(afterPumpLog, expectedDeferred);
    EXPECT_TRUE(eReleasedAfterPump);

    // 3. Deterministic off-thread removal while a native signal is deferred:
    // worker holds the GIL while the GUI emits signalRelabelDocument (which
    // queues without blocking), then removes G under the worker's GIL before
    // releasing. Subsequent pump must skip removed G without UAF.
    {
        Base::PyGILStateLocker gil;
        ASSERT_TRUE(runScript(
            "obs_g = RecordingObserver('G')\n"
            "weak_g = weakref.ref(obs_g)\n"
            "Gui.addDocumentObserver(obs_g)\n"));
    }

    std::string workerRemoveError;
    {
        ScopedGilHolderThread holder([this, &workerRemoveError] {
            PyObject* result = PyRun_String(
                "Gui.removeDocumentObserver(obs_g)\n"
                "del obs_g\n",
                Py_file_input,
                _ns->ptr(),
                _ns->ptr());
            if (!result) {
                workerRemoveError = fetchPythonError();
            }
            else {
                Py_DECREF(result);
            }
        });
        ASSERT_TRUE(holder.holding());
        Gui::Application::Instance->signalRelabelDocument(*_guiDocument);
        holder.release();
    }
    ASSERT_TRUE(workerRemoveError.empty()) << workerRemoveError;

    bool gReleased = false;
    {
        Base::PyGILStateLocker gil;
        ASSERT_TRUE(runScript("gc.collect()\ng_released = (weak_g() is None)\n"));
        gReleased = static_cast<bool>(Py::Boolean(_ns->getItem("g_released")));
    }
    EXPECT_TRUE(gReleased);

    EXPECT_EQ(pumpOneWithinDeadline(), 1U);
    EventLog afterRemovedPumpLog;
    {
        Base::PyGILStateLocker gil;
        afterRemovedPumpLog = readLogAndClear();
    }
    EXPECT_TRUE(afterRemovedPumpLog.empty());

    // 4. Native signal emitted without the caller holding the GIL when the GIL
    // is free: distinguish immediate tryAdmit execution from a 2ms-probe
    // deferral explicitly. In the immediate schedule, H's wrapper and Python
    // object must already be released inside tryAdmit's GilTryLock scope before
    // any pumpQueuedCallbacks call.
    {
        Base::PyGILStateLocker gil;
        ASSERT_TRUE(runScript(
            "obs_h = OneShotObserver('H')\n"
            "probe_h = WrapperLifetimeProbe('H-wrapper-destroyed')\n"
            "obs_h.slotDeletedDocument = probe_h\n"
            "weak_h = weakref.ref(obs_h)\n"
            "Gui.addDocumentObserver(obs_h)\n"
            "del obs_h.slotDeletedDocument\n"
            "del probe_h\n"
            "del obs_h\n"));
    }

    Gui::Application::Instance->signalRelabelDocument(*_guiDocument);

    EventLog immediateLog;
    bool hReleasedBeforePump = false;
    {
        Base::PyGILStateLocker gil;
        immediateLog = readLogAndClear();
        ASSERT_TRUE(runScript("gc.collect()\nh_released = (weak_h() is None)\n"));
        hReleasedBeforePump = static_cast<bool>(Py::Boolean(_ns->getItem("h_released")));
    }

    const EventLog expectedH {
        {"H-enter", _docName},
        {"H-exit", _docName},
        {"H-wrapper-destroyed", ""},
    };
    if (!immediateLog.empty()) {
        EXPECT_EQ(immediateLog, expectedH);
        EXPECT_TRUE(hReleasedBeforePump);
    }
    else {
        EXPECT_FALSE(hReleasedBeforePump);
        EXPECT_EQ(pumpOneWithinDeadline(), 1U);
        EventLog deferredLog;
        bool hReleasedAfterPump = false;
        {
            Base::PyGILStateLocker gil;
            deferredLog = readLogAndClear();
            ASSERT_TRUE(runScript("gc.collect()\nh_released = (weak_h() is None)\n"));
            hReleasedAfterPump = static_cast<bool>(Py::Boolean(_ns->getItem("h_released")));
        }
        EXPECT_EQ(deferredLog, expectedH);
        EXPECT_TRUE(hReleasedAfterPump);
    }
}

TEST_F(GuiDocumentObserverPythonTest, DeferredRelabelDeliversCapturedLabelsInOrder)
{
    {
        Base::PyGILStateLocker gil;
        _ns->setItem("expected_app_doc", Py::Object(_document->getPyObject(), true));
        _ns->setItem("expected_gui_doc", Py::Object(_guiDocument->getPyObject(), true));
        ASSERT_TRUE(runScript(
            "import FreeCADGui as Gui\n"
            "log = []\n"
            "snapshots = []\n"
            "activated = []\n"
            "cleanup = []\n"
            "contract_checks = []\n"
            "\n"
            "class RelabelObserver:\n"
            "    def slotRelabelDocument(self, doc):\n"
            "        log.append((doc.Document.Label, doc.Document.Name))\n"
            "        snapshots.append(doc)\n"
            "        contract_checks.append((\n"
            "            doc == expected_gui_doc,\n"
            "            expected_gui_doc == doc,\n"
            "            doc != object(),\n"
            "            doc.Document == expected_app_doc,\n"
            "            expected_app_doc == doc.Document,\n"
            "            doc.Document != object(),\n"
            "            hash(doc) == hash(expected_gui_doc),\n"
            "            hash(doc.Document) == hash(expected_app_doc),\n"
            "            repr(doc) == repr(expected_gui_doc),\n"
            "            repr(doc.Document) == repr(expected_app_doc),\n"
            "            doc.getObject('FirstObj') is not None,\n"
            "        ))\n"
            "    def slotActivateDocument(self, doc):\n"
            "        activated.append(doc)\n"
            "\n"
            "obs = RelabelObserver()\n"
            "cleanup.append(obs)\n"
            "Gui.addDocumentObserver(obs)\n"));
    }

    // 1. A single owner operation changes the label twice before deferred GUI
    // callbacks pump. The first label also exercises JSON quote/backslash
    // escaping. Both queued events must deliver their respective labels in order.
    const std::string firstLabel = R"(First "Alpha" \Label)";
    const std::string secondLabel = "Second Beta";
    ASSERT_FALSE(PyGILState_Check());
    ASSERT_NE(_document->executionLane(), nullptr);
    _document->executionLane()->dispatchToOwner([&] {
        _document->Label.setValue(firstLabel);
        _document->Label.setValue(secondLabel);
    });

    EXPECT_EQ(_document->Label.getStrValue(), secondLabel);
    {
        Base::PyGILStateLocker gil;
        EXPECT_TRUE(readLogAndClear().empty());
    }

    EXPECT_EQ(pumpCount(2), 2U);
    {
        Base::PyGILStateLocker gil;
        EXPECT_EQ(
            readLogAndClear(),
            (EventLog {{firstLabel, _docName}, {secondLabel, _docName}}));
        ASSERT_TRUE(runScript(
            "assert len(contract_checks) == 2, contract_checks\n"
            "assert all(all(row) for row in contract_checks), contract_checks\n"
            "assert len(snapshots) == 2\n"
            "assert snapshots[0].Document.Label == 'First \"Alpha\" \\\\Label', snapshots[0].Document.Label\n"
            "assert snapshots[1].Document.Label == 'Second Beta', snapshots[1].Document.Label\n"
            "assert snapshots[0] == snapshots[1]\n"
            "assert snapshots[0].Document == snapshots[1].Document\n"
            "snapshots[0].Document.Comment = 'from-relabel-snapshot'\n"
            "snapshots[0].Modified = False\n"
            "assert expected_app_doc.Label == 'Second Beta'\n"));
    }
    EXPECT_EQ(_document->Comment.getStrValue(), "from-relabel-snapshot");

    // 2. An empty label captured on the first event must not be confused with
    // an absent label field and fall back to the later live label.
    {
        App::DocumentExecutionLaneGuiDispatchPumpScope pumpScope;
        ASSERT_FALSE(Gui::GuiPythonGate::gilAvailableForNonBlockingAcquire());
        _document->Label.setValue("");
        _document->Label.setValue("AfterEmpty");
    }
    EXPECT_EQ(pumpCount(2), 2U);
    {
        Base::PyGILStateLocker gil;
        EXPECT_EQ(
            readLogAndClear(),
            (EventLog {{"", _docName}, {"AfterEmpty", _docName}}));
    }

    // 3. A legacy synthetic RelabelDocument payload without a label field falls
    // back to the live document wrapper, and non-relabel document events still
    // deliver the live Gui::Document directly.
    {
        const auto token = tokenFor("obs");
        Gui::GuiPythonObserverValueEvent legacyEvent;
        legacyEvent.document = _document->collaborationRevisions().documentIdentity().value_or(
            App::DocumentRevisionIdentityBinding {});
        legacyEvent.observerToken = token;
        legacyEvent.eventKind = "RelabelDocument";
        legacyEvent.payloadJson = std::string(R"({"document":")") + _docName + R"("})";
        Gui::GuiPythonGate::enqueueObserverValueEvent(std::move(legacyEvent));
    }
    {
        App::DocumentExecutionLaneGuiDispatchPumpScope pumpScope;
        ASSERT_FALSE(Gui::GuiPythonGate::gilAvailableForNonBlockingAcquire());
        Gui::Application::Instance->signalActiveDocument(*_guiDocument);
    }
    EXPECT_EQ(pumpCount(2), 2U);
    {
        Base::PyGILStateLocker gil;
        EXPECT_EQ(readLogAndClear(), (EventLog {{"AfterEmpty", _docName}}));
        ASSERT_TRUE(runScript(
            "assert len(activated) == 1 and activated[0] is expected_gui_doc, activated\n"));
    }

    // 4. Retained relabel snapshots stay safe after document close: the captured
    // label value remains readable while live attribute access raises ReferenceError.
    ASSERT_TRUE(App::GetApplication().closeDocument(_docName.c_str()));
    _document = nullptr;
    _guiDocument = nullptr;
    {
        Base::PyGILStateLocker gil;
        ASSERT_TRUE(runScript(
            "assert snapshots[0].Document.Label == 'First \"Alpha\" \\\\Label'\n"
            "try:\n"
            "    _ = snapshots[0].Document.Name\n"
            "    assert False, 'expected ReferenceError for deleted document'\n"
            "except ReferenceError:\n"
            "    pass\n"));
    }
}

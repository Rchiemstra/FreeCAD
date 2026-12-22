// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <src/App/InitApplication.h>
#include <src/TimeScale.h>

#include <App/Application.h>
#include <App/Document.h>
#include <App/DocumentCollaborationService.h>
#include <App/DocumentCommandHandle.h>
#include <App/DocumentExecutionLane.h>
#include <App/DocumentHandle.h>
#include <App/DocumentObject.h>
#include <App/DocumentWouldBlock.h>
#include <App/FeatureTest.h>
#include <App/MainThreadSignal.h>
#include <App/Property.h>
#include <App/PropertyContainer.h>
#include <App/private/MainThreadSignalTestHooks.h>
#include <Base/Interpreter.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>

namespace App::Internal
{
void setPostMarkClosingHookForTesting(void (*hook)());
}

namespace
{

const App::PropertyContainer* resolverContainer = nullptr;
App::Document* resolverDocument = nullptr;

App::Document* resolveTestContainer(const App::PropertyContainer* container) noexcept
{
    return container == resolverContainer ? resolverDocument : nullptr;
}

class ScopedResolverProvider
{
public:
    ScopedResolverProvider() { App::retainPropertyMutationGuiResolver(&resolveTestContainer); }
    ~ScopedResolverProvider() { App::releasePropertyMutationGuiResolver(&resolveTestContainer); }
    ScopedResolverProvider(const ScopedResolverProvider&) = delete;
    ScopedResolverProvider& operator=(const ScopedResolverProvider&) = delete;
};

// The App test binary has no QApplication. These hooks make the current thread
// look like the GUI/main thread and service marshalled lane work synchronously,
// reproducing the GUI close path without a real event loop.
class GuiThreadSignalHarness final
{
public:
    GuiThreadSignalHarness()
        : _mainThread(std::this_thread::get_id())
    {
        Active = this;
        _previous = App::Test::exchangeMainThreadSignalHooks(
            {&isMainThread, &invokeOnMain, &serviceMarshalledTasks}
        );
    }

    ~GuiThreadSignalHarness()
    {
        drain(std::chrono::milliseconds::zero());
        static_cast<void>(App::Test::exchangeMainThreadSignalHooks(_previous));
        Active = nullptr;
    }

    GuiThreadSignalHarness(const GuiThreadSignalHarness&) = delete;
    GuiThreadSignalHarness& operator=(const GuiThreadSignalHarness&) = delete;

    void drain(const std::chrono::milliseconds maxWait)
    {
        std::deque<Task> batch;
        {
            std::unique_lock lock(_mutex);
            if (_tasks.empty() && maxWait.count() > 0) {
                _changed.wait_for(lock, maxWait, [&] { return !_tasks.empty(); });
            }
            batch.swap(_tasks);
        }
        run(batch);
    }

    bool drainPendingTask(const std::chrono::milliseconds timeout)
    {
        std::deque<Task> batch;
        {
            std::unique_lock lock(_mutex);
            if (!_changed.wait_for(lock, timeout, [&] { return !_tasks.empty(); })) {
                return false;
            }
            batch.swap(_tasks);
        }
        run(batch);
        return true;
    }

private:
    struct Task
    {
        std::function<void()> fn;
        std::shared_ptr<std::promise<void>> blockingResult;
    };

    static void run(std::deque<Task>& batch)
    {
        while (!batch.empty()) {
            Task task = std::move(batch.front());
            batch.pop_front();
            if (task.blockingResult) {
                App::MainThreadSignalConfig::BlockingInvokeScope blocking;
                try {
                    task.fn();
                    task.blockingResult->set_value();
                }
                catch (...) {
                    task.blockingResult->set_exception(std::current_exception());
                }
            }
            else {
                task.fn();
            }
        }
    }

    static bool isMainThread()
    {
        return Active != nullptr && std::this_thread::get_id() == Active->_mainThread;
    }

    static void invokeOnMain(std::function<void()>&& fn, const bool blocking)
    {
        if (!Active || isMainThread()) {
            fn();
            return;
        }
        Task task {std::move(fn), nullptr};
        std::future<void> future;
        if (blocking) {
            task.blockingResult = std::make_shared<std::promise<void>>();
            future = task.blockingResult->get_future();
        }
        {
            std::lock_guard lock(Active->_mutex);
            Active->_tasks.push_back(std::move(task));
        }
        Active->_changed.notify_one();
        if (blocking) {
            std::optional<Base::PyGILStateRelease> release;
            if (Py_IsInitialized() && PyGILState_Check()) {
                release.emplace();
            }
            future.get();
        }
    }

    static void serviceMarshalledTasks(const std::chrono::milliseconds maxWait)
    {
        if (Active) {
            Active->drain(maxWait);
        }
    }

    static inline GuiThreadSignalHarness* Active {nullptr};
    std::thread::id _mainThread;
    App::Test::MainThreadSignalHooks _previous {};
    std::mutex _mutex;
    std::condition_variable _changed;
    std::deque<Task> _tasks;
};

class ScopedPostMarkClosingHook final
{
public:
    explicit ScopedPostMarkClosingHook(std::function<void()> callback)
        : _callback(std::move(callback))
    {
        Active = this;
        App::Internal::setPostMarkClosingHookForTesting(&invoke);
    }

    ~ScopedPostMarkClosingHook()
    {
        App::Internal::setPostMarkClosingHookForTesting(nullptr);
        Active = nullptr;
        if (!_invoked && _callback) {
            try {
                _callback();
            }
            catch (...) {
            }
        }
    }

    ScopedPostMarkClosingHook(const ScopedPostMarkClosingHook&) = delete;
    ScopedPostMarkClosingHook& operator=(const ScopedPostMarkClosingHook&) = delete;

    [[nodiscard]] bool invoked() const noexcept { return _invoked; }

private:
    static void invoke()
    {
        if (!Active || Active->_invoked) {
            return;
        }
        Active->_invoked = true;
        Active->_callback();
    }

    static inline ScopedPostMarkClosingHook* Active {nullptr};
    std::function<void()> _callback;
    bool _invoked {false};
};

class PropertyMutationCloseGuardTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
    }

    void SetUp() override
    {
        _docName = App::GetApplication().getUniqueDocumentName("PropMutationCloseGuard");
        _doc = App::GetApplication().newDocument(_docName.c_str(), "PropMutationCloseGuard");
        ASSERT_NE(_doc, nullptr);
    }

    void TearDown() override
    {
        if (_doc && App::GetApplication().getDocument(_docName.c_str()) == _doc) {
            App::GetApplication().closeDocument(_docName.c_str());
        }
        _doc = nullptr;
    }

    void runPython(const std::string& script)
    {
        Base::PyGILStateLocker gil;
        try {
            Base::Interpreter().runString(script.c_str());
        }
        catch (const Base::Exception& exception) {
            ADD_FAILURE() << "Python script failed: " << exception.what();
        }
        catch (const std::exception& exception) {
            ADD_FAILURE() << "Python script failed: " << exception.what();
        }
    }

    void expectSurvivedThenClose(const std::string& valueCheck)
    {
        ASSERT_EQ(App::GetApplication().getDocument(_docName.c_str()), _doc);

        const std::string script = "import FreeCAD\n"
                                   "doc_name = '"
            + _docName
            + "'\n"
              "doc = FreeCAD.getDocument(doc_name)\n"
              "assert doc is not None\n"
              "obj = doc.getObject('Target')\n"
            + valueCheck
            + "FreeCAD.closeDocument(doc_name)\n"
              "assert doc_name not in FreeCAD.listDocuments()\n";
        runPython(script);
        EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), nullptr);
        _doc = nullptr;
    }

    std::string _docName;
    App::Document* _doc {nullptr};
};

TEST_F(PropertyMutationCloseGuardTest, ResolverRemainsInstalledUntilLastProviderReleases)
{
    App::PropertyContainer container;
    ASSERT_EQ(container.propertyMutationGuardDocument(), nullptr);
    resolverContainer = &container;
    resolverDocument = _doc;
    {
        ScopedResolverProvider first;
        EXPECT_EQ(container.propertyMutationGuardDocument(), _doc);
        {
            ScopedResolverProvider second;
            EXPECT_EQ(container.propertyMutationGuardDocument(), _doc);
        }
        EXPECT_EQ(container.propertyMutationGuardDocument(), _doc);
    }
    EXPECT_EQ(container.propertyMutationGuardDocument(), nullptr);
    resolverContainer = nullptr;
    resolverDocument = nullptr;
}

TEST_F(PropertyMutationCloseGuardTest, PythonBeforeChangeObserverCannotCloseDocument)
{
    auto* object = _doc->addObject<App::FeatureTest>("Target");
    ASSERT_NE(object, nullptr);
    object->Integer.setValue(10);

    int closeAdmissionCount = 0;
    auto admissionConnection = App::GetApplication().signalBeforeCloseDocumentAdmission.connect(
        [&](App::Document& document) {
            if (&document == _doc) {
                ++closeAdmissionCount;
            }
        }
    );

    GuiThreadSignalHarness gui;
    ASSERT_TRUE(App::DocumentWouldBlock::isGuiThread());

    runPython("import FreeCAD\n"
              "doc_name = '" + _docName + "'\n"
              "doc = FreeCAD.getDocument(doc_name)\n"
              "obj = doc.getObject('Target')\n"
              "state = {'before': [], 'changed': [], 'succeeded': False, 'errors': []}\n"
              "class ReentrantObserver:\n"
              "    def slotBeforeChangeObject(self, o, prop):\n"
              "        if o.Document.Name != doc_name or prop != 'Integer':\n"
              "            return\n"
              "        state['before'].append(prop)\n"
              "        try:\n"
              "            FreeCAD.closeDocument(doc_name)\n"
              "            state['succeeded'] = True\n"
              "        except RuntimeError as exc:\n"
              "            state['errors'].append(str(exc))\n"
              "    def slotChangedObject(self, o, prop):\n"
              "        if o.Document.Name != doc_name or prop != 'Integer':\n"
              "            return\n"
              "        state['changed'].append(prop)\n"
              "obs = ReentrantObserver()\n"
              "FreeCAD.addDocumentObserver(obs)\n"
              "try:\n"
              "    obj.Integer = 42\n"
              "finally:\n"
              "    FreeCAD.removeDocumentObserver(obs)\n"
              "assert FreeCAD.getDocument(doc_name) is not None, 'document was destroyed'\n"
              "assert state['before'] == ['Integer'], state\n"
              "assert state['changed'] == ['Integer'], state\n"
              "assert state['succeeded'] is False, state\n"
              "assert len(state['errors']) == 1, state\n"
              "assert obj.Integer == 42, obj.Integer\n");

    admissionConnection.disconnect();
    EXPECT_EQ(closeAdmissionCount, 0)
        << "a refused reentrant close must not emit close admission";
    ASSERT_EQ(App::GetApplication().getDocument(_docName.c_str()), _doc);
    EXPECT_EQ(object->Integer.getValue(), 42);

    expectSurvivedThenClose("assert obj.Integer == 42, obj.Integer\n");
}

TEST_F(PropertyMutationCloseGuardTest, PythonChangedObserverCannotCloseDocument)
{
    auto* object = _doc->addObject<App::FeatureTest>("Target");
    ASSERT_NE(object, nullptr);
    object->Float.setValue(1.5);

    GuiThreadSignalHarness gui;
    ASSERT_TRUE(App::DocumentWouldBlock::isGuiThread());

    runPython("import FreeCAD\n"
              "doc_name = '" + _docName + "'\n"
              "doc = FreeCAD.getDocument(doc_name)\n"
              "obj = doc.getObject('Target')\n"
              "state = {'changed': 0, 'succeeded': False, 'errors': []}\n"
              "class ReentrantChangedObserver:\n"
              "    def slotChangedObject(self, o, prop):\n"
              "        if o.Document.Name != doc_name or prop != 'Float':\n"
              "            return\n"
              "        state['changed'] += 1\n"
              "        try:\n"
              "            FreeCAD.closeDocument(doc)\n"
              "            state['succeeded'] = True\n"
              "        except RuntimeError as exc:\n"
              "            state['errors'].append(str(exc))\n"
              "obs = ReentrantChangedObserver()\n"
              "FreeCAD.addDocumentObserver(obs)\n"
              "try:\n"
              "    obj.Float = 3.25\n"
              "finally:\n"
              "    FreeCAD.removeDocumentObserver(obs)\n"
              "assert state['changed'] == 1, state\n"
              "assert state['succeeded'] is False, state\n"
              "assert len(state['errors']) == 1, state\n"
              "assert obj.Float == 3.25, obj.Float\n"
              "assert FreeCAD.getDocument(doc_name) is not None\n");

    ASSERT_EQ(App::GetApplication().getDocument(_docName.c_str()), _doc);
    EXPECT_DOUBLE_EQ(object->Float.getValue(), 3.25);

    expectSurvivedThenClose("assert obj.Float == 3.25, obj.Float\n");
}

TEST_F(PropertyMutationCloseGuardTest, PythonObserverCannotCloseAsyncDuringMutation)
{
    auto* object = _doc->addObject<App::FeatureTest>("Target");
    ASSERT_NE(object, nullptr);
    object->Integer.setValue(2);

    GuiThreadSignalHarness gui;
    ASSERT_TRUE(App::DocumentWouldBlock::isGuiThread());

    runPython("import FreeCAD\n"
              "doc_name = '" + _docName + "'\n"
              "doc = FreeCAD.getDocument(doc_name)\n"
              "obj = doc.getObject('Target')\n"
              "state = {'succeeded': False, 'errors': []}\n"
              "class AsyncCloseObserver:\n"
              "    def slotBeforeChangeObject(self, o, prop):\n"
              "        if o.Document.Name != doc_name or prop != 'Integer':\n"
              "            return\n"
              "        try:\n"
              "            o.Document.closeAsync()\n"
              "            state['succeeded'] = True\n"
              "        except RuntimeError as exc:\n"
              "            state['errors'].append(str(exc))\n"
              "obs = AsyncCloseObserver()\n"
              "FreeCAD.addDocumentObserver(obs)\n"
              "try:\n"
              "    obj.Integer = 9\n"
              "finally:\n"
              "    FreeCAD.removeDocumentObserver(obs)\n"
              "assert state['succeeded'] is False, state\n"
              "assert len(state['errors']) == 1, state\n"
              "assert 'close after' in state['errors'][0].lower(), state\n"
              "assert 'lane is busy' not in state['errors'][0].lower(), state\n"
              "assert obj.Integer == 9\n"
              "assert FreeCAD.getDocument(doc_name) is not None\n");

    ASSERT_EQ(App::GetApplication().getDocument(_docName.c_str()), _doc);
    EXPECT_EQ(object->Integer.getValue(), 9);

    expectSurvivedThenClose("assert obj.Integer == 9, obj.Integer\n");
}

TEST_F(PropertyMutationCloseGuardTest, PythonCloseAsyncCanRetryAfterAForeignFrame)
{
    GuiThreadSignalHarness gui;
    int closeAdmissions = 0;
    fastsignals::scoped_connection admission =
        App::GetApplication().signalBeforeCloseDocumentAdmission.connect(
            [&](const App::Document& document) {
                if (&document == _doc) {
                    ++closeAdmissions;
                }
            });
    std::promise<void> frameStarted;
    auto active = frameStarted.get_future();
    std::promise<void> releaseFrame;
    auto released = releaseFrame.get_future();
    std::jthread worker([&, release = std::move(released)] {
        App::Document::PropertyMutationFrameGuard guard(*_doc);
        frameStarted.set_value();
        release.wait();
    });
    const auto timeout = tests::scaledTimeout(std::chrono::seconds(5));
    const bool frameActive = active.wait_for(timeout) == std::future_status::ready;
    const std::string getDocument = "import FreeCAD\ndoc = FreeCAD.getDocument('"
        + _docName + "')\n";
    if (frameActive) {
        runPython(getDocument +
                  "try:\n"
                  "    doc.closeAsync()\n"
                  "except RuntimeError as error:\n"
                  "    assert 'lane is busy' in str(error), error\n"
                  "else:\n"
                  "    raise AssertionError('Close was admitted during a property frame')\n");
        App::MainThreadSignalConfig::BlockingInvokeScope blocking;
        runPython(getDocument +
                  "try:\n"
                  "    doc.closeAsync()\n"
                  "except RuntimeError as error:\n"
                  "    assert 'close after' in str(error).lower(), error\n"
                  "    assert 'lane is busy' not in str(error), error\n"
                  "else:\n"
                  "    raise AssertionError('Close was admitted inside the blocking callback')\n");
    }
    releaseFrame.set_value();
    worker.join();
    ASSERT_TRUE(frameActive);
    EXPECT_EQ(closeAdmissions, 0);

    {
        // A blocking GUI notification can request asynchronous close once it
        // no longer holds or blocks a property mutation frame.
        App::MainThreadSignalConfig::BlockingInvokeScope blocking;
        runPython(getDocument + "close_handle = doc.closeAsync()\n");
    }
    bool reachedClosing = false;
    {
        ScopedPostMarkClosingHook closingHook([] {});
        ASSERT_TRUE(gui.drainPendingTask(timeout));
        reachedClosing = closingHook.invoked();
    }
    EXPECT_TRUE(reachedClosing);
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), nullptr);
    EXPECT_EQ(closeAdmissions, 1);
}

TEST_F(PropertyMutationCloseGuardTest, PythonCloseAsyncInitialVetoHasNoAdmissionEffects)
{
    GuiThreadSignalHarness gui;
    int admissions = 0;
    int lifecycleAdmissions = 0;
    const fastsignals::scoped_connection admission =
        App::GetApplication().signalBeforeCloseDocumentAdmission.connect(
            [&](App::Document& document) { if (&document == _doc) { ++admissions; } });
    const fastsignals::scoped_connection lifecycleAdmission =
        App::GetApplication().signalBeforeCloseDocumentLifecycleAdmission.connect(
            [&](App::Document& document) { if (&document == _doc) { ++lifecycleAdmissions; } });
    struct OwnerTaskCleanup
    {
        std::promise<void> release;
        std::future<void> held;
        bool released {false};
        void finish()
        {
            if (!released) {
                released = true;
                release.set_value();
            }
            if (held.valid()) {
                held.wait();
            }
        }
        ~OwnerTaskCleanup() { finish(); }
    } ownerTask;
    auto entered = std::make_shared<std::promise<void>>();
    auto started = entered->get_future();
    auto released = ownerTask.release.get_future().share();
    ownerTask.held = _doc->executionLane()->postToOwner([entered, released] {
        entered->set_value();
        released.wait();
    });
    ASSERT_EQ(started.wait_for(tests::scaledTimeout(std::chrono::seconds(5))),
              std::future_status::ready);
    _doc->setClosable(false);
    runPython("import FreeCAD\n"
              "doc = FreeCAD.getDocument('" + _docName + "')\n"
              "try:\n"
              "    handle = doc.closeAsync()\n"
              "except RuntimeError as error:\n"
              "    assert 'not closable' in str(error), error\n"
              "else:\n"
              "    handle.cancel()\n"
              "    raise AssertionError('vetoed close was accepted')\n");
    EXPECT_EQ(admissions, 0);
    EXPECT_EQ(lifecycleAdmissions, 0);
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), _doc);
    _doc->setClosable(true);
    ownerTask.finish();
    const auto deadline = std::chrono::steady_clock::now() + tests::scaledTimeout(std::chrono::seconds(5));
    while (!_doc->executionLane()->permitsApplicationClose()
           && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_TRUE(_doc->executionLane()->permitsApplicationClose());
}

TEST_F(PropertyMutationCloseGuardTest, PythonCloseAsyncNotifiesOnlyAfterBusyCommandRetires)
{
    GuiThreadSignalHarness gui;
    struct OwnerTaskCleanup
    {
        std::promise<void> release;
        std::future<void> held;
        bool released {false};

        void releaseAndWait()
        {
            if (!released) {
                released = true;
                release.set_value();
            }
            if (held.valid()) {
                held.wait();
            }
        }
        ~OwnerTaskCleanup() { releaseAndWait(); }
    } ownerTask;
    int admissions = 0;
    bool notifiedBeforeClosing = false;
    fastsignals::scoped_connection admission =
        App::GetApplication().signalBeforeCloseDocumentAdmission.connect(
            [&](const App::Document& document) {
                if (&document == _doc) {
                    ++admissions;
                    notifiedBeforeClosing =
                        App::GetApplication().getDocument(_docName.c_str()) == _doc;
                }
            });
    auto lane = _doc->executionLane();
    ASSERT_TRUE(lane);
    auto ownerStarted = std::make_shared<std::promise<void>>();
    auto started = ownerStarted->get_future();
    auto released = ownerTask.release.get_future().share();
    ownerTask.held = lane->postToOwner([ownerStarted, released] {
        ownerStarted->set_value();
        released.wait();
    });
    const auto timeout = tests::scaledTimeout(std::chrono::seconds(5));
    ASSERT_EQ(started.wait_for(timeout), std::future_status::ready);

    auto execution = _doc->executionHandle();
    App::DocumentCommand command;
    command.kind = App::DocumentCommandKind::Undo;
    command.document = execution.identity();
    const auto outcome = execution.trySubmit(std::move(command));
    ASSERT_TRUE(outcome.accepted());
    App::DocumentCommandHandle busyCommand(outcome.commandId, execution.identity());
    const std::string getDocument = "import FreeCAD\ndoc = FreeCAD.getDocument('"
        + _docName + "')\n";
    runPython(getDocument +
              "try:\n"
              "    doc.closeAsync()\n"
              "except RuntimeError as error:\n"
              "    assert 'lane is busy' in str(error), error\n"
              "else:\n"
              "    raise AssertionError('Close was admitted while a command was active')\n");
    EXPECT_EQ(admissions, 0);
    ownerTask.releaseAndWait();
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!busyCommand.status().terminal() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_TRUE(busyCommand.status().terminal());

    runPython(getDocument + "close_handle = doc.closeAsync()\n");
    ASSERT_TRUE(gui.drainPendingTask(timeout));
    EXPECT_EQ(admissions, 1);
    EXPECT_TRUE(notifiedBeforeClosing);
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), nullptr);
}

TEST_F(PropertyMutationCloseGuardTest, SingleCloseDrainsForeignLifecyclePinWithGilHeld)
{
    const auto identity = _doc->collaborationIdentity();
    const auto gate = App::propertyLinkLifetimeGate(_doc->collaborationService()).lock();
    ASSERT_TRUE(gate);
    std::promise<bool> pinReady;
    auto ready = pinReady.get_future();
    std::promise<void> closingPublished;
    auto closing = closingPublished.get_future();
    std::jthread worker([gate, &pinReady, closing = std::move(closing)]() mutable {
        auto pin = App::propertyLinkPinLifetimeGate(gate);
        pinReady.set_value(static_cast<bool>(pin));
        if (!pin) {
            return;
        }
        closing.wait();
        // Releasing the pin requires the draining close to drop the GIL first.
        Base::PyGILStateLocker gil;
        pin.reset();
    });
    ASSERT_EQ(ready.wait_for(tests::scaledTimeout(std::chrono::seconds(5))),
              std::future_status::ready);
    ASSERT_TRUE(ready.get());
    {
        GuiThreadSignalHarness gui;
        EXPECT_FALSE(App::GetApplication().closeDocument(_docName.c_str()));
        EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), _doc);
        EXPECT_EQ(_doc->collaborationIdentity(), identity);
    }
    bool closed = false;
    bool hookInvoked = false;
    {
        ScopedPostMarkClosingHook closingHook([&] { closingPublished.set_value(); });
        {
            Base::PyGILStateLocker gil;
            ASSERT_TRUE(PyGILState_Check());
            closed = App::GetApplication().closeDocument(_docName.c_str());
        }
        hookInvoked = closingHook.invoked();
    }
    worker.join();
    EXPECT_TRUE(closed);
    EXPECT_TRUE(hookInvoked);
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), nullptr);
    _doc = nullptr;
}

TEST_F(PropertyMutationCloseGuardTest, BlockingNotificationCloseAdviceReflectsMutationFrame)
{
    GuiThreadSignalHarness gui;
    int closeAdmissions = 0;
    fastsignals::scoped_connection admission =
        App::GetApplication().signalBeforeCloseDocumentAdmission.connect(
            [&](const App::Document& document) {
                if (&document == _doc) {
                    ++closeAdmissions;
                }
            });
    const std::string getDocument = "import FreeCAD\nname = '" + _docName + "'\n";
    {
        App::MainThreadSignalConfig::BlockingInvokeScope blocking;
        runPython(getDocument +
                  "try:\n"
                  "    FreeCAD.closeDocument(name)\n"
                  "except RuntimeError as error:\n"
                  "    assert 'blocking document notification' in str(error), error\n"
                  "    assert 'Document.closeAsync()' in str(error), error\n"
                  "else:\n"
                  "    raise AssertionError('close succeeded inside blocking notification')\n");
    }
    {
        App::Document::PropertyMutationFrameGuard frame(*_doc);
        App::MainThreadSignalConfig::BlockingInvokeScope blocking;
        runPython(getDocument +
                  "try:\n"
                  "    FreeCAD.closeDocument(name)\n"
                  "except RuntimeError as error:\n"
                  "    assert 'blocking document notification' in str(error), error\n"
                  "    assert 'close after' in str(error), error\n"
                  "    assert 'Document.closeAsync()' not in str(error), error\n"
                  "else:\n"
                  "    raise AssertionError('close succeeded during active mutation')\n");
    }
    EXPECT_EQ(closeAdmissions, 0);
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), _doc);
    runPython(getDocument + "FreeCAD.closeDocument(name)\n");
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), nullptr);
    _doc = nullptr;
}

TEST_F(PropertyMutationCloseGuardTest, SiblingDocumentStillClosesDuringMutation)
{
    auto* object = _doc->addObject<App::FeatureTest>("Target");
    ASSERT_NE(object, nullptr);
    object->Integer.setValue(4);

    const std::string siblingName =
        App::GetApplication().getUniqueDocumentName("PropMutationCloseSibling");
    App::Document* sibling =
        App::GetApplication().newDocument(siblingName.c_str(), "Sibling");
    ASSERT_NE(sibling, nullptr);

    GuiThreadSignalHarness gui;

    runPython("import FreeCAD\n"
              "doc_name = '" + _docName + "'\n"
              "sibling = '" + siblingName + "'\n"
              "doc = FreeCAD.getDocument(doc_name)\n"
              "obj = doc.getObject('Target')\n"
              "state = {'closed_sibling': False}\n"
              "class SiblingCloseObserver:\n"
              "    def slotBeforeChangeObject(self, o, prop):\n"
              "        if o.Document.Name != doc_name or prop != 'Integer':\n"
              "            return\n"
              "        FreeCAD.closeDocument(sibling)\n"
              "        state['closed_sibling'] = sibling not in FreeCAD.listDocuments()\n"
              "obs = SiblingCloseObserver()\n"
              "FreeCAD.addDocumentObserver(obs)\n"
              "try:\n"
              "    obj.Integer = 7\n"
              "finally:\n"
              "    FreeCAD.removeDocumentObserver(obs)\n"
              "assert state['closed_sibling'], 'sibling close was refused'\n"
              "assert obj.Integer == 7\n"
              "assert FreeCAD.getDocument(doc_name) is not None\n");

    EXPECT_EQ(App::GetApplication().getDocument(siblingName.c_str()), nullptr);
    ASSERT_EQ(App::GetApplication().getDocument(_docName.c_str()), _doc);
    EXPECT_EQ(object->Integer.getValue(), 7);

    expectSurvivedThenClose("assert obj.Integer == 7, obj.Integer\n");
}

TEST_F(PropertyMutationCloseGuardTest, DocumentPropertyObserverCannotCloseDocument)
{
    GuiThreadSignalHarness gui;
    ASSERT_TRUE(App::DocumentWouldBlock::isGuiThread());

    runPython("import FreeCAD\n"
              "doc_name = '" + _docName + "'\n"
              "state = {'before': [], 'changed': [], 'succeeded': False, 'errors': []}\n"
              "class DocumentObserver:\n"
              "    def slotBeforeChangeDocument(self, doc, prop):\n"
              "        if doc.Name != doc_name or prop != 'Label':\n"
              "            return\n"
              "        state['before'].append(prop)\n"
              "        try:\n"
              "            FreeCAD.closeDocument(doc_name)\n"
              "            state['succeeded'] = True\n"
              "        except RuntimeError as exc:\n"
              "            state['errors'].append(str(exc))\n"
              "    def slotChangedDocument(self, doc, prop):\n"
              "        if doc.Name != doc_name or prop != 'Label':\n"
              "            return\n"
              "        state['changed'].append(prop)\n"
              "obs = DocumentObserver()\n"
              "FreeCAD.addDocumentObserver(obs)\n"
              "try:\n"
              "    FreeCAD.getDocument(doc_name).Label = 'RenamedDuringSetter'\n"
              "finally:\n"
              "    FreeCAD.removeDocumentObserver(obs)\n"
              "assert state['before'] == ['Label'], state\n"
              "assert state['changed'] == ['Label'], state\n"
              "assert state['succeeded'] is False, state\n"
              "assert len(state['errors']) == 1, state\n"
              "assert FreeCAD.getDocument(doc_name).Label == 'RenamedDuringSetter'\n");

    ASSERT_EQ(App::GetApplication().getDocument(_docName.c_str()), _doc);
    EXPECT_EQ(_doc->Label.getStrValue(), "RenamedDuringSetter");

    expectSurvivedThenClose("assert doc.Label == 'RenamedDuringSetter', doc.Label\n");
}

TEST_F(PropertyMutationCloseGuardTest, PythonDestructorCannotCloseDuringSetter)
{
    auto* object = _doc->addObject<App::FeatureTest>("Target");
    ASSERT_NE(object, nullptr);
    ASSERT_NE(object->addDynamicProperty("App::PropertyPythonObject", "Payload"), nullptr);

    GuiThreadSignalHarness gui;

    runPython("import FreeCAD\n"
              "doc_name = '" + _docName + "'\n"
              "doc = FreeCAD.getDocument(doc_name)\n"
              "obj = doc.getObject('Target')\n"
              "state = {'succeeded': False, 'errors': []}\n"
              "class ClosingOnDel:\n"
              "    def __del__(self):\n"
              "        try:\n"
              "            FreeCAD.closeDocument(doc_name)\n"
              "            state['succeeded'] = True\n"
              "        except RuntimeError as exc:\n"
              "            state['errors'].append(str(exc))\n"
              "obj.Payload = ClosingOnDel()\n"
              "obj.Payload = None\n"
              "assert state['succeeded'] is False, state\n"
              "assert len(state['errors']) == 1, state\n"
              "assert obj.Payload is None, obj.Payload\n"
              "assert FreeCAD.getDocument(doc_name) is not None\n");

    ASSERT_EQ(App::GetApplication().getDocument(_docName.c_str()), _doc);
    expectSurvivedThenClose("assert obj.Payload is None, obj.Payload\n");
}

TEST_F(PropertyMutationCloseGuardTest, PythonStatusConversionCannotCloseDocument)
{
    auto* object = _doc->addObject<App::FeatureTest>("Target");
    ASSERT_NE(object, nullptr);

    GuiThreadSignalHarness gui;

    runPython("import FreeCAD\n"
              "doc_name = '" + _docName + "'\n"
              "doc = FreeCAD.getDocument(doc_name)\n"
              "obj = doc.getObject('Target')\n"
              "state = {'succeeded': False, 'errors': []}\n"
              "class ClosingMode:\n"
              "    def __index__(self):\n"
              "        try:\n"
              "            FreeCAD.closeDocument(doc_name)\n"
              "            state['succeeded'] = True\n"
              "        except RuntimeError as exc:\n"
              "            state['errors'].append(str(exc))\n"
              "        return 2\n"
              "    def __int__(self):\n"
              "        return self.__index__()\n"
              "obj.setEditorMode('Integer', ClosingMode())\n"
              "assert state['succeeded'] is False, state\n"
              "assert len(state['errors']) == 1, state\n"
              "assert 'Hidden' in obj.getEditorMode('Integer')\n"
              "assert 'ReadOnly' not in obj.getEditorMode('Integer')\n"
              "assert FreeCAD.getDocument(doc_name) is not None\n");

    ASSERT_EQ(App::GetApplication().getDocument(_docName.c_str()), _doc);
    expectSurvivedThenClose(
        "assert 'Hidden' in obj.getEditorMode('Integer')\n"
        "assert 'ReadOnly' not in obj.getEditorMode('Integer')\n");
}

TEST_F(PropertyMutationCloseGuardTest, ExceptionDuringSetterReleasesGuardAndLaterCloseSucceeds)
{
    auto* object = _doc->addObject<App::FeatureTest>("Target");
    ASSERT_NE(object, nullptr);

    GuiThreadSignalHarness gui;

    // An exception thrown while the changed observer runs must unwind through
    // the guard so the explicit close below is admitted.
    auto connection = object->Integer.signalChanged.connect(
        [](const App::Property&) { throw std::runtime_error("changed observer failed"); }
    );
    EXPECT_THROW(object->Integer.setValue(5), std::runtime_error);
    connection.disconnect();

    ASSERT_EQ(App::GetApplication().getDocument(_docName.c_str()), _doc);
    runPython("import FreeCAD\n"
              "FreeCAD.closeDocument('" + _docName + "')\n"
              "assert '" + _docName + "' not in FreeCAD.listDocuments()\n");
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), nullptr);
    _doc = nullptr;
}

}  // namespace

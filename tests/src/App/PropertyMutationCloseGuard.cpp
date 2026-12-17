// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <src/App/InitApplication.h>

#include <App/Application.h>
#include <App/Document.h>
#include <App/DocumentCommand.h>
#include <App/DocumentExecutionLane.h>
#include <App/DocumentHandle.h>
#include <App/DocumentObject.h>
#include <App/DocumentObserverPython.h>
#include <App/DocumentWouldBlock.h>
#include <App/FeatureTest.h>
#include <App/MainThreadSignal.h>
#include <App/Property.h>
#include <App/PropertyContainer.h>
#include <App/PropertyPythonObject.h>
#include <App/PropertyStandard.h>
#include <Base/Reader.h>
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
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>

namespace
{

class GuiThreadSignalHarness final
{
public:
    GuiThreadSignalHarness()
        : _mainThread(std::this_thread::get_id())
    {
        Active = this;
        _previous = App::Test::exchangeMainThreadSignalHooks(
            {&isMainThread, &invokeOnMain, &serviceMarshalledTasks});
    }

    ~GuiThreadSignalHarness()
    {
        drain(std::chrono::milliseconds::zero());
        static_cast<void>(App::Test::exchangeMainThreadSignalHooks(_previous));
        Active = nullptr;
    }

    GuiThreadSignalHarness(const GuiThreadSignalHarness&) = delete;
    GuiThreadSignalHarness& operator=(const GuiThreadSignalHarness&) = delete;

    void setOnService(std::function<void()> callback)
    {
        std::lock_guard lock(_mutex);
        _onService = std::move(callback);
    }

    void drain(const std::chrono::milliseconds maxWait)
    {
        std::function<void()> onService;
        std::deque<Task> batch;
        {
            std::unique_lock lock(_mutex);
            onService = _onService;
            if (_tasks.empty() && maxWait.count() > 0 && !onService) {
                _changed.wait_for(lock, maxWait, [&] { return !_tasks.empty(); });
            }
            batch.swap(_tasks);
        }
        if (onService) {
            onService();
            std::unique_lock lock(_mutex);
            if (_tasks.empty() && maxWait.count() > 0) {
                _changed.wait_for(lock, maxWait, [&] { return !_tasks.empty(); });
            }
            batch.swap(_tasks);
        }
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

private:
    struct Task
    {
        std::function<void()> fn;
        std::shared_ptr<std::promise<void>> blockingResult;
    };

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
    std::function<void()> _onService;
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
        if (App::GetApplication().getDocument(_docName.c_str()) != nullptr) {
            App::GetApplication().closeDocument(_docName.c_str());
        }
        _doc = nullptr;
    }

    App::DocumentCommand makeCloseCommand(const App::Document& document) const
    {
        App::DocumentCommand command;
        command.kind = App::DocumentCommandKind::Close;
        command.document = document.executionHandle().identity();
        return command;
    }

    std::string _docName;
    App::Document* _doc {nullptr};
};

TEST_F(PropertyMutationCloseGuardTest, GuiThreadPythonBeforeChangeObserverCannotCloseDocument)
{
    auto* object = _doc->addObject<App::FeatureTest>("Target");
    ASSERT_NE(object, nullptr);
    object->Integer.setValue(10);
    object->Label.setValue("BeforeLabel");

    int beforeAdmissionCount = 0;
    auto admissionConnection = App::GetApplication().signalBeforeCloseDocumentAdmission.connect(
        [&](App::Document& closingDoc) {
            if (_docName == closingDoc.getName()) {
                ++beforeAdmissionCount;
            }
        });

    GuiThreadSignalHarness gui;
    ASSERT_TRUE(App::DocumentWouldBlock::isGuiThread());
    ASSERT_FALSE(App::MainThreadSignalConfig::insideBlockingInvoke());

    Base::PyGILStateLocker gil;
    const std::string script =
        "import FreeCAD\n"
        "doc_name = '" + _docName + "'\n"
        "doc = FreeCAD.getDocument(doc_name)\n"
        "obj = doc.getObject('Target')\n"
        "state = {\n"
        "    'before_props': [],\n"
        "    'after_props': [],\n"
        "    'close_errors': [],\n"
        "    'close_succeeded': False,\n"
        "}\n"
        "class ReentrantCloseObserver:\n"
        "    def slotBeforeChangeObject(self, o, prop):\n"
        "        if o.Document.Name == doc_name and prop in ('Integer', 'Label'):\n"
        "            state['before_props'].append(prop)\n"
        "            try:\n"
        "                FreeCAD.closeDocument(doc_name)\n"
        "                state['close_succeeded'] = True\n"
        "            except RuntimeError as exc:\n"
        "                state['close_errors'].append(str(exc))\n"
        "    def slotChangedObject(self, o, prop):\n"
        "        if o.Document.Name == doc_name and prop in ('Integer', 'Label'):\n"
        "            state['after_props'].append(prop)\n"
        "obs = ReentrantCloseObserver()\n"
        "FreeCAD.addDocumentObserver(obs)\n"
        "try:\n"
        "    obj.Integer = 42\n"
        "    obj.Label = 'AfterLabel'\n"
        "    still_open = FreeCAD.getDocument(doc_name) is not None\n"
        "    observed_int = obj.Integer if still_open else None\n"
        "    observed_label = obj.Label if still_open else None\n"
        "finally:\n"
        "    FreeCAD.removeDocumentObserver(obs)\n"
        "assert state['before_props'] == ['Integer', 'Label'], f'unexpected before_props: {state}'\n"
        "assert not state['close_succeeded'], f'reentrant closeDocument unexpectedly succeeded: {state}'\n"
        "assert len(state['close_errors']) == 2, f'expected two RuntimeErrors: {state}'\n"
        "assert state['after_props'] == ['Integer', 'Label'], f'unexpected after_props: {state}'\n"
        "assert still_open, 'document was destroyed during property setter'\n"
        "assert observed_int == 42, f'expected 42, got {observed_int}'\n"
        "assert observed_label == 'AfterLabel', f'expected AfterLabel, got {observed_label}'\n";

    EXPECT_NO_THROW(Base::Interpreter().runString(script.c_str()));
    EXPECT_EQ(beforeAdmissionCount, 0)
        << "refused reentrant closeDocument must not emit signalBeforeCloseDocumentAdmission";
    ASSERT_EQ(App::GetApplication().getDocument(_docName.c_str()), _doc);
    EXPECT_EQ(object->Integer.getValue(), 42);
    EXPECT_EQ(object->Label.getStrValue(), "AfterLabel");
    EXPECT_FALSE(_doc->propertyMutationFrameActive());
    EXPECT_FALSE(_doc->propertyMutationFrameActiveOnCurrentThread());

    // Explicit close after the setter finishes must succeed cleanly.
    const std::string closeScript =
        "import FreeCAD\n"
        "FreeCAD.closeDocument('" + _docName + "')\n"
        "assert '" + _docName + "' not in FreeCAD.listDocuments()\n";
    EXPECT_NO_THROW(Base::Interpreter().runString(closeScript.c_str()));
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), nullptr);

    admissionConnection.disconnect();
}

TEST_F(PropertyMutationCloseGuardTest, GuiThreadPythonChangedObjectObserverCannotCloseDocument)
{
    auto* object = _doc->addObject<App::FeatureTest>("TargetChanged");
    ASSERT_NE(object, nullptr);
    object->Float.setValue(1.5);
    object->Float.purgeTouched();

    int beforeAdmissionCount = 0;
    auto admissionConnection = App::GetApplication().signalBeforeCloseDocumentAdmission.connect(
        [&](App::Document& closingDoc) {
            if (_docName == closingDoc.getName()) {
                ++beforeAdmissionCount;
            }
        });

    GuiThreadSignalHarness gui;
    ASSERT_TRUE(App::DocumentWouldBlock::isGuiThread());

    Base::PyGILStateLocker gil;
    const std::string script =
        "import FreeCAD\n"
        "doc_name = '" + _docName + "'\n"
        "doc = FreeCAD.getDocument(doc_name)\n"
        "obj = doc.getObject('TargetChanged')\n"
        "state = {'changed_called': 0, 'close_raised': None, 'close_succeeded': False}\n"
        "class ChangedCloseObserver:\n"
        "    def slotChangedObject(self, o, prop):\n"
        "        if o.Document.Name == doc_name and prop == 'Float':\n"
        "            state['changed_called'] += 1\n"
        "            try:\n"
        "                FreeCAD.closeDocument(doc)\n"
        "                state['close_succeeded'] = True\n"
        "            except RuntimeError as exc:\n"
        "                state['close_raised'] = str(exc)\n"
        "obs = ChangedCloseObserver()\n"
        "FreeCAD.addDocumentObserver(obs)\n"
        "try:\n"
        "    obj.Float = 3.25\n"
        "finally:\n"
        "    FreeCAD.removeDocumentObserver(obs)\n"
        "assert state['changed_called'] == 1, f'expected changed_called==1, got {state}'\n"
        "assert not state['close_succeeded'], f'reentrant close unexpectedly succeeded: {state}'\n"
        "assert state['close_raised'] is not None, f'expected RuntimeError: {state}'\n";

    EXPECT_NO_THROW(Base::Interpreter().runString(script.c_str()));
    EXPECT_EQ(beforeAdmissionCount, 0);
    ASSERT_EQ(App::GetApplication().getDocument(_docName.c_str()), _doc);
    EXPECT_DOUBLE_EQ(object->Float.getValue(), 3.25);
    EXPECT_TRUE(object->Float.isTouched());

    const std::string closeScript =
        "import FreeCAD\n"
        "FreeCAD.closeDocument('" + _docName + "')\n"
        "assert '" + _docName + "' not in FreeCAD.listDocuments()\n";
    EXPECT_NO_THROW(Base::Interpreter().runString(closeScript.c_str()));
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), nullptr);

    admissionConnection.disconnect();
}

TEST_F(PropertyMutationCloseGuardTest, GuiThreadPythonObserversCannotCloseAsync)
{
    auto* object = _doc->addObject<App::FeatureTest>("TargetAsync");
    ASSERT_NE(object, nullptr);
    object->Label.setValue("Before");

    int beforeAdmissionCount = 0;
    auto admissionConnection = App::GetApplication().signalBeforeCloseDocumentAdmission.connect(
        [&](App::Document& closingDoc) {
            if (_docName == closingDoc.getName()) {
                ++beforeAdmissionCount;
            }
        });

    GuiThreadSignalHarness gui;
    ASSERT_TRUE(App::DocumentWouldBlock::isGuiThread());

    Base::PyGILStateLocker gil;
    const std::string script =
        "import FreeCAD\n"
        "doc_name = '" + _docName + "'\n"
        "doc = FreeCAD.getDocument(doc_name)\n"
        "obj = doc.getObject('TargetAsync')\n"
        "state = {'before_errors': [], 'after_errors': [], 'async_accepted': False}\n"
        "class ReentrantCloseAsyncObserver:\n"
        "    def slotBeforeChangeObject(self, o, prop):\n"
        "        if o.Document.Name == doc_name and prop == 'Label':\n"
        "            try:\n"
        "                doc.closeAsync()\n"
        "                state['async_accepted'] = True\n"
        "            except RuntimeError as exc:\n"
        "                state['before_errors'].append(str(exc))\n"
        "    def slotChangedObject(self, o, prop):\n"
        "        if o.Document.Name == doc_name and prop == 'Label':\n"
        "            try:\n"
        "                doc.closeAsync()\n"
        "                state['async_accepted'] = True\n"
        "            except RuntimeError as exc:\n"
        "                state['after_errors'].append(str(exc))\n"
        "obs = ReentrantCloseAsyncObserver()\n"
        "FreeCAD.addDocumentObserver(obs)\n"
        "try:\n"
        "    obj.Label = 'After'\n"
        "finally:\n"
        "    FreeCAD.removeDocumentObserver(obs)\n"
        "assert not state['async_accepted'], f'reentrant closeAsync unexpectedly admitted: {state}'\n"
        "assert len(state['before_errors']) == 1, f'expected before_errors: {state}'\n"
        "assert len(state['after_errors']) == 1, f'expected after_errors: {state}'\n";

    EXPECT_NO_THROW(Base::Interpreter().runString(script.c_str()));
    EXPECT_EQ(beforeAdmissionCount, 0)
        << "refused reentrant closeAsync must not emit signalBeforeCloseDocumentAdmission";
    ASSERT_EQ(App::GetApplication().getDocument(_docName.c_str()), _doc);
    EXPECT_EQ(object->Label.getStrValue(), "After");

    // Subsequent explicit closeAsync succeeds and completes cleanly once the GUI services tasks.
    auto handle = _doc->executionHandle();
    const auto submitOutcome = handle.trySubmit(makeCloseCommand(*_doc));
    ASSERT_TRUE(submitOutcome.accepted()) << submitOutcome.diagnostic;
    const App::DocumentCommandHandle commandHandle(submitOutcome.commandId, handle.identity());
    auto snapshot = commandHandle.status();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!snapshot.terminal() && std::chrono::steady_clock::now() < deadline) {
        gui.drain(std::chrono::milliseconds(5));
        snapshot = commandHandle.status();
    }
    EXPECT_EQ(snapshot.state, App::DocumentCommandState::Completed) << snapshot.diagnostic;
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), nullptr);

    admissionConnection.disconnect();
}

TEST_F(
    PropertyMutationCloseGuardTest,
    CppPropertyAndDocumentNotificationHooksRefuseCloseAndCloseAll
)
{
    auto* object = _doc->addObject<App::FeatureTest>("CppTarget");
    ASSERT_NE(object, nullptr);
    auto* dynamicProp = object->addDynamicProperty("App::PropertyInteger", "DynInt");
    ASSERT_NE(dynamicProp, nullptr);

    int checksRun = 0;
    const auto verifyRefused = [&](const char* phase) {
        ++checksRun;
        EXPECT_TRUE(_doc->propertyMutationFrameActive()) << phase;
        EXPECT_TRUE(_doc->propertyMutationFrameActiveOnCurrentThread()) << phase;
        EXPECT_FALSE(App::GetApplication().closeDocument(_docName.c_str())) << phase;
        const auto outcome = _doc->executionHandle().trySubmit(makeCloseCommand(*_doc));
        EXPECT_EQ(outcome.result, App::DocumentCommandSubmitResult::Busy) << phase;
        ASSERT_NE(_doc->executionLane(), nullptr) << phase;
        EXPECT_FALSE(_doc->executionLane()->permitsApplicationClose()) << phase;
    };

    bool closeAllTested = false;
    auto cBeforeObj = _doc->signalBeforeChangeObject.connect(
        [&](const App::DocumentObject& obj, const App::Property& prop) {
            if (&obj == object && &prop == &object->Integer) {
                verifyRefused("Document::signalBeforeChangeObject");
                if (!closeAllTested) {
                    closeAllTested = true;
                    EXPECT_FALSE(App::GetApplication().closeAllDocuments());
                    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), _doc);
                    ASSERT_NE(_doc->executionLane(), nullptr);
                    EXPECT_FALSE(_doc->executionLane()->shutdownRequested());
                }
            }
        });
    auto cChangedObj = _doc->signalChangedObject.connect(
        [&](const App::DocumentObject& obj, const App::Property& prop) {
            if (&obj == object && &prop == &object->Integer) {
                verifyRefused("Document::signalChangedObject");
            }
        });
    auto cObjBefore = object->signalBeforeChange.connect(
        [&](const App::DocumentObject& obj, const App::Property& prop) {
            if (&obj == object && &prop == &object->Float) {
                verifyRefused("DocumentObject::signalBeforeChange");
            }
        });
    auto cObjEarly = object->signalEarlyChanged.connect(
        [&](const App::DocumentObject& obj, const App::Property& prop) {
            if (&obj == object && &prop == &object->Integer) {
                verifyRefused("DocumentObject::signalEarlyChanged");
            }
        });
    auto cObjChanged = object->signalChanged.connect(
        [&](const App::DocumentObject& obj, const App::Property& prop) {
            if (&obj == object && &prop == &object->Float) {
                verifyRefused("DocumentObject::signalChanged");
            }
        });
    auto cPropChanged = object->Integer.signalChanged.connect([&](const App::Property& prop) {
        if (&prop == &object->Integer) {
            verifyRefused("Property::signalChanged");
        }
    });
    auto cDocBefore = _doc->signalBeforeChange.connect(
        [&](const App::Document& doc, const App::Property& prop) {
            if (&doc == _doc && &prop == &_doc->Comment) {
                verifyRefused("Document::signalBeforeChange");
            }
        });
    auto cDocChanged = _doc->signalChanged.connect(
        [&](const App::Document& doc, const App::Property& prop) {
            if (&doc == _doc && &prop == &_doc->Comment) {
                verifyRefused("Document::signalChanged");
            }
        });
    auto cPropEditor = _doc->signalChangePropertyEditor.connect(
        [&](const App::Document& doc, const App::Property& prop) {
            if (&doc == _doc && &prop == &object->Integer) {
                verifyRefused("Document::signalChangePropertyEditor");
            }
        });
    auto cRemoveDyn = App::GetApplication().signalRemoveDynamicProperty.connect(
        [&](const App::Property& prop) {
            if (&prop == dynamicProp) {
                verifyRefused("Application::signalRemoveDynamicProperty");
            }
        });

    object->Integer.setValue(77);
    object->Integer.touch();
    object->Float.setValue(6.5);
    _doc->Comment.setValue("UpdatedComment");
    object->Integer.setStatus(App::Property::ReadOnly, true);
    object->setPropertyStatus(App::Property::Hidden, true);
    EXPECT_TRUE(object->removeDynamicProperty("DynInt"));

    cBeforeObj.disconnect();
    cChangedObj.disconnect();
    cObjBefore.disconnect();
    cObjEarly.disconnect();
    cObjChanged.disconnect();
    cPropChanged.disconnect();
    cDocBefore.disconnect();
    cDocChanged.disconnect();
    cPropEditor.disconnect();
    cRemoveDyn.disconnect();

    EXPECT_TRUE(closeAllTested);
    EXPECT_GE(checksRun, 11);
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), _doc);
    EXPECT_EQ(object->Integer.getValue(), 77);
    EXPECT_DOUBLE_EQ(object->Float.getValue(), 6.5);
    EXPECT_EQ(_doc->Comment.getStrValue(), "UpdatedComment");
    EXPECT_EQ(object->getDynamicPropertyByName("DynInt"), nullptr);
    EXPECT_FALSE(_doc->propertyMutationFrameActive());
    EXPECT_FALSE(_doc->propertyMutationFrameActiveOnCurrentThread());

    EXPECT_TRUE(App::GetApplication().closeDocument(_docName.c_str()));
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), nullptr);
}

TEST_F(PropertyMutationCloseGuardTest, PythonFeatureHooksConversionAndPyObjectDestructorCannotClose)
{
    GuiThreadSignalHarness gui;
    ASSERT_TRUE(App::DocumentWouldBlock::isGuiThread());

    Base::PyGILStateLocker gil;
    const std::string script =
        "import FreeCAD\n"
        "doc_name = '" + _docName + "'\n"
        "doc = FreeCAD.getDocument(doc_name)\n"
        "obj = doc.addObject('App::FeaturePython', 'PyFeat')\n"
        "obj.addProperty('App::PropertyInteger', 'Count')\n"
        "obj.addProperty('App::PropertyStringList', 'Items')\n"
        "obj.addProperty('App::PropertyPythonObject', 'Payload')\n"
        "events = {'errors': [], 'succeeded': False}\n"
        "def attempt_close(tag):\n"
        "    try:\n"
        "        FreeCAD.closeDocument(doc_name)\n"
        "        events['succeeded'] = True\n"
        "    except RuntimeError as exc:\n"
        "        events['errors'].append((tag, str(exc)))\n"
        "class Proxy:\n"
        "    def onBeforeChange(self, fp, prop):\n"
        "        if prop in ('Count', 'Label'):\n"
        "            attempt_close('onBeforeChange:' + prop)\n"
        "    def onBeforeChangeLabel(self, fp, label):\n"
        "        attempt_close('onBeforeChangeLabel')\n"
        "        return label\n"
        "    def onChanged(self, fp, prop):\n"
        "        if prop in ('Count', 'Label'):\n"
        "            attempt_close('onChanged:' + prop)\n"
        "obj.Proxy = Proxy()\n"
        "class ClosingIter:\n"
        "    def __iter__(self):\n"
        "        attempt_close('__iter__')\n"
        "        yield 'item1'\n"
        "class ClosingOnDel:\n"
        "    def __del__(self):\n"
        "        attempt_close('__del__')\n"
        "obj.Payload = ClosingOnDel()\n"
        "obj.Payload = 999\n"
        "obj.Items = ClosingIter()\n"
        "obj.Count = 55\n"
        "obj.Label = 'SafePyLabel'\n"
        "assert not events['succeeded'], f'reentrant close unexpectedly succeeded: {events}'\n"
        "tags = [t for t, _ in events['errors']]\n"
        "assert '__del__' in tags, f'missing __del__ refusal: {tags}'\n"
        "assert '__iter__' in tags, f'missing __iter__ refusal: {tags}'\n"
        "assert 'onBeforeChange:Count' in tags, f'missing onBeforeChange refusal: {tags}'\n"
        "assert 'onChanged:Count' in tags, f'missing onChanged refusal: {tags}'\n"
        "assert 'onBeforeChangeLabel' in tags, f'missing onBeforeChangeLabel refusal: {tags}'\n"
        "assert FreeCAD.getDocument(doc_name) is not None\n"
        "assert obj.Count == 55\n"
        "assert obj.Items == ['item1']\n"
        "assert obj.Label == 'SafePyLabel'\n"
        "assert obj.Payload == 999\n";

    EXPECT_NO_THROW(Base::Interpreter().runString(script.c_str()));
    ASSERT_EQ(App::GetApplication().getDocument(_docName.c_str()), _doc);
    EXPECT_FALSE(_doc->propertyMutationFrameActive());

    const std::string closeScript =
        "import FreeCAD\n"
        "FreeCAD.closeDocument('" + _docName + "')\n"
        "assert '" + _docName + "' not in FreeCAD.listDocuments()\n";
    EXPECT_NO_THROW(Base::Interpreter().runString(closeScript.c_str()));
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), nullptr);
}

TEST_F(PropertyMutationCloseGuardTest, ObserverCanStillCloseUnrelatedSiblingDocument)
{
    const std::string siblingName = App::GetApplication().getUniqueDocumentName("SiblingDoc");
    auto* sibling = App::GetApplication().newDocument(siblingName.c_str(), "SiblingDoc");
    ASSERT_NE(sibling, nullptr);

    auto* object = _doc->addObject<App::FeatureTest>("Target");
    ASSERT_NE(object, nullptr);

    GuiThreadSignalHarness gui;
    ASSERT_TRUE(App::DocumentWouldBlock::isGuiThread());

    Base::PyGILStateLocker gil;
    const std::string script =
        "import FreeCAD\n"
        "doc_name = '" + _docName + "'\n"
        "sibling_name = '" + siblingName + "'\n"
        "doc = FreeCAD.getDocument(doc_name)\n"
        "obj = doc.getObject('Target')\n"
        "state = {'closed_sibling': False}\n"
        "class SiblingCloseObserver:\n"
        "    def slotBeforeChangeObject(self, o, prop):\n"
        "        if o.Document.Name == doc_name and prop == 'Integer' and not state['closed_sibling']:\n"
        "            FreeCAD.closeDocument(sibling_name)\n"
        "            state['closed_sibling'] = True\n"
        "obs = SiblingCloseObserver()\n"
        "FreeCAD.addDocumentObserver(obs)\n"
        "try:\n"
        "    obj.Integer = 123\n"
        "finally:\n"
        "    FreeCAD.removeDocumentObserver(obs)\n"
        "assert state['closed_sibling']\n"
        "assert sibling_name not in FreeCAD.listDocuments()\n"
        "assert doc_name in FreeCAD.listDocuments()\n"
        "assert obj.Integer == 123\n";

    EXPECT_NO_THROW(Base::Interpreter().runString(script.c_str()));
    const bool siblingClosed = App::GetApplication().getDocument(siblingName.c_str()) == nullptr;
    if (!siblingClosed) {
        App::GetApplication().closeDocument(siblingName.c_str());
    }
    EXPECT_TRUE(siblingClosed);
    ASSERT_EQ(App::GetApplication().getDocument(_docName.c_str()), _doc);
    EXPECT_EQ(object->Integer.getValue(), 123);

    const std::string closeScript =
        "import FreeCAD\n"
        "FreeCAD.closeDocument('" + _docName + "')\n"
        "assert '" + _docName + "' not in FreeCAD.listDocuments()\n";
    EXPECT_NO_THROW(Base::Interpreter().runString(closeScript.c_str()));
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), nullptr);
}

TEST_F(PropertyMutationCloseGuardTest, GuiCloseWaitsCooperativelyForForeignThreadMutationFrame)
{
    GuiThreadSignalHarness gui;
    ASSERT_TRUE(App::DocumentWouldBlock::isGuiThread());

    std::mutex mutex;
    std::condition_variable cv;
    bool guardEntered = false;
    bool releaseGuard = false;

    std::jthread worker([&] {
        App::Document::PropertyMutationFrameGuard guard(*_doc);
        {
            std::lock_guard lock(mutex);
            guardEntered = true;
        }
        cv.notify_all();
        std::unique_lock lock(mutex);
        cv.wait(lock, [&] { return releaseGuard; });
    });

    {
        std::unique_lock lock(mutex);
        cv.wait(lock, [&] { return guardEntered; });
    }

    EXPECT_TRUE(_doc->propertyMutationFrameActive());
    EXPECT_FALSE(_doc->propertyMutationFrameActiveOnCurrentThread());
    EXPECT_FALSE(App::GetApplication().closeDocument(_docName.c_str()));
    const auto busyOutcome = _doc->executionHandle().trySubmit(makeCloseCommand(*_doc));
    EXPECT_EQ(busyOutcome.result, App::DocumentCommandSubmitResult::Busy);

    // On the first serviceMarshalledTasks() call inside sCloseDocument's Busy
    // retry loop, release the foreign thread's guard so close proceeds cleanly.
    std::atomic<bool> released {false};
    gui.setOnService([&] {
        if (!released.exchange(true, std::memory_order_acq_rel)) {
            {
                std::lock_guard lock(mutex);
                releaseGuard = true;
            }
            cv.notify_all();
        }
    });

    {
        Base::PyGILStateLocker gil;
        const std::string closeScript =
            "import FreeCAD\n"
            "FreeCAD.closeDocument('" + _docName + "')\n"
            "assert '" + _docName + "' not in FreeCAD.listDocuments()\n";
        EXPECT_NO_THROW(Base::Interpreter().runString(closeScript.c_str()));
    }

    worker.join();
    EXPECT_TRUE(released.load(std::memory_order_acquire));
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), nullptr);
}

TEST_F(PropertyMutationCloseGuardTest, ExceptionDuringPropertyMutationReleasesGuard)
{
    auto* object = _doc->addObject<App::FeatureTest>("ThrowingTarget");
    ASSERT_NE(object, nullptr);

    {
        Base::PyGILStateLocker gil;
        const std::string badAssign =
            "import FreeCAD\n"
            "obj = FreeCAD.getDocument('" + _docName + "').getObject('ThrowingTarget')\n"
            "raised = False\n"
            "try:\n"
            "    obj.Integer = 'not-an-int'\n"
            "except TypeError:\n"
            "    raised = True\n"
            "assert raised\n";
        EXPECT_NO_THROW(Base::Interpreter().runString(badAssign.c_str()));
    }
    EXPECT_FALSE(_doc->propertyMutationFrameActive());
    EXPECT_FALSE(_doc->propertyMutationFrameActiveOnCurrentThread());

    auto throwingSlot = _doc->signalBeforeChangeObject.connect(
        [&](const App::DocumentObject& obj, const App::Property& prop) {
            if (&obj == object && &prop == &object->Integer) {
                EXPECT_TRUE(_doc->propertyMutationFrameActive());
                throw std::runtime_error("injected before-change failure");
            }
        });
    EXPECT_THROW(object->Integer.setValue(99), std::runtime_error);
    throwingSlot.disconnect();

    EXPECT_FALSE(_doc->propertyMutationFrameActive());
    EXPECT_FALSE(_doc->propertyMutationFrameActiveOnCurrentThread());
    EXPECT_TRUE(App::GetApplication().closeDocument(_docName.c_str()));
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), nullptr);
}

TEST_F(PropertyMutationCloseGuardTest, GuiThreadPythonDocumentPropertyObserversCannotCloseDocument)
{
    GuiThreadSignalHarness gui;
    ASSERT_TRUE(App::DocumentWouldBlock::isGuiThread());

    Base::PyGILStateLocker gil;
    const std::string script =
        "import FreeCAD\n"
        "doc_name = '" + _docName + "'\n"
        "doc = FreeCAD.getDocument(doc_name)\n"
        "state = {'before_errors': [], 'after_errors': [], 'close_succeeded': False}\n"
        "class DocPropCloseObserver:\n"
        "    def slotBeforeChangeDocument(self, d, prop):\n"
        "        if d.Name == doc_name and prop == 'Comment':\n"
        "            try:\n"
        "                FreeCAD.closeDocument(doc_name)\n"
        "                state['close_succeeded'] = True\n"
        "            except RuntimeError as exc:\n"
        "                state['before_errors'].append(str(exc))\n"
        "    def slotChangedDocument(self, d, prop):\n"
        "        if d.Name == doc_name and prop == 'Comment':\n"
        "            try:\n"
        "                FreeCAD.closeDocument(doc_name)\n"
        "                state['close_succeeded'] = True\n"
        "            except RuntimeError as exc:\n"
        "                state['after_errors'].append(str(exc))\n"
        "obs = DocPropCloseObserver()\n"
        "FreeCAD.addDocumentObserver(obs)\n"
        "try:\n"
        "    doc.Comment = 'GuardedComment'\n"
        "finally:\n"
        "    FreeCAD.removeDocumentObserver(obs)\n"
        "assert not state['close_succeeded'], f'unexpected close: {state}'\n"
        "assert len(state['before_errors']) == 1, f'expected before error: {state}'\n"
        "assert len(state['after_errors']) == 1, f'expected after error: {state}'\n"
        "assert doc.Comment == 'GuardedComment'\n";

    EXPECT_NO_THROW(Base::Interpreter().runString(script.c_str()));
    ASSERT_EQ(App::GetApplication().getDocument(_docName.c_str()), _doc);
    EXPECT_EQ(_doc->Comment.getStrValue(), "GuardedComment");

    const std::string closeScript =
        "import FreeCAD\n"
        "FreeCAD.closeDocument('" + _docName + "')\n"
        "assert '" + _docName + "' not in FreeCAD.listDocuments()\n";
    EXPECT_NO_THROW(Base::Interpreter().runString(closeScript.c_str()));
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), nullptr);
}

TEST_F(PropertyMutationCloseGuardTest, NestedPropertyMutationKeepsOuterGuardActive)
{
    auto* object = _doc->addObject<App::FeatureTest>("NestedTarget");
    ASSERT_NE(object, nullptr);

    GuiThreadSignalHarness gui;
    ASSERT_TRUE(App::DocumentWouldBlock::isGuiThread());

    Base::PyGILStateLocker gil;
    const std::string script =
        "import FreeCAD\n"
        "doc_name = '" + _docName + "'\n"
        "doc = FreeCAD.getDocument(doc_name)\n"
        "obj = doc.getObject('NestedTarget')\n"
        "state = {'nested_done': False, 'close_raised': None, 'close_succeeded': False}\n"
        "class NestedMutationObserver:\n"
        "    def slotBeforeChangeObject(self, o, prop):\n"
        "        if o.Document.Name == doc_name and prop == 'Integer':\n"
        "            o.Float = 9.25\n"
        "            state['nested_done'] = True\n"
        "            try:\n"
        "                FreeCAD.closeDocument(doc_name)\n"
        "                state['close_succeeded'] = True\n"
        "            except RuntimeError as exc:\n"
        "                state['close_raised'] = str(exc)\n"
        "obs = NestedMutationObserver()\n"
        "FreeCAD.addDocumentObserver(obs)\n"
        "try:\n"
        "    obj.Integer = 88\n"
        "finally:\n"
        "    FreeCAD.removeDocumentObserver(obs)\n"
        "assert state['nested_done']\n"
        "assert not state['close_succeeded'], f'outer guard lost after nested mutation: {state}'\n"
        "assert state['close_raised'] is not None\n"
        "assert obj.Integer == 88\n"
        "assert obj.Float == 9.25\n";

    EXPECT_NO_THROW(Base::Interpreter().runString(script.c_str()));
    ASSERT_EQ(App::GetApplication().getDocument(_docName.c_str()), _doc);
    EXPECT_EQ(object->Integer.getValue(), 88);
    EXPECT_DOUBLE_EQ(object->Float.getValue(), 9.25);
    EXPECT_FALSE(_doc->propertyMutationFrameActive());

    const std::string closeScript =
        "import FreeCAD\n"
        "FreeCAD.closeDocument('" + _docName + "')\n"
        "assert '" + _docName + "' not in FreeCAD.listDocuments()\n";
    EXPECT_NO_THROW(Base::Interpreter().runString(closeScript.c_str()));
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), nullptr);
}

// Restore() runs loads/__del__ after aboutToSetValue() returns and before
// hasSetValue(). That window has no frame of its own unless Restore holds one.
TEST_F(PropertyMutationCloseGuardTest, PropertyPythonObjectRestoreHookCannotCloseDocument)
{
    GuiThreadSignalHarness gui;
    ASSERT_TRUE(App::DocumentWouldBlock::isGuiThread());
    ASSERT_FALSE(App::MainThreadSignalConfig::insideBlockingInvoke());

    Base::PyGILStateLocker gil;
    const std::string setup = "import FreeCAD\n"
                              "doc_name = '"
        + _docName
        + "'\n"
          "doc = FreeCAD.getDocument(doc_name)\n"
          "obj = doc.addObject('App::FeaturePython', 'RestoreFeat')\n"
          "obj.addProperty('App::PropertyPythonObject', 'Payload')\n"
          "events = {'errors': [], 'succeeded': False}\n"
          "def attempt_close(tag):\n"
          "    try:\n"
          "        FreeCAD.closeDocument(doc_name)\n"
          "        events['succeeded'] = True\n"
          "    except RuntimeError as exc:\n"
          "        events['errors'].append((tag, str(exc)))\n"
          "class Hook:\n"
          "    def loads(self, state):\n"
          "        attempt_close('restore-loads')\n"
          "        self.loaded = True\n"
          "obj.Payload = Hook()\n";
    ASSERT_NO_THROW(Base::Interpreter().runString(setup.c_str()));

    auto* object = _doc->getObject("RestoreFeat");
    ASSERT_NE(object, nullptr);
    auto* prop = dynamic_cast<App::PropertyPythonObject*>(object->getDynamicPropertyByName("Payload"));
    ASSERT_NE(prop, nullptr);

    // XMLReader::parseFirst consumes the root start tag, so the Python element
    // has to be a child or Restore's readElement("Python") sees end-of-document.
    const std::string xml = "<?xml version='1.0' encoding='utf-8'?>\n"
                            "<Document>\n"
                            "<Python value=\"{}\" json=\"yes\"/>\n"
                            "</Document>\n";
    std::stringstream data(xml);
    Base::XMLReader reader("PropertyPythonObject.xml", data);
    try {
        prop->Restore(reader);
    }
    catch (const Base::Exception& exception) {
        ADD_FAILURE() << exception.what();
    }
    catch (const std::exception& exception) {
        ADD_FAILURE() << exception.what();
    }

    const std::string check = "import FreeCAD\n"
                              "doc_name = '"
        + _docName
        + "'\n"
          "obj = FreeCAD.getDocument(doc_name).getObject('RestoreFeat')\n"
          "assert not events['succeeded'], f'reentrant close during Restore succeeded: {events}'\n"
          "tags = [tag for tag, _ in events['errors']]\n"
          "assert 'restore-loads' in tags, f'missing Restore loads refusal: {events}'\n"
          "assert obj.Payload.loaded is True\n";
    EXPECT_NO_THROW(Base::Interpreter().runString(check.c_str()));
    ASSERT_EQ(App::GetApplication().getDocument(_docName.c_str()), _doc);
    EXPECT_FALSE(_doc->propertyMutationFrameActive());
    EXPECT_FALSE(_doc->propertyMutationFrameActiveOnCurrentThread());

    const std::string closeScript = "import FreeCAD\n"
                                    "FreeCAD.closeDocument('"
        + _docName
        + "')\n"
          "assert '"
        + _docName + "' not in FreeCAD.listDocuments()\n";
    EXPECT_NO_THROW(Base::Interpreter().runString(closeScript.c_str()));
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), nullptr);
}

TEST_F(PropertyMutationCloseGuardTest, GuardDocumentAccessorsResolveOwningContainer)
{
    auto* object = _doc->addObject<App::FeatureTest>("GuardAccessorTarget");
    ASSERT_NE(object, nullptr);
    App::PropertyContainer plainContainer;

    EXPECT_EQ(_doc->propertyMutationGuardDocument(), _doc);
    EXPECT_EQ(object->propertyMutationGuardDocument(), _doc);
    EXPECT_EQ(plainContainer.propertyMutationGuardDocument(), nullptr);
}

TEST_F(PropertyMutationCloseGuardTest, NullDocumentGuardIsInert)
{
    {
        App::Document::PropertyMutationFrameGuard nullGuard(nullptr);
        EXPECT_FALSE(_doc->propertyMutationFrameActive());
        EXPECT_FALSE(_doc->propertyMutationFrameActiveOnCurrentThread());
    }
    EXPECT_FALSE(_doc->propertyMutationFrameActive());
}

TEST_F(PropertyMutationCloseGuardTest, OutOfOrderGuardDestructionUnlinksGuards)
{
    std::optional<App::Document::PropertyMutationFrameGuard> outer;
    std::optional<App::Document::PropertyMutationFrameGuard> middle;
    std::optional<App::Document::PropertyMutationFrameGuard> inner;
    outer.emplace(*_doc);
    middle.emplace(*_doc);
    inner.emplace(*_doc);
    EXPECT_TRUE(_doc->propertyMutationFrameActive());
    EXPECT_TRUE(_doc->propertyMutationFrameActiveOnCurrentThread());

    // Removing a guard that is neither the head nor linked directly from it
    // walks the thread-local stack.
    middle.reset();
    EXPECT_TRUE(_doc->propertyMutationFrameActive());

    outer.reset();
    EXPECT_TRUE(_doc->propertyMutationFrameActive());
    EXPECT_TRUE(_doc->propertyMutationFrameActiveOnCurrentThread());

    inner.reset();
    EXPECT_FALSE(_doc->propertyMutationFrameActive());
    EXPECT_FALSE(_doc->propertyMutationFrameActiveOnCurrentThread());
}

TEST_F(PropertyMutationCloseGuardTest, GuardForSiblingDocumentIsNotCurrentThreadFrame)
{
    const std::string siblingName = App::GetApplication().getUniqueDocumentName("PropMutationSibling");
    App::Document* sibling = App::GetApplication().newDocument(
        siblingName.c_str(),
        "PropMutationCloseGuard"
    );
    ASSERT_NE(sibling, nullptr);
    {
        App::Document::PropertyMutationFrameGuard siblingGuard(*sibling);
        EXPECT_TRUE(sibling->propertyMutationFrameActiveOnCurrentThread());
        EXPECT_FALSE(_doc->propertyMutationFrameActiveOnCurrentThread());
        EXPECT_FALSE(_doc->propertyMutationFrameActive());
    }
    EXPECT_TRUE(App::GetApplication().closeDocument(siblingName.c_str()));
    EXPECT_EQ(App::GetApplication().getDocument(siblingName.c_str()), nullptr);
}

TEST_F(PropertyMutationCloseGuardTest, StandalonePropertyMutationUsesNoDocumentGuard)
{
    struct ExposedInteger: App::PropertyInteger
    {
        using App::PropertyInteger::aboutToSetValue;
        using App::PropertyInteger::hasSetValue;
    };

    ExposedInteger integer;
    App::PropertyString text;

    integer.touch();
    integer.aboutToSetValue();
    integer.hasSetValue();
    integer.setStatusValue(0);
    text.setValue("standalone");

    EXPECT_FALSE(_doc->propertyMutationFrameActive());
    EXPECT_STREQ(text.getValue(), "standalone");
}

TEST_F(PropertyMutationCloseGuardTest, StandalonePythonObjectMutationUsesNoDocumentGuard)
{
    Base::PyGILStateLocker gil;
    App::PropertyPythonObject payload;
    App::PropertyPythonObject source;

    payload.setValue(Py::Long(7));
    EXPECT_EQ(Py::Long(payload.getValue()).as_long(), 7);

    payload.fromString("8");
    EXPECT_EQ(Py::Long(payload.getValue()).as_long(), 8);

    PyObject* raw = PyLong_FromLong(9);
    ASSERT_NE(raw, nullptr);
    payload.setPyObject(raw);
    Py_DecRef(raw);
    EXPECT_EQ(Py::Long(payload.getValue()).as_long(), 9);

    source.setValue(Py::Long(11));
    payload.Paste(source);
    EXPECT_EQ(Py::Long(payload.getValue()).as_long(), 11);
    EXPECT_FALSE(_doc->propertyMutationFrameActive());
}

TEST_F(PropertyMutationCloseGuardTest, SetEditorModeRejectsMalformedArguments)
{
    auto* object = _doc->addObject<App::FeatureTest>("EditorTarget");
    ASSERT_NE(object, nullptr);

    Base::PyGILStateLocker gil;
    const std::string script = "import FreeCAD\n"
                               "obj = FreeCAD.getDocument('"
        + _docName
        + "').getObject('EditorTarget')\n"
          "def expect_type_error(fn):\n"
          "    try:\n"
          "        fn()\n"
          "    except TypeError:\n"
          "        return\n"
          "    raise AssertionError('expected TypeError')\n"
          "expect_type_error(lambda: obj.setEditorMode(1, 2))\n"
          "expect_type_error(lambda: obj.setEditorMode('Integer', object()))\n"
          "expect_type_error(lambda: obj.setEditorMode('Integer', 2 ** 40))\n";
    EXPECT_NO_THROW(Base::Interpreter().runString(script.c_str()));
    EXPECT_FALSE(_doc->propertyMutationFrameActive());
}

TEST_F(PropertyMutationCloseGuardTest, SetEditorModeSequenceAndTuplePaths)
{
    auto* object = _doc->addObject<App::FeatureTest>("EditorSequenceTarget");
    ASSERT_NE(object, nullptr);

    Base::PyGILStateLocker gil;
    const std::string script = "import FreeCAD\n"
                               "obj = FreeCAD.getDocument('"
        + _docName
        + "').getObject('EditorSequenceTarget')\n"
          "def expect_attribute_error(fn):\n"
          "    try:\n"
          "        fn()\n"
          "    except AttributeError:\n"
          "        return\n"
          "    raise AssertionError('expected AttributeError')\n"
          "expect_attribute_error(lambda: obj.setEditorMode('Missing', ['Hidden']))\n"
          "expect_attribute_error(lambda: obj.setEditorMode('Missing', ('Hidden',)))\n"
          "obj.setEditorMode('Integer', ('Hidden',))\n"
          "assert 'Hidden' in obj.getEditorMode('Integer')\n"
          "obj.setEditorMode('Integer', ['ReadOnly', 'Hidden', 'Unknown'])\n"
          "modes = obj.getEditorMode('Integer')\n"
          "assert 'ReadOnly' in modes and 'Hidden' in modes\n"
          "obj.setEditorMode('Integer', ['Unknown'])\n"
          "modes = obj.getEditorMode('Integer')\n"
          "assert 'ReadOnly' not in modes and 'Hidden' not in modes\n";
    EXPECT_NO_THROW(Base::Interpreter().runString(script.c_str()));
    EXPECT_FALSE(_doc->propertyMutationFrameActive());
}

TEST_F(PropertyMutationCloseGuardTest, PythonObjectPasteUsesOwningDocumentGuard)
{
    auto* object = _doc->addObject<App::FeatureTest>("PasteTarget");
    ASSERT_NE(object, nullptr);
    auto* source = dynamic_cast<App::PropertyPythonObject*>(
        object->addDynamicProperty("App::PropertyPythonObject", "PayloadSource")
    );
    auto* target = dynamic_cast<App::PropertyPythonObject*>(
        object->addDynamicProperty("App::PropertyPythonObject", "PayloadTarget")
    );
    ASSERT_NE(source, nullptr);
    ASSERT_NE(target, nullptr);

    Base::PyGILStateLocker gil;
    source->setValue(Py::Long(13));
    target->Paste(*source);
    EXPECT_EQ(Py::Long(target->getValue()).as_long(), 13);
    EXPECT_FALSE(_doc->propertyMutationFrameActive());
}

TEST_F(PropertyMutationCloseGuardTest, BlockingInvokeRefusesSynchronousClose)
{
    Base::PyGILStateLocker gil;
    App::MainThreadSignalConfig::BlockingInvokeScope blocking;
    const std::string script = "import FreeCAD\n"
                               "try:\n"
                               "    FreeCAD.closeDocument('"
        + _docName
        + "')\n"
          "except RuntimeError:\n"
          "    pass\n"
          "else:\n"
          "    raise AssertionError('close allowed inside a blocking invoke')\n";
    EXPECT_NO_THROW(Base::Interpreter().runString(script.c_str()));
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), _doc);
}

TEST_F(PropertyMutationCloseGuardTest, CloseAllDocumentsClosesDocsWithoutMutationFrames)
{
    EXPECT_TRUE(App::GetApplication().closeAllDocuments());
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), nullptr);
    _doc = nullptr;
}

TEST_F(PropertyMutationCloseGuardTest, ExecutionLaneCloseAdmissionRejectsActiveMutationFrame)
{
    auto* lane = _doc->executionLane();
    ASSERT_NE(lane, nullptr);
    {
        App::Document::PropertyMutationFrameGuard guard(*_doc);
        EXPECT_FALSE(lane->permitsApplicationClose());
        EXPECT_FALSE(lane->tryBeginApplicationClose());
    }

    EXPECT_TRUE(lane->permitsApplicationClose());
    ASSERT_TRUE(lane->tryBeginApplicationClose());
    lane->cancelApplicationClose();
    EXPECT_TRUE(lane->permitsApplicationClose());
}

TEST_F(PropertyMutationCloseGuardTest, ApplicationCloseRefusesActiveMutationFrame)
{
    App::Document::PropertyMutationFrameGuard guard(*_doc);
    EXPECT_FALSE(App::GetApplication().closeDocument(_docName.c_str()));
    EXPECT_FALSE(App::GetApplication().closeAllDocuments());
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), _doc);
}

TEST_F(PropertyMutationCloseGuardTest, CloseAllRefusesForeignFrameBeforeStoppingLanes)
{
    auto* lane = _doc->executionLane();
    ASSERT_NE(lane, nullptr);
    std::promise<void> entered;
    std::promise<void> release;
    auto released = release.get_future();
    std::jthread worker([&] {
        App::Document::PropertyMutationFrameGuard guard(*_doc);
        entered.set_value();
        released.wait();
    });
    entered.get_future().wait();

    EXPECT_FALSE(App::GetApplication().closeAllDocuments());
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), _doc);
    EXPECT_FALSE(lane->shutdownRequested());

    release.set_value();
    worker.join();
    EXPECT_TRUE(App::GetApplication().closeDocument(_docName.c_str()));
}

}  // namespace

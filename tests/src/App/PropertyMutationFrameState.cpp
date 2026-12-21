// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <src/App/InitApplication.h>

#include <App/Application.h>
#include <App/Document.h>
#include <App/DocumentCommand.h>
#include <App/DocumentExecutionLane.h>
#include <App/DocumentHandle.h>
#include <App/DocumentObject.h>
#include <App/FeatureTest.h>
#include <App/MainThreadSignal.h>
#include <App/MutationClassification.h>
#include <App/PropertyPythonObject.h>
#include <App/PropertyStandard.h>
#include <App/private/MainThreadSignalTestHooks.h>
#include <Base/Interpreter.h>
#include <Base/Reader.h>
#include <src/TimeScale.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <functional>
#include <future>
#include <optional>
#include <sstream>
#include <string>
#include <thread>

namespace
{

class PropertyMutationFrameStateTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
    }

    void SetUp() override
    {
        _docName = App::GetApplication().getUniqueDocumentName("PropertyMutationFrameState");
        _doc = App::GetApplication().newDocument(_docName.c_str(), "PropertyMutationFrameState");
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
        EXPECT_NO_THROW(Base::Interpreter().runString(script.c_str()));
    }

    std::string _docName;
    App::Document* _doc {nullptr};
};

TEST_F(PropertyMutationFrameStateTest, GuardLifetimeAndNesting)
{
    App::Document::PropertyMutationFrameGuard outer(*_doc);
    EXPECT_TRUE(_doc->propertyMutationFrameActive());
    EXPECT_TRUE(_doc->propertyMutationFrameActiveOnCurrentThread());

    {
        App::Document::PropertyMutationFrameGuard inner(*_doc);
        EXPECT_TRUE(_doc->propertyMutationFrameActive());
        EXPECT_TRUE(_doc->propertyMutationFrameActiveOnCurrentThread());
    }

    EXPECT_TRUE(_doc->propertyMutationFrameActive());
    EXPECT_TRUE(_doc->propertyMutationFrameActiveOnCurrentThread());
}

TEST_F(PropertyMutationFrameStateTest, NullGuardAndStandalonePropertyAreInert)
{
    App::Document::PropertyMutationFrameGuard nullGuard(nullptr);
    EXPECT_FALSE(_doc->propertyMutationFrameActive());
    EXPECT_FALSE(_doc->propertyMutationFrameActiveOnCurrentThread());

    App::PropertyContainer plainContainer;
    EXPECT_EQ(plainContainer.propertyMutationGuardDocument(), nullptr);

    App::PropertyInteger standalone;
    standalone.setValue(3);
    EXPECT_EQ(standalone.getValue(), 3);
    EXPECT_TRUE(standalone.isTouched());
    EXPECT_NO_THROW(standalone.touch());

    App::PropertyPythonObject standalonePython;
    Base::PyGILStateLocker gil;
    standalonePython.setValue(Py::Long(4));
    EXPECT_FALSE(_doc->propertyMutationFrameActive());
}

TEST_F(PropertyMutationFrameStateTest, StandalonePythonObjectHooksUseNoDocument)
{
    App::PropertyPythonObject property;
    App::PropertyPythonObject source;
    Base::PyGILStateLocker gil;

    property.setPyObject(Py::Long(5).ptr());
    property.fromString("5");

    std::istringstream stream("5");
    Base::Reader reader(stream, "StandalonePythonObject.json", 0);
    property.RestoreDocFile(reader);

    source.setValue(Py::Long(6));
    property.Paste(source);
    EXPECT_EQ(property.toString(), std::string("6"));
}

TEST_F(PropertyMutationFrameStateTest, DocumentObjectGuardAccessorReturnsOwner)
{
    auto* object = _doc->addObject<App::FeatureTest>("Target");
    ASSERT_NE(object, nullptr);
    EXPECT_EQ(object->propertyMutationGuardDocument(), _doc);
}

TEST_F(PropertyMutationFrameStateTest, OutOfOrderGuardDestructionUnlinks)
{
    std::optional<App::Document::PropertyMutationFrameGuard> first;
    std::optional<App::Document::PropertyMutationFrameGuard> second;
    first.emplace(*_doc);
    second.emplace(*_doc);
    EXPECT_TRUE(_doc->propertyMutationFrameActive());

    first.reset();
    EXPECT_TRUE(_doc->propertyMutationFrameActive());
    EXPECT_TRUE(_doc->propertyMutationFrameActiveOnCurrentThread());

    second.reset();
    EXPECT_FALSE(_doc->propertyMutationFrameActive());
    EXPECT_FALSE(_doc->propertyMutationFrameActiveOnCurrentThread());
}

TEST_F(PropertyMutationFrameStateTest, GuardOnOtherThreadPinsDocumentButNotCurrentThread)
{
    std::mutex mutex;
    std::condition_variable changed;
    bool entered = false;
    bool release = false;
    std::thread worker([&] {
        App::Document::PropertyMutationFrameGuard guard(*_doc);
        {
            std::lock_guard lock(mutex);
            entered = true;
        }
        changed.notify_all();
        std::unique_lock lock(mutex);
        changed.wait(lock, [&] { return release; });
    });

    {
        std::unique_lock lock(mutex);
        changed.wait(lock, [&] { return entered; });
    }
    EXPECT_TRUE(_doc->propertyMutationFrameActive());
    EXPECT_FALSE(_doc->propertyMutationFrameActiveOnCurrentThread());
    EXPECT_FALSE(App::GetApplication().closeDocument(_docName.c_str()));

    {
        std::lock_guard lock(mutex);
        release = true;
    }
    changed.notify_all();
    worker.join();
    EXPECT_FALSE(_doc->propertyMutationFrameActive());
    EXPECT_TRUE(App::GetApplication().closeDocument(_docName.c_str()));
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), nullptr);
    _doc = nullptr;
}

TEST_F(PropertyMutationFrameStateTest, LaneCloseAdmissionRejectsActiveFrame)
{
    auto* lane = _doc->executionLane();
    ASSERT_NE(lane, nullptr);
    {
        App::Document::PropertyMutationFrameGuard guard(*_doc);
        EXPECT_FALSE(lane->permitsApplicationClose());
        EXPECT_FALSE(lane->tryBeginApplicationClose());

        App::DocumentCommand command;
        command.kind = App::DocumentCommandKind::Close;
        command.document = _doc->executionHandle().identity();
        const auto outcome = lane->trySubmit(std::move(command));
        EXPECT_EQ(outcome.result, App::DocumentCommandSubmitResult::Busy);
        EXPECT_NE(outcome.diagnostic.find("property mutation"), std::string::npos);

        App::DocumentCommand edit;
        edit.kind = App::DocumentCommandKind::Edit;
        edit.document = _doc->executionHandle().identity();
        EXPECT_EQ(
            lane->trySubmit(std::move(edit)).result,
            App::DocumentCommandSubmitResult::Unsupported
        );
    }

    EXPECT_TRUE(lane->permitsApplicationClose());
    ASSERT_TRUE(lane->tryBeginApplicationClose());
    lane->cancelApplicationClose();
    EXPECT_TRUE(lane->permitsApplicationClose());
}

TEST_F(PropertyMutationFrameStateTest, ApplicationCloseRefusesActiveFrame)
{
    App::Document::PropertyMutationFrameGuard guard(*_doc);
    EXPECT_FALSE(App::GetApplication().closeDocument(_docName.c_str()));
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), _doc);
}

TEST_F(PropertyMutationFrameStateTest, CloseAllDocumentsRefusesActiveFrame)
{
    const std::string siblingName =
        App::GetApplication().getUniqueDocumentName("PropertyMutationFrameSibling");
    auto* sibling = App::GetApplication().newDocument(siblingName.c_str(), "Sibling");
    ASSERT_NE(sibling, nullptr);

    {
        App::Document::PropertyMutationFrameGuard guard(*_doc);
        App::GetApplication().closeAllDocuments();
        EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), _doc);
        EXPECT_EQ(App::GetApplication().getDocument(siblingName.c_str()), sibling);
        auto* lane = sibling->executionLane();
        ASSERT_NE(lane, nullptr);
        EXPECT_TRUE(lane->permitsApplicationClose());
    }

    App::GetApplication().closeAllDocuments();
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), nullptr);
    EXPECT_EQ(App::GetApplication().getDocument(siblingName.c_str()), nullptr);
    _doc = nullptr;
}

namespace
{
bool frameTestMainThread()
{
    return true;
}

void frameTestInvoke(std::function<void()>&& function, bool)
{
    function();
}

void frameTestService(std::chrono::milliseconds)
{}

class ScopedFrameTestHooks
{
public:
    ScopedFrameTestHooks()
        : _previous(App::Test::exchangeMainThreadSignalHooks(
              {&frameTestMainThread, &frameTestInvoke, &frameTestService}
          ))
    {}

    ~ScopedFrameTestHooks()
    {
        static_cast<void>(App::Test::exchangeMainThreadSignalHooks(_previous));
    }

    ScopedFrameTestHooks(const ScopedFrameTestHooks&) = delete;
    ScopedFrameTestHooks& operator=(const ScopedFrameTestHooks&) = delete;

private:
    App::Test::MainThreadSignalHooks _previous {};
};
}

TEST_F(PropertyMutationFrameStateTest, FrameStartedDuringCloseAdmissionIsRefused)
{
    ScopedFrameTestHooks hooks;
    std::optional<App::Document::PropertyMutationFrameGuard> guard;
    auto connection = App::GetApplication().signalBeforeCloseDocumentLifecycleAdmission.connect(
        [&](App::Document& document) {
            if (&document == _doc) {
                guard.emplace(*_doc);
            }
        }
    );

    EXPECT_FALSE(App::GetApplication().closeDocument(_docName.c_str()));
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), _doc);
    EXPECT_TRUE(_doc->propertyMutationFrameActive());

    connection.disconnect();
    guard.reset();
    EXPECT_FALSE(_doc->propertyMutationFrameActive());
    EXPECT_TRUE(App::GetApplication().closeDocument(_docName.c_str()));
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), nullptr);
    _doc = nullptr;
}

TEST_F(PropertyMutationFrameStateTest, AppendDynamicPropertySignalIsGuarded)
{
    auto* object = _doc->addObject<App::FeatureTest>("Target");
    ASSERT_NE(object, nullptr);

    bool sawSignal = false;
    bool frameActive = false;
    bool closeAccepted = true;
    auto connection = App::GetApplication().signalAppendDynamicProperty.connect(
        [&](const App::Property& property) {
            if (property.getName() != std::string("GuardedDynamic")) {
                return;
            }
            sawSignal = true;
            frameActive = _doc->propertyMutationFrameActive();
            closeAccepted = App::GetApplication().closeDocument(_docName.c_str());
        }
    );
    auto* property = object->addDynamicProperty("App::PropertyInteger", "GuardedDynamic");
    connection.disconnect();

    ASSERT_NE(property, nullptr);
    EXPECT_TRUE(sawSignal);
    EXPECT_TRUE(frameActive);
    EXPECT_FALSE(closeAccepted);
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), _doc);
}

TEST_F(PropertyMutationFrameStateTest, RenameDynamicPropertySignalIsGuarded)
{
    auto* object = _doc->addObject<App::FeatureTest>("Target");
    ASSERT_NE(object, nullptr);
    auto* property = object->addDynamicProperty("App::PropertyInteger", "OldDynamicName");
    ASSERT_NE(property, nullptr);

    bool sawSignal = false;
    bool frameActive = false;
    bool closeAccepted = true;
    auto connection = App::GetApplication().signalRenameDynamicProperty.connect(
        [&](const App::Property& renamed, const char*) {
            if (&renamed != property) {
                return;
            }
            sawSignal = true;
            frameActive = _doc->propertyMutationFrameActive();
            closeAccepted = App::GetApplication().closeDocument(_docName.c_str());
        }
    );
    EXPECT_TRUE(object->renameDynamicProperty(property, "NewDynamicName"));
    connection.disconnect();

    EXPECT_TRUE(sawSignal);
    EXPECT_TRUE(frameActive);
    EXPECT_FALSE(closeAccepted);
    EXPECT_STREQ(object->getPropertyName(property), "NewDynamicName");
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), _doc);
}

TEST_F(PropertyMutationFrameStateTest, PropertyTouchSignalIsGuarded)
{
    auto* object = _doc->addObject<App::FeatureTest>("Target");
    ASSERT_NE(object, nullptr);

    bool sawSignal = false;
    bool frameActive = false;
    bool closeAccepted = true;
    auto connection = object->signalChanged.connect(
        [&](const App::DocumentObject&, const App::Property& property) {
            if (&property != &object->Integer) {
                return;
            }
            sawSignal = true;
            frameActive = _doc->propertyMutationFrameActive();
            closeAccepted = App::GetApplication().closeDocument(_docName.c_str());
        }
    );
    object->Integer.touch();
    connection.disconnect();

    EXPECT_TRUE(sawSignal);
    EXPECT_TRUE(frameActive);
    EXPECT_FALSE(closeAccepted);
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), _doc);
}

TEST_F(PropertyMutationFrameStateTest, BulkPropertyStatusSignalIsGuarded)
{
    auto* object = _doc->addObject<App::FeatureTest>("Target");
    ASSERT_NE(object, nullptr);

    bool sawSignal = false;
    bool frameActive = false;
    bool closeAccepted = true;
    auto connection = App::GetApplication().signalChangePropertyEditor.connect(
        [&](const App::Document&, const App::Property& property) {
            if (&property != &object->Integer) {
                return;
            }
            sawSignal = true;
            frameActive = _doc->propertyMutationFrameActive();
            closeAccepted = App::GetApplication().closeDocument(_docName.c_str());
        }
    );
    object->setPropertyStatus(App::Property::Hidden, true);
    connection.disconnect();

    EXPECT_TRUE(sawSignal);
    EXPECT_TRUE(frameActive);
    EXPECT_FALSE(closeAccepted);
    EXPECT_TRUE(object->Integer.testStatus(App::Property::Hidden));
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), _doc);
}

TEST_F(PropertyMutationFrameStateTest, PythonObjectRestoreHookIsGuarded)
{
    auto* object = _doc->addObject<App::FeatureTest>("Target");
    ASSERT_NE(object, nullptr);
    auto* property = dynamic_cast<App::PropertyPythonObject*>(
        object->addDynamicProperty("App::PropertyPythonObject", "Payload")
    );
    ASSERT_NE(property, nullptr);

    runPython("import FreeCAD\n"
              "doc_name = '" + _docName + "'\n"
              "doc = FreeCAD.getDocument(doc_name)\n"
              "obj = doc.getObject('Target')\n"
              "state = {'succeeded': False, 'errors': []}\n"
              "class Hook:\n"
              "    def loads(self, text):\n"
              "        try:\n"
              "            FreeCAD.closeDocument(doc_name)\n"
              "            state['succeeded'] = True\n"
              "        except RuntimeError as exc:\n"
              "            state['errors'].append(str(exc))\n"
              "        self.loaded = True\n"
              "obj.Payload = Hook()\n");

    const std::string xml = "<?xml version='1.0' encoding='utf-8'?>\n"
                            "<Document>\n"
                            "<Python value=\"{}\" json=\"yes\"/>\n"
                            "</Document>\n";
    std::stringstream data(xml);
    Base::XMLReader reader("PropertyPythonObject.xml", data);
    EXPECT_NO_THROW(property->Restore(reader));

    runPython("import FreeCAD\n"
              "doc_name = '" + _docName + "'\n"
              "state = __import__('__main__').state\n"
              "assert state['succeeded'] is False, state\n"
              "assert len(state['errors']) == 1, state\n"
              "assert FreeCAD.getDocument(doc_name).getObject('Target').Payload.loaded is True\n");
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), _doc);
}

TEST_F(PropertyMutationFrameStateTest, PythonObjectFromStringHookIsGuarded)
{
    auto* object = _doc->addObject<App::FeatureTest>("Target");
    ASSERT_NE(object, nullptr);
    auto* property = dynamic_cast<App::PropertyPythonObject*>(
        object->addDynamicProperty("App::PropertyPythonObject", "Payload")
    );
    ASSERT_NE(property, nullptr);

    runPython("import FreeCAD\n"
              "doc_name = '" + _docName + "'\n"
              "obj = FreeCAD.getDocument(doc_name).getObject('Target')\n"
              "state = {'succeeded': False, 'errors': []}\n"
              "class Hook:\n"
              "    def loads(self, text):\n"
              "        try:\n"
              "            FreeCAD.closeDocument(doc_name)\n"
              "            state['succeeded'] = True\n"
              "        except RuntimeError as exc:\n"
              "            state['errors'].append(str(exc))\n"
              "        self.loaded = True\n"
              "obj.Payload = Hook()\n");

    EXPECT_NO_THROW(property->fromString("{}"));

    runPython("import FreeCAD\n"
              "doc_name = '" + _docName + "'\n"
              "state = __import__('__main__').state\n"
              "assert state['succeeded'] is False, state\n"
              "assert len(state['errors']) == 1, state\n"
              "assert FreeCAD.getDocument(doc_name).getObject('Target').Payload.loaded is True\n");
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), _doc);
}

TEST_F(PropertyMutationFrameStateTest, PythonObjectPasteHookIsGuarded)
{
    auto* object = _doc->addObject<App::FeatureTest>("Target");
    ASSERT_NE(object, nullptr);
    auto* target = dynamic_cast<App::PropertyPythonObject*>(
        object->addDynamicProperty("App::PropertyPythonObject", "TargetPayload")
    );
    auto* source = dynamic_cast<App::PropertyPythonObject*>(
        object->addDynamicProperty("App::PropertyPythonObject", "SourcePayload")
    );
    ASSERT_NE(target, nullptr);
    ASSERT_NE(source, nullptr);

    runPython("import FreeCAD\n"
              "doc_name = '" + _docName + "'\n"
              "obj = FreeCAD.getDocument(doc_name).getObject('Target')\n"
              "state = {'succeeded': False, 'errors': []}\n"
              "class ClosingOnDel:\n"
              "    def __del__(self):\n"
              "        try:\n"
              "            FreeCAD.closeDocument(doc_name)\n"
              "            state['succeeded'] = True\n"
              "        except RuntimeError as exc:\n"
              "            state['errors'].append(str(exc))\n"
              "class Replacement:\n"
              "    pass\n"
              "obj.TargetPayload = ClosingOnDel()\n"
              "obj.SourcePayload = Replacement()\n");

    target->Paste(*source);

    runPython("import FreeCAD\n"
              "doc_name = '" + _docName + "'\n"
              "state = __import__('__main__').state\n"
              "assert state['succeeded'] is False, state\n"
              "assert len(state['errors']) == 1, state\n"
              "assert FreeCAD.getDocument(doc_name) is not None\n");
    EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), _doc);
}

namespace
{

std::mutex siblingWaitMutex;
std::condition_variable siblingWaitCv;
std::atomic<std::thread::id> siblingExpectedThread {};
std::atomic<bool> siblingWaitObserved {false};

void recordSiblingAdmissionWait()
{
    if (std::this_thread::get_id() != siblingExpectedThread.load(std::memory_order_acquire)) {
        return;
    }
    {
        std::lock_guard lock(siblingWaitMutex);
        siblingWaitObserved.store(true, std::memory_order_release);
    }
    siblingWaitCv.notify_all();
}

class SiblingAdmissionWaitProbe final
{
public:
    explicit SiblingAdmissionWaitProbe(std::thread::id expectedThread)
    {
        siblingWaitObserved.store(false, std::memory_order_release);
        siblingExpectedThread.store(expectedThread, std::memory_order_release);
        App::Internal::setAdmissionBlockedHookForTesting(&recordSiblingAdmissionWait);
    }

    ~SiblingAdmissionWaitProbe()
    {
        App::Internal::setAdmissionBlockedHookForTesting(nullptr);
        siblingExpectedThread.store(std::thread::id {}, std::memory_order_release);
    }

    SiblingAdmissionWaitProbe(const SiblingAdmissionWaitProbe&) = delete;
    SiblingAdmissionWaitProbe& operator=(const SiblingAdmissionWaitProbe&) = delete;

    [[nodiscard]] bool wait() const
    {
        std::unique_lock lock(siblingWaitMutex);
        return siblingWaitCv.wait_for(
            lock,
            tests::scaledTimeout(std::chrono::seconds(5)),
            [] { return siblingWaitObserved.load(std::memory_order_acquire); });
    }
};

class PausingLabelFeature final: public App::FeatureTest
{
public:
    std::function<void(std::string&)> onLabelHook;

    void onBeforeChangeLabel(std::string& newLabel) override
    {
        if (onLabelHook) {
            onLabelHook(newLabel);
        }
    }
};

}  // namespace

TEST_F(PropertyMutationFrameStateTest, BulkPropertyStatusHoldsSetterSpanAcrossObserver)
{
    auto* object = _doc->addObject<App::FeatureTest>("Target");
    ASSERT_NE(object, nullptr);

    std::promise<void> entered;
    auto enteredFuture = entered.get_future();
    std::promise<void> release;
    auto releaseFuture = release.get_future();
    bool pausedOnce = false;
    auto connection = App::GetApplication().signalChangePropertyEditor.connect(
        [&](const App::Document& doc, const App::Property&) {
            if (&doc != _doc || pausedOnce) {
                return;
            }
            pausedOnce = true;
            entered.set_value();
            releaseFuture.wait();
        });

    std::thread statusSetter([&] { object->setPropertyStatus(App::Property::Hidden, true); });
    const bool paused =
        enteredFuture.wait_for(tests::scaledTimeout(std::chrono::seconds(5)))
        == std::future_status::ready;

    std::promise<std::thread::id> idPromise;
    auto idFuture = idPromise.get_future();
    std::promise<void> startTarget;
    auto startTargetFuture = startTarget.get_future();
    std::atomic<bool> targetEntered {false};
    bool observedHiddenDuringTarget = false;
    std::thread targetThread([&] {
        idPromise.set_value(std::this_thread::get_id());
        startTargetFuture.wait();
        App::beginAtomicPresentationMutationTarget(*_doc);
        targetEntered.store(true, std::memory_order_release);
        observedHiddenDuringTarget = object->Integer.testStatus(App::Property::Hidden)
            && object->Float.testStatus(App::Property::Hidden);
        App::endAtomicPresentationMutationTarget(*_doc);
    });

    SiblingAdmissionWaitProbe blocked(idFuture.get());
    startTarget.set_value();
    const bool waited = paused && blocked.wait();
    const bool enteredWhilePaused = targetEntered.load(std::memory_order_acquire);

    release.set_value();
    statusSetter.join();
    targetThread.join();
    connection.disconnect();

    ASSERT_TRUE(paused);
    EXPECT_TRUE(waited);
    EXPECT_FALSE(enteredWhilePaused);
    EXPECT_TRUE(targetEntered.load(std::memory_order_acquire));
    EXPECT_TRUE(observedHiddenDuringTarget);

    // Foreign mutation target rejects bulk status updates before mutating.
    App::beginAtomicPresentationMutationTarget(*_doc);
    bool rejectedInForeignTarget = false;
    std::thread foreignStatus([&] {
        try {
            object->setPropertyStatus(App::Property::Hidden, false);
        }
        catch (const Base::RuntimeError&) {
            rejectedInForeignTarget = true;
        }
    });
    foreignStatus.join();
    App::endAtomicPresentationMutationTarget(*_doc);
    EXPECT_TRUE(rejectedInForeignTarget);
    EXPECT_TRUE(object->Integer.testStatus(App::Property::Hidden));
}

TEST_F(PropertyMutationFrameStateTest, DynamicPropertyRemoveAddRenameHoldSetterSpanAcrossObservers)
{
    auto* object = _doc->addObject<App::FeatureTest>("Target");
    ASSERT_NE(object, nullptr);

    const auto reportWorkerException = [](const char* stage, const std::exception_ptr& error) {
        if (!error) {
            return;
        }
        try {
            std::rethrow_exception(error);
        }
        catch (const Base::Exception& exc) {
            ADD_FAILURE() << stage << ": " << exc.what();
        }
        catch (const std::exception& exc) {
            ADD_FAILURE() << stage << ": " << exc.what();
        }
        catch (...) {
            ADD_FAILURE() << stage << ": unknown exception";
        }
    };

    // 1. addDynamicProperty paused in signalAppendDynamicProperty
    {
        std::promise<void> entered;
        auto enteredFuture = entered.get_future();
        std::promise<void> release;
        auto releaseFuture = release.get_future();
        auto connection = App::GetApplication().signalAppendDynamicProperty.connect(
            [&](const App::Property& prop) {
                if (std::string(prop.getName()) != "DynamicSpanProp") {
                    return;
                }
                entered.set_value();
                releaseFuture.wait();
            });

        App::Property* added = nullptr;
        std::exception_ptr addError;
        std::thread adder([&] {
            try {
                added = object->addDynamicProperty("App::PropertyInteger", "DynamicSpanProp");
            }
            catch (...) {
                addError = std::current_exception();
            }
        });
        const bool paused =
            enteredFuture.wait_for(tests::scaledTimeout(std::chrono::seconds(5)))
            == std::future_status::ready;

        std::promise<std::thread::id> idPromise;
        auto idFuture = idPromise.get_future();
        std::promise<void> startTarget;
        auto startTargetFuture = startTarget.get_future();
        std::atomic<bool> targetEntered {false};
        std::exception_ptr targetError;
        std::thread targetThread([&] {
            try {
                idPromise.set_value(std::this_thread::get_id());
                startTargetFuture.wait();
                App::beginAtomicPresentationMutationTarget(*_doc);
                targetEntered.store(true, std::memory_order_release);
                App::endAtomicPresentationMutationTarget(*_doc);
            }
            catch (...) {
                targetError = std::current_exception();
            }
        });

        SiblingAdmissionWaitProbe blocked(idFuture.get());
        startTarget.set_value();
        const bool waited = paused && blocked.wait();
        const bool enteredWhilePaused = targetEntered.load(std::memory_order_acquire);

        release.set_value();
        adder.join();
        targetThread.join();
        connection.disconnect();
        reportWorkerException("add worker", addError);
        reportWorkerException("add target worker", targetError);

        ASSERT_TRUE(paused);
        ASSERT_NE(added, nullptr);
        EXPECT_TRUE(waited);
        EXPECT_FALSE(enteredWhilePaused);
        EXPECT_TRUE(targetEntered.load(std::memory_order_acquire));
    }

    // 2. renameDynamicProperty paused in signalRenameDynamicProperty
    {
        auto* prop = object->getDynamicPropertyByName("DynamicSpanProp");
        ASSERT_NE(prop, nullptr);
        std::promise<void> entered;
        auto enteredFuture = entered.get_future();
        std::promise<void> release;
        auto releaseFuture = release.get_future();
        auto connection = App::GetApplication().signalRenameDynamicProperty.connect(
            [&](const App::Property& renamed, const char*) {
                if (&renamed != prop) {
                    return;
                }
                entered.set_value();
                releaseFuture.wait();
            });

        bool renamedOk = false;
        std::exception_ptr renameError;
        std::thread renamer([&] {
            try {
                renamedOk = object->renameDynamicProperty(prop, "RenamedSpanProp");
            }
            catch (...) {
                renameError = std::current_exception();
            }
        });
        const bool paused =
            enteredFuture.wait_for(tests::scaledTimeout(std::chrono::seconds(5)))
            == std::future_status::ready;

        std::promise<std::thread::id> idPromise;
        auto idFuture = idPromise.get_future();
        std::promise<void> startTarget;
        auto startTargetFuture = startTarget.get_future();
        std::atomic<bool> targetEntered {false};
        std::exception_ptr targetError;
        std::thread targetThread([&] {
            try {
                idPromise.set_value(std::this_thread::get_id());
                startTargetFuture.wait();
                App::beginAtomicPresentationMutationTarget(*_doc);
                targetEntered.store(true, std::memory_order_release);
                App::endAtomicPresentationMutationTarget(*_doc);
            }
            catch (...) {
                targetError = std::current_exception();
            }
        });

        SiblingAdmissionWaitProbe blocked(idFuture.get());
        startTarget.set_value();
        const bool waited = paused && blocked.wait();
        const bool enteredWhilePaused = targetEntered.load(std::memory_order_acquire);

        release.set_value();
        renamer.join();
        targetThread.join();
        connection.disconnect();
        reportWorkerException("rename worker", renameError);
        reportWorkerException("rename target worker", targetError);

        ASSERT_TRUE(paused);
        EXPECT_TRUE(renamedOk);
        EXPECT_TRUE(waited);
        EXPECT_FALSE(enteredWhilePaused);
        EXPECT_TRUE(targetEntered.load(std::memory_order_acquire));
    }

    // 3. removeDynamicProperty paused in signalRemoveDynamicProperty BEFORE index.erase()
    {
        auto* prop = object->getDynamicPropertyByName("RenamedSpanProp");
        ASSERT_NE(prop, nullptr);
        std::promise<void> entered;
        auto enteredFuture = entered.get_future();
        std::promise<void> release;
        auto releaseFuture = release.get_future();
        auto connection = App::GetApplication().signalRemoveDynamicProperty.connect(
            [&](const App::Property& removing) {
                if (&removing != prop) {
                    return;
                }
                entered.set_value();
                releaseFuture.wait();
            });

        bool removedOk = false;
        std::exception_ptr removeError;
        std::thread remover([&] {
            try {
                removedOk = object->removeDynamicProperty("RenamedSpanProp");
            }
            catch (...) {
                removeError = std::current_exception();
            }
        });
        const bool paused =
            enteredFuture.wait_for(tests::scaledTimeout(std::chrono::seconds(5)))
            == std::future_status::ready;

        std::promise<std::thread::id> idPromise;
        auto idFuture = idPromise.get_future();
        std::promise<void> startTarget;
        auto startTargetFuture = startTarget.get_future();
        std::atomic<bool> targetEntered {false};
        const App::Property* observedDuringTarget = prop;
        std::exception_ptr targetError;
        std::thread targetThread([&] {
            bool targetStarted = false;
            try {
                idPromise.set_value(std::this_thread::get_id());
                startTargetFuture.wait();
                App::beginAtomicPresentationMutationTarget(*_doc);
                targetStarted = true;
                targetEntered.store(true, std::memory_order_release);
                observedDuringTarget = object->getPropertyByName("RenamedSpanProp");
                App::endAtomicPresentationMutationTarget(*_doc);
                targetStarted = false;
            }
            catch (...) {
                if (targetStarted) {
                    App::endAtomicPresentationMutationTarget(*_doc);
                }
                targetError = std::current_exception();
            }
        });

        SiblingAdmissionWaitProbe blocked(idFuture.get());
        startTarget.set_value();
        const bool waited = paused && blocked.wait();
        const bool enteredWhilePaused = targetEntered.load(std::memory_order_acquire);

        release.set_value();
        remover.join();
        targetThread.join();
        connection.disconnect();
        reportWorkerException("remove worker", removeError);
        reportWorkerException("remove target worker", targetError);

        ASSERT_TRUE(paused);
        EXPECT_TRUE(removedOk);
        EXPECT_TRUE(waited);
        EXPECT_FALSE(enteredWhilePaused);
        EXPECT_TRUE(targetEntered.load(std::memory_order_acquire));
        EXPECT_EQ(observedDuringTarget, nullptr);
    }

    // 4. changeDynamicProperty succeeds normally and all dynamic schema mutators reject
    //    under a foreign mutation target.
    auto* metadataProp = object->addDynamicProperty("App::PropertyInteger", "MetadataProp");
    ASSERT_NE(metadataProp, nullptr);
    EXPECT_TRUE(object->changeDynamicProperty(metadataProp, "UpdatedGroup", "UpdatedDoc"));
    EXPECT_STREQ(object->getPropertyGroup(metadataProp), "UpdatedGroup");
    EXPECT_STREQ(object->getPropertyDocumentation(metadataProp), "UpdatedDoc");

    App::beginAtomicPresentationMutationTarget(*_doc);
    bool addRejected = false;
    bool changeRejected = false;
    bool renameRejected = false;
    bool removeRejected = false;
    std::thread foreignSchema([&] {
        try {
            object->addDynamicProperty("App::PropertyInteger", "ForeignProp");
        }
        catch (const Base::RuntimeError&) {
            addRejected = true;
        }
        try {
            object->changeDynamicProperty(metadataProp, "ForeignGroup", "ForeignDoc");
        }
        catch (const Base::RuntimeError&) {
            changeRejected = true;
        }
        try {
            object->renameDynamicProperty(metadataProp, "ForeignRenamed");
        }
        catch (const Base::RuntimeError&) {
            renameRejected = true;
        }
        try {
            object->removeDynamicProperty("MetadataProp");
        }
        catch (const Base::RuntimeError&) {
            removeRejected = true;
        }
    });
    foreignSchema.join();
    App::endAtomicPresentationMutationTarget(*_doc);
    EXPECT_TRUE(addRejected);
    EXPECT_TRUE(changeRejected);
    EXPECT_TRUE(renameRejected);
    EXPECT_TRUE(removeRejected);
    EXPECT_EQ(object->getPropertyByName("ForeignProp"), nullptr);
    EXPECT_STREQ(object->getPropertyGroup(metadataProp), "UpdatedGroup");
    EXPECT_NE(object->getDynamicPropertyByName("MetadataProp"), nullptr);
}

TEST_F(PropertyMutationFrameStateTest, PythonSetCustomAttributesConversionHookHoldsSetterSpan)
{
    auto* object = _doc->addObject<App::FeatureTest>("Target");
    ASSERT_NE(object, nullptr);
    object->IntegerList.setValues({10});

    runPython(
        "import FreeCAD, threading\n"
        "_fc784_conv_entered = threading.Event()\n"
        "_fc784_conv_release = threading.Event()\n"
        "class _Fc784DelayedIter:\n"
        "    def __iter__(self):\n"
        "        _fc784_conv_entered.set()\n"
        "        _fc784_conv_release.wait(5.0)\n"
        "        yield 77\n");

    std::string pySetterError;
    std::thread pySetter([&] {
        Base::PyGILStateLocker gil;
        try {
            Base::Interpreter().runString(
                ("import FreeCAD\n"
                 "FreeCAD.getDocument('"
                 + _docName
                 + "').getObject('Target').IntegerList = _Fc784DelayedIter()\n")
                    .c_str());
        }
        catch (const Base::Exception& exc) {
            pySetterError = exc.what();
        }
    });

    bool entered = false;
    {
        Base::PyGILStateLocker gil;
        Base::Interpreter().runString("_fc784_conv_ok = _fc784_conv_entered.wait(5.0)\n");
        PyObject* mainMod = PyImport_AddModule("__main__");
        PyObject* flag = PyObject_GetAttrString(mainMod, "_fc784_conv_ok");
        entered = flag && PyObject_IsTrue(flag);
        Py_XDECREF(flag);
    }

    std::promise<std::thread::id> idPromise;
    auto idFuture = idPromise.get_future();
    std::promise<void> startTarget;
    auto startTargetFuture = startTarget.get_future();
    std::atomic<bool> targetEntered {false};
    std::vector<long> observedDuringTarget;
    std::thread targetThread([&] {
        idPromise.set_value(std::this_thread::get_id());
        startTargetFuture.wait();
        App::beginAtomicPresentationMutationTarget(*_doc);
        targetEntered.store(true, std::memory_order_release);
        observedDuringTarget = object->IntegerList.getValues();
        App::endAtomicPresentationMutationTarget(*_doc);
    });

    SiblingAdmissionWaitProbe blocked(idFuture.get());
    startTarget.set_value();
    const bool waited = entered && blocked.wait();
    const bool enteredWhilePaused = targetEntered.load(std::memory_order_acquire);

    {
        Base::PyGILStateLocker gil;
        Base::Interpreter().runString("_fc784_conv_release.set()\n");
    }
    pySetter.join();
    targetThread.join();

    ASSERT_TRUE(entered);
    EXPECT_TRUE(pySetterError.empty()) << pySetterError;
    EXPECT_TRUE(waited);
    EXPECT_FALSE(enteredWhilePaused);
    EXPECT_TRUE(targetEntered.load(std::memory_order_acquire));
    EXPECT_EQ(observedDuringTarget, (std::vector<long> {77}));
    EXPECT_EQ(object->IntegerList.getValues(), (std::vector<long> {77}));

    // Foreign mutation target rejects Python attribute writes before __iter__ runs.
    runPython("_fc784_foreign_conv_ran = False\n"
              "class _Fc784ForeignIter:\n"
              "    def __iter__(self):\n"
              "        global _fc784_foreign_conv_ran\n"
              "        _fc784_foreign_conv_ran = True\n"
              "        yield 88\n");
    App::beginAtomicPresentationMutationTarget(*_doc);
    bool foreignSetRejected = false;
    std::thread foreignPySetter([&] {
        Base::PyGILStateLocker gil;
        try {
            Base::Interpreter().runString(
                ("import FreeCAD\n"
                 "FreeCAD.getDocument('"
                 + _docName
                 + "').getObject('Target').IntegerList = _Fc784ForeignIter()\n")
                    .c_str());
        }
        catch (const Base::Exception&) {
            foreignSetRejected = true;
        }
    });
    foreignPySetter.join();
    App::endAtomicPresentationMutationTarget(*_doc);
    EXPECT_TRUE(foreignSetRejected);
    EXPECT_EQ(object->IntegerList.getValues(), (std::vector<long> {77}));
    runPython("assert _fc784_foreign_conv_ran is False\n");
}

TEST_F(PropertyMutationFrameStateTest, PythonRestorePropertyContentHoldsSetterSpanAndUnwindsOnError)
{
    auto* object = _doc->addObject<App::FeatureTest>("Target");
    ASSERT_NE(object, nullptr);
    object->Integer.setValue(42);

    runPython(
        "import FreeCAD, threading\n"
        "obj = FreeCAD.getDocument('"
        + _docName
        + "').getObject('Target')\n"
          "_fc784_dumped = obj.dumpPropertyContent('Integer')\n"
          "obj.Integer = 10\n"
          "_fc784_buf_entered = threading.Event()\n"
          "_fc784_buf_release = threading.Event()\n"
          "class _Fc784DelayedBuffer:\n"
          "    def __buffer__(self, flags):\n"
          "        _fc784_buf_entered.set()\n"
          "        _fc784_buf_release.wait(5.0)\n"
          "        return memoryview(_fc784_dumped)\n");
    ASSERT_EQ(object->Integer.getValue(), 10);

    // 1. restorePropertyContent holds setter-span admission across buffer acquisition and restore.
    std::string restoreError;
    std::thread pyRestore([&] {
        Base::PyGILStateLocker gil;
        try {
            Base::Interpreter().runString(
                ("import FreeCAD\n"
                 "FreeCAD.getDocument('"
                 + _docName
                 + "').getObject('Target').restorePropertyContent('Integer', _Fc784DelayedBuffer())\n")
                    .c_str());
        }
        catch (const Base::Exception& exc) {
            restoreError = exc.what();
        }
    });

    bool entered = false;
    {
        Base::PyGILStateLocker gil;
        Base::Interpreter().runString("_fc784_buf_ok = _fc784_buf_entered.wait(5.0)\n");
        PyObject* mainMod = PyImport_AddModule("__main__");
        PyObject* flag = PyObject_GetAttrString(mainMod, "_fc784_buf_ok");
        entered = flag && PyObject_IsTrue(flag);
        Py_XDECREF(flag);
    }

    std::promise<std::thread::id> idPromise;
    auto idFuture = idPromise.get_future();
    std::promise<void> startTarget;
    auto startTargetFuture = startTarget.get_future();
    std::atomic<bool> targetEntered {false};
    long observedDuringTarget = -1;
    std::thread targetThread([&] {
        idPromise.set_value(std::this_thread::get_id());
        startTargetFuture.wait();
        App::beginAtomicPresentationMutationTarget(*_doc);
        targetEntered.store(true, std::memory_order_release);
        observedDuringTarget = object->Integer.getValue();
        App::endAtomicPresentationMutationTarget(*_doc);
    });

    SiblingAdmissionWaitProbe blocked(idFuture.get());
    startTarget.set_value();
    const bool waited = entered && blocked.wait();
    const bool enteredWhilePaused = targetEntered.load(std::memory_order_acquire);

    {
        Base::PyGILStateLocker gil;
        Base::Interpreter().runString("_fc784_buf_release.set()\n");
    }
    pyRestore.join();
    targetThread.join();

    ASSERT_TRUE(entered);
    EXPECT_TRUE(restoreError.empty()) << restoreError;
    EXPECT_TRUE(waited);
    EXPECT_FALSE(enteredWhilePaused);
    EXPECT_TRUE(targetEntered.load(std::memory_order_acquire));
    EXPECT_EQ(observedDuringTarget, 42);
    EXPECT_EQ(object->Integer.getValue(), 42);

    // 2. Corrupt restore fails cleanly and does not leak setter-span admission.
    object->Integer.setValue(10);
    runPython(
        "import FreeCAD\n"
        "obj = FreeCAD.getDocument('"
        + _docName
        + "').getObject('Target')\n"
          "try:\n"
          "    obj.restorePropertyContent('Integer', b'not-a-valid-property-stream')\n"
          "    raise AssertionError('corrupt restore succeeded')\n"
          "except IOError:\n"
          "    pass\n");
    EXPECT_NO_THROW({
        App::beginAtomicPresentationMutationTarget(*_doc);
        App::endAtomicPresentationMutationTarget(*_doc);
    });

    // 3. Restore during an active foreign mutation target is rejected before buffer acquisition.
    runPython("_fc784_foreign_buf_ran = False\n"
              "class _Fc784ForeignBuffer:\n"
              "    def __buffer__(self, flags):\n"
              "        global _fc784_foreign_buf_ran\n"
              "        _fc784_foreign_buf_ran = True\n"
              "        return memoryview(_fc784_dumped)\n");
    App::beginAtomicPresentationMutationTarget(*_doc);
    bool rejectedInForeignTarget = false;
    std::thread foreignRestore([&] {
        Base::PyGILStateLocker gil;
        try {
            Base::Interpreter().runString(
                ("import FreeCAD\n"
                 "FreeCAD.getDocument('"
                 + _docName
                 + "').getObject('Target').restorePropertyContent('Integer', _Fc784ForeignBuffer())\n")
                    .c_str());
        }
        catch (const Base::Exception&) {
            rejectedInForeignTarget = true;
        }
    });
    foreignRestore.join();
    App::endAtomicPresentationMutationTarget(*_doc);
    EXPECT_TRUE(rejectedInForeignTarget);
    EXPECT_EQ(object->Integer.getValue(), 10);
    runPython("assert _fc784_foreign_buf_ran is False\n");
}

TEST_F(PropertyMutationFrameStateTest, ObjectLabelChangeHoldsSetterSpanAcrossBeforeLabelHook)
{
    auto custom = std::make_unique<PausingLabelFeature>();
    auto* object = custom.get();
    _doc->addObject(custom.release(), "LabelTarget");
    ASSERT_EQ(_doc->getObject("LabelTarget"), object);
    object->Label.setValue("BeforeLabel");

    std::promise<void> entered;
    auto enteredFuture = entered.get_future();
    std::promise<void> release;
    auto releaseFuture = release.get_future();
    object->onLabelHook = [&](std::string&) {
        entered.set_value();
        releaseFuture.wait();
    };

    std::thread labelSetter([&] { object->Label.setValue("AfterLabel"); });
    const bool paused =
        enteredFuture.wait_for(tests::scaledTimeout(std::chrono::seconds(5)))
        == std::future_status::ready;

    std::promise<std::thread::id> idPromise;
    auto idFuture = idPromise.get_future();
    std::promise<void> startTarget;
    auto startTargetFuture = startTarget.get_future();
    std::atomic<bool> targetEntered {false};
    std::string observedLabelDuringTarget;
    std::thread targetThread([&] {
        idPromise.set_value(std::this_thread::get_id());
        startTargetFuture.wait();
        App::beginAtomicPresentationMutationTarget(*_doc);
        targetEntered.store(true, std::memory_order_release);
        observedLabelDuringTarget = object->Label.getStrValue();
        App::endAtomicPresentationMutationTarget(*_doc);
    });

    SiblingAdmissionWaitProbe blocked(idFuture.get());
    startTarget.set_value();
    const bool waited = paused && blocked.wait();
    const bool enteredWhilePaused = targetEntered.load(std::memory_order_acquire);

    release.set_value();
    labelSetter.join();
    targetThread.join();
    object->onLabelHook = nullptr;

    ASSERT_TRUE(paused);
    EXPECT_TRUE(waited);
    EXPECT_FALSE(enteredWhilePaused);
    EXPECT_TRUE(targetEntered.load(std::memory_order_acquire));
    EXPECT_EQ(observedLabelDuringTarget, "AfterLabel");
    EXPECT_EQ(object->Label.getStrValue(), "AfterLabel");

    // Foreign mutation target rejects Label changes before onBeforeChangeLabel runs.
    bool foreignHookRan = false;
    object->onLabelHook = [&](std::string&) { foreignHookRan = true; };
    App::beginAtomicPresentationMutationTarget(*_doc);
    bool foreignLabelRejected = false;
    std::thread foreignLabel([&] {
        try {
            object->Label.setValue("ForeignLabel");
        }
        catch (const Base::RuntimeError&) {
            foreignLabelRejected = true;
        }
    });
    foreignLabel.join();
    App::endAtomicPresentationMutationTarget(*_doc);
    object->onLabelHook = nullptr;
    EXPECT_TRUE(foreignLabelRejected);
    EXPECT_FALSE(foreignHookRan);
    EXPECT_EQ(object->Label.getStrValue(), "AfterLabel");
}

}  // namespace

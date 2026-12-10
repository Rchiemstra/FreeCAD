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
#include <App/PropertyPythonObject.h>
#include <App/PropertyStandard.h>
#include <App/private/MainThreadSignalTestHooks.h>
#include <Base/Interpreter.h>
#include <Base/Reader.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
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

}  // namespace

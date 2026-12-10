// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <QApplication>

#include <sstream>
#include <string>
#include <thread>

#include <App/Application.h>
#include <App/Document.h>
#include <App/DocumentObject.h>
#include <App/DocumentWouldBlock.h>
#include <App/MainThreadSignal.h>
#include <App/PropertyPythonObject.h>
#include <App/PropertyStandard.h>
#include <App/private/MainThreadSignalTestHooks.h>
#include <Base/Interpreter.h>
#include <Base/Reader.h>
#include <Gui/Application.h>
#include <Gui/Document.h>
#include <Gui/DocumentExecutionIngress.h>
#include <Gui/ViewProviderDocumentObject.h>
#include <src/App/InitApplication.h>

namespace
{

// Earlier Gui suites clear MainThreadSignal hooks in TearDown while
// Gui::Application::Instance stays alive. This suite then skips construction
// and isGuiThread() is false for the rest of the process. Put the production
// hooks back for these tests only, and restore whatever was installed before.
App::Test::MainThreadSignalHooks previousMainThreadHooks {};
bool restoredClearedMainThreadHooks = false;

class ViewProviderPropertyMutationCloseGuard: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        if (!QApplication::instance()) {
            static int argc = 1;
            static char name[] = "ViewProviderPropertyMutationClose";
            static char* argv[] = {name, nullptr};
            new QApplication(argc, argv);
        }
        tests::initApplication();
        if (!Gui::Application::Instance) {
            Gui::Application::initApplication();
            Gui::Application::initOpenInventor();
            new Gui::Application(true);
        }
        if (!App::MainThreadSignalConfig::hasHooks()) {
            previousMainThreadHooks = App::Test::exchangeMainThreadSignalHooks({});
            Gui::Application::reinstallMainThreadSignalHooks();
            restoredClearedMainThreadHooks = true;
        }
    }

    static void TearDownTestSuite()
    {
        if (restoredClearedMainThreadHooks) {
            static_cast<void>(App::Test::exchangeMainThreadSignalHooks(previousMainThreadHooks));
            restoredClearedMainThreadHooks = false;
        }
    }

    void SetUp() override
    {
        ASSERT_TRUE(App::DocumentWouldBlock::isGuiThread());
        ASSERT_FALSE(App::MainThreadSignalConfig::insideBlockingInvoke());

        App::DocumentInitFlags flags;
        flags.createView = false;
        _docName = App::GetApplication().getUniqueDocumentName("VpMutationClose");
        _document = App::GetApplication().newDocument(_docName.c_str(), "testUser", flags);
        ASSERT_NE(_document, nullptr);
        _guiDocument = Gui::Application::Instance->getDocument(_document);
        ASSERT_NE(_guiDocument, nullptr);

        _object = _document->addObject(
            "App::FeaturePython",
            "Target",
            true,
            "Gui::ViewProviderFeaturePython"
        );
        ASSERT_NE(_object, nullptr);
        _provider = dynamic_cast<Gui::ViewProviderDocumentObject*>(
            _guiDocument->getViewProvider(_object)
        );
        ASSERT_NE(_provider, nullptr);
    }

    void TearDown() override
    {
        if (!_docName.empty() && App::GetApplication().getDocument(_docName.c_str())) {
            App::GetApplication().closeDocument(_docName.c_str());
        }
        _provider = nullptr;
        _object = nullptr;
        _guiDocument = nullptr;
        _document = nullptr;
        _docName.clear();
    }

    void runPython(const std::string& script)
    {
        Base::PyGILStateLocker gil;
        try {
            Base::Interpreter().runString(script.c_str());
        }
        catch (const Base::Exception& exception) {
            ADD_FAILURE() << exception.what();
        }
        catch (const std::exception& exception) {
            ADD_FAILURE() << exception.what();
        }
    }

    void expectDocumentSurvivedThenClose()
    {
        ASSERT_EQ(App::GetApplication().getDocument(_docName.c_str()), _document);
        EXPECT_FALSE(_document->propertyMutationFrameActive());
        EXPECT_FALSE(_document->propertyMutationFrameActiveOnCurrentThread());
        const std::string closeScript = "import FreeCAD\n"
                                        "FreeCAD.closeDocument('"
            + _docName
            + "')\n"
              "assert '"
            + _docName + "' not in FreeCAD.listDocuments()\n";
        runPython(closeScript);
        EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), nullptr);
    }

    std::string preamble() const
    {
        return "import FreeCAD\n"
               "doc_name = '"
            + _docName
            + "'\n"
              "doc = FreeCAD.getDocument(doc_name)\n"
              "obj = doc.getObject('Target')\n"
              "vp = obj.ViewObject\n"
              "assert vp is not None\n"
              "events = {'errors': [], 'succeeded': False}\n"
              "def attempt_close(tag):\n"
              "    try:\n"
              "        FreeCAD.closeDocument(doc_name)\n"
              "        events['succeeded'] = True\n"
              "    except RuntimeError as exc:\n"
              "        events['errors'].append((tag, str(exc)))\n";
    }

    std::string _docName;
    App::Document* _document {nullptr};
    Gui::Document* _guiDocument {nullptr};
    App::DocumentObject* _object {nullptr};
    Gui::ViewProviderDocumentObject* _provider {nullptr};
};

TEST_F(ViewProviderPropertyMutationCloseGuard, ConversionHookCannotCloseDocument)
{
    const std::string script = preamble()
        + "vp.addProperty('App::PropertyStringList', 'Items')\n"
          "class ClosingIter:\n"
          "    def __iter__(self):\n"
          "        attempt_close('__iter__')\n"
          "        yield 'item1'\n"
          "vp.Items = ClosingIter()\n"
          "assert not events['succeeded'], f'reentrant close during conversion succeeded: "
          "{events}'\n"
          "tags = [tag for tag, _ in events['errors']]\n"
          "assert '__iter__' in tags, f'missing conversion refusal: {events}'\n"
          "assert vp.Items == ['item1']\n";
    runPython(script);
    expectDocumentSurvivedThenClose();
}

TEST_F(ViewProviderPropertyMutationCloseGuard, ProxyDestructorCannotCloseDocument)
{
    const std::string script = preamble()
        + "class ClosingOnDel:\n"
          "    def __del__(self):\n"
          "        attempt_close('__del__')\n"
          "vp.Proxy = ClosingOnDel()\n"
          "vp.Proxy = None\n"
          "assert not events['succeeded'], f'reentrant close during Proxy __del__ succeeded: "
          "{events}'\n"
          "tags = [tag for tag, _ in events['errors']]\n"
          "assert '__del__' in tags, f'missing Proxy __del__ refusal: {events}'\n"
          "assert vp.Proxy is None\n";
    runPython(script);
    expectDocumentSurvivedThenClose();
}

TEST_F(ViewProviderPropertyMutationCloseGuard, AppendDynamicPropertyObserverCannotCloseDocument)
{
    const std::string script = preamble()
        + "class AppendObserver:\n"
          "    def slotAppendDynamicProperty(self, container, prop):\n"
          "        if prop == 'DynFromObserver':\n"
          "            attempt_close('append')\n"
          "obs = AppendObserver()\n"
          "FreeCAD.addDocumentObserver(obs)\n"
          "try:\n"
          "    vp.addProperty('App::PropertyInteger', 'DynFromObserver')\n"
          "    vp.DynFromObserver = 3\n"
          "finally:\n"
          "    FreeCAD.removeDocumentObserver(obs)\n"
          "assert not events['succeeded'], f'reentrant close during addProperty succeeded: "
          "{events}'\n"
          "tags = [tag for tag, _ in events['errors']]\n"
          "assert 'append' in tags, f'missing slotAppendDynamicProperty refusal: {events}'\n"
          "assert vp.DynFromObserver == 3\n";
    runPython(script);
    expectDocumentSurvivedThenClose();
}

TEST_F(ViewProviderPropertyMutationCloseGuard, PropertySignalChangedCannotCloseDocument)
{
    auto* prop = dynamic_cast<App::PropertyInteger*>(
        _provider->addDynamicProperty("App::PropertyInteger", "Observed")
    );
    ASSERT_NE(prop, nullptr);

    bool sawSignal = false;
    bool closeAccepted = true;
    bool frameActive = false;
    auto connection = prop->signalChanged.connect([&](const App::Property&) {
        sawSignal = true;
        frameActive = _document->propertyMutationFrameActiveOnCurrentThread();
        closeAccepted = App::GetApplication().closeDocument(_docName.c_str());
    });
    prop->setValue(7);
    connection.disconnect();

    EXPECT_TRUE(sawSignal);
    EXPECT_TRUE(frameActive);
    EXPECT_FALSE(closeAccepted);
    EXPECT_EQ(prop->getValue(), 7);
    expectDocumentSurvivedThenClose();
}

TEST_F(ViewProviderPropertyMutationCloseGuard, RenameDynamicPropertyCannotCloseDocument)
{
    auto* prop = _provider->addDynamicProperty("App::PropertyInteger", "OldName");
    ASSERT_NE(prop, nullptr);

    bool sawSignal = false;
    bool closeAccepted = true;
    bool frameActive = false;
    auto connection = App::GetApplication().signalRenameDynamicProperty.connect(
        [&](const App::Property& renamed, const char*) {
            if (&renamed != prop) {
                return;
            }
            sawSignal = true;
            frameActive = _document->propertyMutationFrameActiveOnCurrentThread();
            closeAccepted = App::GetApplication().closeDocument(_docName.c_str());
        }
    );
    EXPECT_TRUE(_provider->renameDynamicProperty(prop, "NewName"));
    connection.disconnect();

    EXPECT_TRUE(sawSignal);
    EXPECT_TRUE(frameActive);
    EXPECT_FALSE(closeAccepted);
    EXPECT_STREQ(_provider->getPropertyName(prop), "NewName");
    expectDocumentSurvivedThenClose();
}

TEST_F(ViewProviderPropertyMutationCloseGuard, EditorModeAndStatusConversionCannotCloseDocument)
{
    const std::string script = preamble()
        + "vp.addProperty('App::PropertyStringList', 'Items')\n"
          "class ClosingBit:\n"
          "    def __index__(self):\n"
          "        attempt_close('status-index')\n"
          "        return 2\n"
          "    def __int__(self):\n"
          "        attempt_close('status-int')\n"
          "        return 2\n"
          "vp.setEditorMode('Items', ['Hidden'])\n"
          "vp.setPropertyStatus('Items', ClosingBit())\n"
          "assert not events['succeeded'], f'reentrant close during status conversion succeeded: "
          "{events}'\n"
          "tags = [tag for tag, _ in events['errors']]\n"
          "assert 'status-index' in tags or 'status-int' in tags, f'missing setPropertyStatus "
          "refusal: {events}'\n"
          "assert 'Hidden' in vp.getEditorMode('Items')\n"
          "assert 'ReadOnly' in vp.getPropertyStatus('Items')\n";
    runPython(script);
    expectDocumentSurvivedThenClose();
}

// setEditorMode(name, int) parses the mode with the "h" converter before any
// PropertyMutationFrameGuard. __index__/__int__ therefore used to run while
// closeDocument could still destroy the view provider under the setter.
// The list form only accepts real strings (Py::String does not call __str__).
TEST_F(ViewProviderPropertyMutationCloseGuard, EditorModeIntegerConversionCannotCloseDocument)
{
    const std::string script = preamble()
        + "vp.addProperty('App::PropertyString', 'Note')\n"
          "class ClosingMode:\n"
          "    def __index__(self):\n"
          "        attempt_close('editor-index')\n"
          "        return 2\n"
          "    def __int__(self):\n"
          "        attempt_close('editor-int')\n"
          "        return 2\n"
          "vp.setEditorMode('Note', ClosingMode())\n"
          "assert not events['succeeded'], f'reentrant close during setEditorMode int conversion "
          "succeeded: {events}'\n"
          "tags = [tag for tag, _ in events['errors']]\n"
          "assert 'editor-index' in tags or 'editor-int' in tags, f'missing setEditorMode int "
          "refusal: {events}'\n"
          "assert 'Hidden' in vp.getEditorMode('Note')\n"
          "assert 'ReadOnly' not in vp.getEditorMode('Note')\n"
          "vp.setEditorMode('Note', 1)\n"
          "assert 'ReadOnly' in vp.getEditorMode('Note')\n"
          "assert 'Hidden' not in vp.getEditorMode('Note')\n"
          "vp.setEditorMode('Note', 0)\n"
          "assert vp.getEditorMode('Note') == []\n";
    runPython(script);
    expectDocumentSurvivedThenClose();
}

TEST_F(ViewProviderPropertyMutationCloseGuard, PythonObjectRestoreHookCannotCloseDocument)
{
    const std::string setup = preamble()
        + "vp.addProperty('App::PropertyPythonObject', 'Payload')\n"
          "class Hook:\n"
          "    def loads(self, state):\n"
          "        attempt_close('vp-restore-loads')\n"
          "        self.loaded = True\n"
          "vp.Payload = Hook()\n";
    runPython(setup);
    if (HasFailure()) {
        return;
    }

    auto* prop = dynamic_cast<App::PropertyPythonObject*>(
        _provider->getDynamicPropertyByName("Payload")
    );
    ASSERT_NE(prop, nullptr);
    const std::string xml = "<?xml version='1.0' encoding='utf-8'?>\n"
                            "<Document>\n"
                            "<Python value=\"{}\" json=\"yes\"/>\n"
                            "</Document>\n";
    std::stringstream data(xml);
    Base::XMLReader reader("ViewProviderPropertyPythonObject.xml", data);
    try {
        prop->Restore(reader);
    }
    catch (const Base::Exception& exception) {
        ADD_FAILURE() << exception.what();
    }
    catch (const std::exception& exception) {
        ADD_FAILURE() << exception.what();
    }

    const std::string check
        = "assert not events['succeeded'], f'reentrant close during view restore succeeded: "
          "{events}'\n"
          "tags = [tag for tag, _ in events['errors']]\n"
          "assert 'vp-restore-loads' in tags, f'missing view Restore refusal: {events}'\n"
          "assert vp.Payload.loaded is True\n";
    runPython(check);
    expectDocumentSurvivedThenClose();
}

TEST_F(ViewProviderPropertyMutationCloseGuard, DirectCloseIngressRespectsActiveMutationFrame)
{
    App::Document::PropertyMutationFrameGuard guard(*_document);

    // GUI thread: the close command is offered to the lane and comes back Busy
    // without cancelling the recovery write.
    EXPECT_FALSE(Gui::submitDocumentClose(*_document, true));

    // A foreign thread short-circuits the GUI-only path and still hits the
    // document's active property frame check.
    bool accepted = true;
    std::thread worker([&] { accepted = Gui::submitDocumentClose(*_document, true); });
    worker.join();
    EXPECT_FALSE(accepted);
    EXPECT_NE(App::GetApplication().getDocument(_docName.c_str()), nullptr);
}

TEST_F(ViewProviderPropertyMutationCloseGuard, DetachedProviderGuardDocumentIsNull)
{
    Gui::ViewProviderDocumentObject detached;
    EXPECT_EQ(detached.getObject(), nullptr);
    EXPECT_EQ(detached.propertyMutationGuardDocument(), nullptr);
    EXPECT_FALSE(detached.removeDynamicProperty("Missing"));
}

}  // namespace

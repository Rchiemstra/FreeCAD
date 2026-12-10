// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <QApplication>

#include <src/App/InitApplication.h>

#include <App/Application.h>
#include <App/Document.h>
#include <App/DocumentObject.h>
#include <App/DocumentWouldBlock.h>
#include <App/FeatureTest.h>
#include <App/PropertyPythonObject.h>
#include <App/PropertyStandard.h>
#include <Base/Interpreter.h>
#include <Gui/Application.h>
#include <Gui/Document.h>
#include <Gui/ViewProviderDocumentObject.h>

#include <string>

namespace
{

class PropertyMutationCloseGuardGuiTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        if (!QApplication::instance()) {
            static int argc = 1;
            static char name[] = "PropertyMutationCloseGuardGui";
            static char* argv[] = {name, nullptr};
            new QApplication(argc, argv);
        }
        tests::initApplication();
        if (!Gui::Application::Instance) {
            Gui::Application::initApplication();
            Gui::Application::initOpenInventor();
            new Gui::Application(true);
        }
    }

    void SetUp() override
    {
        ASSERT_TRUE(App::DocumentWouldBlock::isGuiThread());
        ASSERT_FALSE(App::MainThreadSignalConfig::insideBlockingInvoke());

        App::DocumentInitFlags flags;
        flags.createView = false;
        _docName = App::GetApplication().getUniqueDocumentName("GuiPropMutationClose");
        _document = App::GetApplication().newDocument(_docName.c_str(), "testUser", flags);
        ASSERT_NE(_document, nullptr);
        _guiDocument = Gui::Application::Instance->getDocument(_document);
        ASSERT_NE(_guiDocument, nullptr);

        _target = _document->addObject(
            "App::FeaturePython",
            "Target",
            true,
            "Gui::ViewProviderFeaturePython"
        );
        ASSERT_NE(_target, nullptr);
        ASSERT_NE(_guiDocument->getViewProvider(_target), nullptr);
        auto* property = dynamic_cast<App::PropertyInteger*>(
            _target->addDynamicProperty("App::PropertyInteger", "Observed")
        );
        ASSERT_NE(property, nullptr);
        property->setValue(10);
    }

    void TearDown() override
    {
        if (_document && _docName.size() > 0
            && App::GetApplication().getDocument(_docName.c_str()) == _document) {
            App::GetApplication().closeDocument(_docName.c_str());
        }
        _document = nullptr;
        _guiDocument = nullptr;
        _target = nullptr;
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
        ASSERT_EQ(App::GetApplication().getDocument(_docName.c_str()), _document);
        const std::string script = "import FreeCAD\n"
                                   "doc_name = '"
            + _docName
            + "'\n"
              "doc = FreeCAD.getDocument(doc_name)\n"
              "assert doc is not None\n"
              "obj = doc.getObject('Target')\n"
              "assert obj is not None\n"
            + valueCheck
            + "FreeCAD.closeDocument(doc_name)\n"
              "assert doc_name not in FreeCAD.listDocuments()\n";
        runPython(script);
        EXPECT_EQ(App::GetApplication().getDocument(_docName.c_str()), nullptr);
        _document = nullptr;
    }

    std::string _docName;
    App::Document* _document {nullptr};
    Gui::Document* _guiDocument {nullptr};
    App::DocumentObject* _target {nullptr};
};

TEST_F(PropertyMutationCloseGuardGuiTest, MainThreadBeforeChangeObserverCannotCloseDocument)
{
    runPython("import FreeCAD\n"
              "doc_name = '" + _docName + "'\n"
              "doc = FreeCAD.getDocument(doc_name)\n"
              "obj = doc.getObject('Target')\n"
              "state = {'before': [], 'changed': [], 'succeeded': False, 'errors': []}\n"
              "class ReentrantObserver:\n"
              "    def slotBeforeChangeObject(self, o, prop):\n"
              "        if o.Document.Name != doc_name or prop != 'Observed':\n"
              "            return\n"
              "        state['before'].append(prop)\n"
              "        try:\n"
              "            FreeCAD.closeDocument(doc_name)\n"
              "            state['succeeded'] = True\n"
              "        except RuntimeError as exc:\n"
              "            state['errors'].append(str(exc))\n"
              "    def slotChangedObject(self, o, prop):\n"
              "        if o.Document.Name != doc_name or prop != 'Observed':\n"
              "            return\n"
              "        state['changed'].append(prop)\n"
              "obs = ReentrantObserver()\n"
              "FreeCAD.addDocumentObserver(obs)\n"
              "try:\n"
              "    obj.Observed = 42\n"
              "finally:\n"
              "    FreeCAD.removeDocumentObserver(obs)\n"
              "assert FreeCAD.getDocument(doc_name) is not None, 'document was destroyed'\n"
              "assert state['before'] == ['Observed'], state\n"
              "assert state['changed'] == ['Observed'], state\n"
              "assert state['succeeded'] is False, state\n"
              "assert len(state['errors']) == 1, state\n"
              "assert obj.Observed == 42, obj.Observed\n");

    ASSERT_EQ(App::GetApplication().getDocument(_docName.c_str()), _document);
    EXPECT_EQ(
        static_cast<App::PropertyInteger*>(_target->getPropertyByName("Observed"))->getValue(),
        42
    );
    expectSurvivedThenClose("assert obj.Observed == 42, obj.Observed\n");
}

TEST_F(PropertyMutationCloseGuardGuiTest, MainThreadChangedObserverCannotCloseDocument)
{
    runPython("import FreeCAD\n"
              "doc_name = '" + _docName + "'\n"
              "doc = FreeCAD.getDocument(doc_name)\n"
              "obj = doc.getObject('Target')\n"
              "state = {'changed': 0, 'succeeded': False, 'errors': []}\n"
              "class ReentrantChangedObserver:\n"
              "    def slotChangedObject(self, o, prop):\n"
              "        if o.Document.Name != doc_name or prop != 'Observed':\n"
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
              "    obj.Observed = 43\n"
              "finally:\n"
              "    FreeCAD.removeDocumentObserver(obs)\n"
              "assert state['changed'] == 1, state\n"
              "assert state['succeeded'] is False, state\n"
              "assert len(state['errors']) == 1, state\n"
              "assert obj.Observed == 43\n"
              "assert FreeCAD.getDocument(doc_name) is not None\n");

    EXPECT_EQ(
        static_cast<App::PropertyInteger*>(_target->getPropertyByName("Observed"))->getValue(),
        43
    );
    expectSurvivedThenClose("assert obj.Observed == 43, obj.Observed\n");
}

TEST_F(PropertyMutationCloseGuardGuiTest, ViewProviderBeforeChangeObserverCannotCloseDocument)
{
    runPython("import FreeCAD\n"
              "import FreeCADGui as Gui\n"
              "doc_name = '" + _docName + "'\n"
              "doc = FreeCAD.getDocument(doc_name)\n"
              "obj = doc.getObject('Target')\n"
              "vp = obj.ViewObject\n"
              "assert vp is not None\n"
              "state = {'before': [], 'succeeded': False, 'errors': []}\n"
              "class ViewObserver:\n"
              "    def slotBeforeChangeObject(self, view, prop):\n"
              "        if prop != 'Observed':\n"
              "            return\n"
              "        state['before'].append(prop)\n"
              "        try:\n"
              "            FreeCAD.closeDocument(doc_name)\n"
              "            state['succeeded'] = True\n"
              "        except RuntimeError as exc:\n"
              "            state['errors'].append(str(exc))\n"
              "vp.addProperty('App::PropertyInteger', 'Observed')\n"
              "obs = ViewObserver()\n"
              "Gui.addDocumentObserver(obs)\n"
              "try:\n"
              "    vp.Observed = 11\n"
              "finally:\n"
              "    Gui.removeDocumentObserver(obs)\n"
              "assert state['before'] == ['Observed'], state\n"
              "assert state['succeeded'] is False, state\n"
              "assert len(state['errors']) == 1, state\n"
              "assert vp.Observed == 11\n"
              "assert FreeCAD.getDocument(doc_name) is not None\n");

    expectSurvivedThenClose("assert obj.ViewObject.Observed == 11\n");
}

TEST_F(PropertyMutationCloseGuardGuiTest, ViewProviderConversionHookCannotCloseDocument)
{
    runPython("import FreeCAD\n"
              "doc_name = '" + _docName + "'\n"
              "doc = FreeCAD.getDocument(doc_name)\n"
              "obj = doc.getObject('Target')\n"
              "vp = obj.ViewObject\n"
              "vp.addProperty('App::PropertyStringList', 'Items')\n"
              "state = {'succeeded': False, 'errors': []}\n"
              "class ClosingIter:\n"
              "    def __iter__(self):\n"
              "        try:\n"
              "            FreeCAD.closeDocument(doc_name)\n"
              "            state['succeeded'] = True\n"
              "        except RuntimeError as exc:\n"
              "            state['errors'].append(str(exc))\n"
              "        yield 'first'\n"
              "        yield 'second'\n"
              "vp.Items = ClosingIter()\n"
              "assert state['succeeded'] is False, state\n"
              "assert len(state['errors']) == 1, state\n"
              "assert vp.Items == ['first', 'second'], vp.Items\n"
              "assert FreeCAD.getDocument(doc_name) is not None\n");

    expectSurvivedThenClose(
        "assert obj.ViewObject.Items == ['first', 'second']\n");
}

TEST_F(PropertyMutationCloseGuardGuiTest, ViewProviderProxyDestructorCannotCloseDocument)
{
    _document->addObject("App::FeaturePython", "ProxyTarget", true, "Gui::ViewProviderFeaturePython");

    runPython("import FreeCAD\n"
              "doc_name = '" + _docName + "'\n"
              "doc = FreeCAD.getDocument(doc_name)\n"
              "obj = doc.getObject('ProxyTarget')\n"
              "vp = obj.ViewObject\n"
              "state = {'succeeded': False, 'errors': []}\n"
              "class ClosingOnDel:\n"
              "    def __del__(self):\n"
              "        try:\n"
              "            FreeCAD.closeDocument(doc_name)\n"
              "            state['succeeded'] = True\n"
              "        except RuntimeError as exc:\n"
              "            state['errors'].append(str(exc))\n"
              "vp.Proxy = ClosingOnDel()\n"
              "vp.Proxy = None\n"
              "assert state['succeeded'] is False, state\n"
              "assert len(state['errors']) == 1, state\n"
              "assert vp.Proxy is None\n"
              "assert FreeCAD.getDocument(doc_name) is not None\n");

    expectSurvivedThenClose("");
}

TEST_F(PropertyMutationCloseGuardGuiTest, DynamicPropertyAppendObserverCannotCloseDocument)
{
    runPython("import FreeCAD\n"
              "doc_name = '" + _docName + "'\n"
              "doc = FreeCAD.getDocument(doc_name)\n"
              "obj = doc.getObject('Target')\n"
              "vp = obj.ViewObject\n"
              "state = {'append': [], 'succeeded': False, 'errors': []}\n"
              "class AppendObserver:\n"
              "    def slotAppendDynamicProperty(self, container, prop):\n"
              "        if prop != 'DynFromObserver':\n"
              "            return\n"
              "        state['append'].append(prop)\n"
              "        try:\n"
              "            FreeCAD.closeDocument(doc_name)\n"
              "            state['succeeded'] = True\n"
              "        except RuntimeError as exc:\n"
              "            state['errors'].append(str(exc))\n"
              "obs = AppendObserver()\n"
              "FreeCAD.addDocumentObserver(obs)\n"
              "try:\n"
              "    vp.addProperty('App::PropertyInteger', 'DynFromObserver')\n"
              "finally:\n"
              "    FreeCAD.removeDocumentObserver(obs)\n"
              "assert state['append'] == ['DynFromObserver'], state\n"
              "assert state['succeeded'] is False, state\n"
              "assert len(state['errors']) == 1, state\n"
              "assert vp.DynFromObserver == 0\n"
              "assert FreeCAD.getDocument(doc_name) is not None\n");

    expectSurvivedThenClose("assert obj.ViewObject.DynFromObserver == 0\n");
}

}  // namespace

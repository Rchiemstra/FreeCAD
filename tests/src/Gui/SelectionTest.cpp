// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <QByteArray>

#include <string>
#include <utility>
#include <vector>

#include <src/App/InitApplication.h>

#include <App/Application.h>
#include <App/Document.h>
#include <App/DocumentObject.h>
#include <App/Part.h>
#include <Base/Interpreter.h>
#include <Gui/Macro.h>
#include <Gui/Selection/Selection.h>
#include <Gui/Selection/SelectionObject.h>
#include <Gui/Selection/SoFCUnifiedSelection.h>

#include "QtApplicationEnvironment.h"

namespace
{

class ObjectNameGate: public Gui::SelectionGate
{
public:
    explicit ObjectNameGate(const char* allowedName)
        : _allowedName(allowedName)
    {}

    bool allow(App::Document*, App::DocumentObject* obj, const char*) override
    {
        if (!obj || _allowedName != obj->getNameInDocument()) {
            notAllowedReason = "rejected by test gate";
            return false;
        }
        return true;
    }

private:
    std::string _allowedName;
};

class RecordingSelectionObserver: public Gui::SelectionObserver
{
public:
    RecordingSelectionObserver()
        : Gui::SelectionObserver(true, Gui::ResolveMode::NoResolve)
    {}

    void onSelectionChanged(const Gui::SelectionChanges& msg) override
    {
        _events.emplace_back(msg.Type, msg.pDocName ? msg.pDocName : "");
    }

    bool saw(Gui::SelectionChanges::MsgType type, const std::string& docName) const
    {
        for (const auto& event : _events) {
            if (event.first == type && event.second == docName) {
                return true;
            }
        }
        return false;
    }

private:
    std::vector<std::pair<Gui::SelectionChanges::MsgType, std::string>> _events;
};

class SelectionTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
    }

    void SetUp() override
    {
        // Keep this fixture headless even if another Gui gtest already created
        // Gui::Application in the shared binary.
        App::DocumentInitFlags createFlags;
        createFlags.createView = false;
        _doc = App::GetApplication().newDocument(_creationName, "testUser", createFlags);
        _docName = _doc->getName();
        _allowedObject = _doc->addObject("App::FeatureTest", "Allowed");
        _rejectedObject = _doc->addObject("App::FeatureTest", "Rejected");
    }

    void TearDown() override
    {
        Gui::Selection().rmvSelectionGate();
        Gui::Selection().clearSelection();
        if (App::GetApplication().getDocument(_docName.c_str())) {
            App::GetApplication().closeDocument(_docName.c_str());
        }
    }

    const char* _creationName = "selection_test";
    std::string _docName;
    App::Document* _doc {};
    App::DocumentObject* _allowedObject {};
    App::DocumentObject* _rejectedObject {};
};

class SelectionCreationNameTest: public SelectionTest
{
protected:
    static void SetUpTestSuite()
    {
        Gui::Test::ensureGuiApplication();
    }

    SelectionCreationNameTest()
    {
        _creationName = "some-thing";
    }
};

Gui::SelectionPickPolicy::Candidate pickCandidate(
    const void* owner,
    int priority,
    bool closeToFirst,
    bool hasGate,
    bool passesGate
)
{
    Gui::SelectionPickPolicy::Candidate candidate;
    candidate.owner = owner;
    candidate.priority = priority;
    candidate.closeToFirst = closeToFirst;
    candidate.hasGate = hasGate;
    candidate.passesGate = passesGate;
    return candidate;
}

}  // namespace

TEST_F(SelectionCreationNameTest, testClearSelectionByCreationName)
{
    auto& selection = Gui::Selection();
    const char* objectName = _allowedObject->getNameInDocument();
    ASSERT_NE(_docName, _creationName);
    ASSERT_TRUE(selection.addSelection(_docName.c_str(), objectName));
    ASSERT_TRUE(selection.isSelected(_docName.c_str(), objectName));

    selection.clearSelection(_creationName);

    EXPECT_FALSE(selection.isSelected(_docName.c_str(), objectName));
}

TEST_F(SelectionCreationNameTest, testClearPreselectionByCreationName)
{
    auto& selection = Gui::Selection();
    selection.setPreselect(_docName.c_str(), _allowedObject->getNameInDocument(), "");
    ASSERT_TRUE(selection.hasPreselection());

    selection.clearSelection(_creationName);

    EXPECT_FALSE(selection.hasPreselection());
}

TEST_F(SelectionCreationNameTest, testPythonClearSelectionByCreationName)
{
    auto& selection = Gui::Selection();
    const char* objectName = _allowedObject->getNameInDocument();
    ASSERT_NE(_docName, _creationName);
    ASSERT_TRUE(selection.addSelection(_creationName, objectName));
    ASSERT_TRUE(selection.isSelected(_docName.c_str(), objectName));

    {
        Base::PyGILStateLocker gil;
        std::string script = "import FreeCADGui\nFreeCADGui.Selection.clearSelection('";
        script += _creationName;
        script += "')\n";
        ASSERT_EQ(PyRun_SimpleString(script.c_str()), 0);
    }

    EXPECT_FALSE(selection.isSelected(_docName.c_str(), objectName));
}

TEST_F(SelectionCreationNameTest, testClearSelectionUsesStoredNameInMacroAndNotification)
{
    auto& selection = Gui::Selection();
    const char* objectName = _allowedObject->getNameInDocument();
    ASSERT_NE(_docName, _creationName);
    ASSERT_TRUE(selection.addSelection(_creationName, objectName));

    RecordingSelectionObserver observer;
    std::vector<std::string> lines;
    {
        Gui::MacroManager::MacroRedirector redirect(
            [&lines](Gui::MacroManager::LineType, const char* line) { lines.emplace_back(line); });
        selection.clearSelection(_creationName);
    }

    EXPECT_TRUE(observer.saw(Gui::SelectionChanges::ClrSelection, _docName));
    ASSERT_EQ(lines.size(), 1U);
    EXPECT_NE(lines[0].find(_docName), std::string::npos) << lines[0];
    EXPECT_EQ(lines[0].find(_creationName), std::string::npos) << lines[0];
}

TEST_F(SelectionCreationNameTest, testSetPreselectByCreationNameUsesStoredName)
{
    auto& selection = Gui::Selection();
    const char* objectName = _allowedObject->getNameInDocument();
    ASSERT_NE(_docName, _creationName);

    ASSERT_EQ(selection.setPreselect(_creationName, objectName, ""), 1);
    EXPECT_STREQ(selection.getPreselection().pDocName, _docName.c_str());
    EXPECT_TRUE(selection.hasPreselection());

    EXPECT_EQ(selection.setPreselect(_docName.c_str(), objectName, ""), -1);
    selection.clearSelection(_docName.c_str());
    EXPECT_FALSE(selection.hasPreselection());

    EXPECT_EQ(selection.setPreselect("missing-document", objectName, ""), 1);
    EXPECT_TRUE(selection.hasPreselection());
}

TEST_F(SelectionCreationNameTest, testUpdateSelectionByCreationNameUsesStoredName)
{
    auto& selection = Gui::Selection();
    const char* objectName = _allowedObject->getNameInDocument();
    ASSERT_NE(_docName, _creationName);
    ASSERT_TRUE(selection.addSelection(_docName.c_str(), objectName));
    ASSERT_EQ(selection.setPreselect(_docName.c_str(), objectName, ""), 1);
    ASSERT_TRUE(selection.hasPreselection());

    RecordingSelectionObserver observer;
    EXPECT_TRUE(selection.updateSelection(false, _creationName, objectName, ""));
    EXPECT_FALSE(selection.hasPreselection());
    EXPECT_TRUE(observer.saw(Gui::SelectionChanges::HideSelection, _docName));
    EXPECT_FALSE(selection.updateSelection(false, "missing-document", objectName, ""));
}

TEST_F(SelectionCreationNameTest, testSetSelectionNotificationUsesStoredName)
{
    auto& selection = Gui::Selection();
    const char* objectName = _allowedObject->getNameInDocument();
    ASSERT_NE(_docName, _creationName);

    RecordingSelectionObserver observer;
    selection.setSelection(_creationName, {_allowedObject});

    ASSERT_TRUE(selection.isSelected(_docName.c_str(), objectName));
    EXPECT_TRUE(observer.saw(Gui::SelectionChanges::SetSelection, _docName));
}

TEST_F(SelectionCreationNameTest, testAddSelectionsMacroUsesStoredName)
{
    auto& selection = Gui::Selection();
    const char* objectName = _allowedObject->getNameInDocument();
    ASSERT_NE(_docName, _creationName);

    std::vector<std::string> lines;
    {
        Gui::MacroManager::MacroRedirector redirect(
            [&lines](Gui::MacroManager::LineType, const char* line) { lines.emplace_back(line); });
        ASSERT_TRUE(selection.addSelections(_creationName, objectName, {"Face1", "Face2"}));
    }

    ASSERT_EQ(lines.size(), 1U);
    EXPECT_NE(lines[0].find(_docName), std::string::npos) << lines[0];
    EXPECT_EQ(lines[0].find(_creationName), std::string::npos) << lines[0];
}

TEST_F(SelectionCreationNameTest, testExternalGateByCreationNameAllowsDocument)
{
    Gui::SelectionGateFilterExternal gate(_creationName);
    EXPECT_TRUE(gate.allow(_doc, _allowedObject, nullptr));
}

TEST_F(SelectionTest, testSelectionAllowsObjectsWhenNoGateIsInstalled)
{
    EXPECT_TRUE(Gui::Selection().testSelection(_doc, _allowedObject));
}

TEST_F(SelectionTest, testSelectionUsesActiveGateWithoutKeepingRejectionReason)
{
    auto* gate = new ObjectNameGate(_allowedObject->getNameInDocument());
    gate->notAllowedReason = "existing reason";
    Gui::Selection().addSelectionGate(gate, Gui::ResolveMode::NoResolve);

    EXPECT_TRUE(Gui::Selection().testSelection(_doc, _allowedObject));
    EXPECT_EQ(gate->notAllowedReason, "existing reason");

    EXPECT_FALSE(Gui::Selection().testSelection(_doc, _rejectedObject));
    EXPECT_EQ(gate->notAllowedReason, "existing reason");
    EXPECT_FALSE(Gui::Selection().hasPreselection());
    EXPECT_FALSE(Gui::Selection().hasSelection(_docName.c_str(), Gui::ResolveMode::NoResolve));
}

TEST(SelectionPickPolicyTest, canFinalizeSinglePickWhenNoGateIsInstalled)
{
    int owner {};
    std::vector<Gui::SelectionPickPolicy::Candidate> candidates {
        pickCandidate(&owner, 0, true, false, true),
    };

    EXPECT_TRUE(Gui::SelectionPickPolicy::canFinalizeSinglePick(candidates));
}

TEST(SelectionPickPolicyTest, continuesSinglePickWhenGateRejectedAllCurrentCandidates)
{
    int owner {};
    std::vector<Gui::SelectionPickPolicy::Candidate> candidates {
        pickCandidate(&owner, 0, true, true, false),
    };

    EXPECT_FALSE(Gui::SelectionPickPolicy::canFinalizeSinglePick(candidates));
}

TEST(SelectionPickPolicyTest, choosesAllowedCandidateWhenPreferredPickIsRejected)
{
    int firstOwner {};
    int secondOwner {};
    std::vector<Gui::SelectionPickPolicy::Candidate> candidates {
        pickCandidate(&firstOwner, 1, true, true, false),
        pickCandidate(&secondOwner, 0, true, true, true),
    };

    EXPECT_EQ(Gui::SelectionPickPolicy::choosePreferredPick(candidates), 1U);
}

TEST(SelectionPickPolicyTest, preservesPriorityChoiceWithinFirstOwner)
{
    int firstOwner {};
    int secondOwner {};
    std::vector<Gui::SelectionPickPolicy::Candidate> candidates {
        pickCandidate(&firstOwner, 1, true, false, true),
        pickCandidate(&firstOwner, 2, true, false, true),
        pickCandidate(&secondOwner, 3, true, false, true),
    };

    EXPECT_EQ(Gui::SelectionPickPolicy::choosePreferredPick(candidates), 1U);
}

TEST(SelectionPickPolicyTest, keepsPreferredPickWhenNoCandidatePassesGate)
{
    int firstOwner {};
    int secondOwner {};
    std::vector<Gui::SelectionPickPolicy::Candidate> candidates {
        pickCandidate(&firstOwner, 1, true, true, false),
        pickCandidate(&secondOwner, 0, true, true, false),
    };

    EXPECT_EQ(Gui::SelectionPickPolicy::choosePreferredPick(candidates), 0U);
}

namespace
{

class SelectionFilterGatePythonTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        Gui::Test::ensureGuiApplication(false);
    }

    void SetUp() override
    {
        App::DocumentInitFlags createFlags;
        createFlags.createView = false;
        _docName = App::GetApplication().getUniqueDocumentName("selection_filter_gate");
        _doc = App::GetApplication().newDocument(_docName.c_str(), "testUser", createFlags);
        _container = static_cast<App::Part*>(_doc->addObject("App::Part", "Container"));
        _child = _doc->addObject("App::FeatureTest", "Child");
        _unparented = _doc->addObject("App::FeatureTest", "Unparented");
        ASSERT_NE(_container, nullptr);
        ASSERT_NE(_child, nullptr);
        ASSERT_NE(_unparented, nullptr);
        _container->addObject(_child);
        _doc->recompute();
        Gui::Selection().rmvSelectionGate();
        Gui::Selection().clearSelection();
    }

    void TearDown() override
    {
        Gui::Selection().rmvSelectionGate();
        Gui::Selection().clearSelection();
        if (App::GetApplication().getDocument(_docName.c_str())) {
            App::GetApplication().closeDocument(_docName.c_str());
        }
    }

    static std::string fetchPythonError()
    {
        PyObject* type = nullptr;
        PyObject* value = nullptr;
        PyObject* traceback = nullptr;
        PyErr_Fetch(&type, &value, &traceback);
        PyErr_NormalizeException(&type, &value, &traceback);
        std::string message;
        if (value) {
            if (PyObject* text = PyObject_Str(value)) {
                if (const char* utf8 = PyUnicode_AsUTF8(text)) {
                    message = utf8;
                }
                Py_DECREF(text);
            }
        }
        Py_XDECREF(type);
        Py_XDECREF(value);
        Py_XDECREF(traceback);
        return message;
    }

    static void runPython(PyObject* globals, const char* script)
    {
        PyObject* result = PyRun_String(script, Py_file_input, globals, globals);
        if (!result) {
            FAIL() << "Python execution failed: " << fetchPythonError();
        }
        Py_DECREF(result);
    }

    std::string _docName;
    App::Document* _doc {};
    App::Part* _container {};
    App::DocumentObject* _child {};
    App::DocumentObject* _unparented {};
};

}  // namespace

TEST_F(SelectionFilterGatePythonTest, filterGateHonorsExplicitResolveModesAndRefcounts)
{
    Base::PyGILStateLocker gil;
    PyObject* globals = PyDict_New();
    ASSERT_NE(globals, nullptr);
    PyDict_SetItemString(globals, "__builtins__", PyEval_GetBuiltins());

    runPython(
        globals,
        "import FreeCADGui as Gui\n"
        "part_filter = Gui.Selection.Filter('SELECT App::Part')\n"
        "child_filter = Gui.Selection.Filter('SELECT App::FeatureTest')\n"
    );
    PyObject* partFilter = PyDict_GetItemString(globals, "part_filter");
    PyObject* childFilter = PyDict_GetItemString(globals, "child_filter");
    ASSERT_NE(partFilter, nullptr);
    ASSERT_NE(childFilter, nullptr);
    const Py_ssize_t partRefsBefore = Py_REFCNT(partFilter);
    const Py_ssize_t childRefsBefore = Py_REFCNT(childFilter);

    // resolve=0 (NoResolve) tests the container itself (App::Part).
    runPython(globals, "Gui.Selection.addSelectionGate(part_filter, 0)\n");
    EXPECT_TRUE(Gui::Selection().hasSelectionGate(_doc));
    EXPECT_EQ(Py_REFCNT(partFilter), partRefsBefore + 1);
    EXPECT_TRUE(Gui::Selection().testSelection(_doc, _container, "Child."));
    EXPECT_FALSE(Gui::Selection().testSelection(_doc, _unparented));

    // resolve=1 (OldStyleElement) resolves "Child." to the child (App::FeatureTest).
    runPython(globals, "Gui.Selection.addSelectionGate(part_filter, 1)\n");
    EXPECT_EQ(Py_REFCNT(partFilter), partRefsBefore + 1);
    EXPECT_FALSE(Gui::Selection().testSelection(_doc, _container, "Child."));
    EXPECT_TRUE(Gui::Selection().testSelection(_doc, _container));

    runPython(globals, "Gui.Selection.addSelectionGate(child_filter, 0)\n");
    EXPECT_EQ(Py_REFCNT(partFilter), partRefsBefore);
    EXPECT_EQ(Py_REFCNT(childFilter), childRefsBefore + 1);
    EXPECT_FALSE(Gui::Selection().testSelection(_doc, _container, "Child."));

    runPython(globals, "Gui.Selection.addSelectionGate(child_filter, 1)\n");
    EXPECT_EQ(Py_REFCNT(childFilter), childRefsBefore + 1);
    EXPECT_TRUE(Gui::Selection().testSelection(_doc, _container, "Child."));

    runPython(globals, "Gui.Selection.removeSelectionGate()\n");
    EXPECT_FALSE(Gui::Selection().hasSelectionGate(_doc));
    EXPECT_EQ(Py_REFCNT(partFilter), partRefsBefore);
    EXPECT_EQ(Py_REFCNT(childFilter), childRefsBefore);

    Py_DECREF(globals);
}

TEST_F(SelectionFilterGatePythonTest, filterGateOptionalResolveAndTemporaryFilterLifetime)
{
    Base::PyGILStateLocker gil;
    PyObject* globals = PyDict_New();
    ASSERT_NE(globals, nullptr);
    PyDict_SetItemString(globals, "__builtins__", PyEval_GetBuiltins());

    runPython(
        globals,
        "import gc, FreeCADGui as Gui\n"
        "part_filter = Gui.Selection.Filter('SELECT App::Part')\n"
        "child_filter = Gui.Selection.Filter('SELECT App::FeatureTest')\n"
        "Gui.Selection.addSelectionGate(child_filter)\n"
    );
    EXPECT_TRUE(Gui::Selection().hasSelectionGate(_doc));
    EXPECT_TRUE(Gui::Selection().testSelection(_doc, _container, "Child."));

    runPython(globals, "Gui.Selection.addSelectionGate(part_filter)\n");
    EXPECT_FALSE(Gui::Selection().testSelection(_doc, _container, "Child."));

    // A temporary Filter dropped immediately in Python must stay alive while active.
    runPython(
        globals,
        "Gui.Selection.addSelectionGate(Gui.Selection.Filter('SELECT App::Part'), 0)\n"
        "gc.collect()\n"
    );
    EXPECT_TRUE(Gui::Selection().hasSelectionGate(_doc));
    EXPECT_TRUE(Gui::Selection().testSelection(_doc, _container, "Child."));

    runPython(globals, "Gui.Selection.removeSelectionGate()\n");
    EXPECT_FALSE(Gui::Selection().hasSelectionGate(_doc));

    Py_DECREF(globals);
}

TEST_F(SelectionFilterGatePythonTest, filterGateInvalidResolveAndGenericGateFallback)
{
    Base::PyGILStateLocker gil;
    PyObject* globals = PyDict_New();
    ASSERT_NE(globals, nullptr);
    PyDict_SetItemString(globals, "__builtins__", PyEval_GetBuiltins());

    runPython(
        globals,
        "import FreeCADGui as Gui\n"
        "part_filter = Gui.Selection.Filter('SELECT App::Part')\n"
        "try:\n"
        "    Gui.Selection.addSelectionGate(part_filter, 99)\n"
        "except ValueError:\n"
        "    raised_value_error = True\n"
        "else:\n"
        "    raised_value_error = False\n"
        "assert raised_value_error\n"
        "class GenericGate:\n"
        "    def allow(self, doc, obj, sub):\n"
        "        return obj.isDerivedFrom('App::Part')\n"
        "Gui.Selection.addSelectionGate(GenericGate(), 0)\n"
    );
    EXPECT_TRUE(Gui::Selection().hasSelectionGate(_doc));
    EXPECT_TRUE(Gui::Selection().testSelection(_doc, _container, "Child."));
    EXPECT_FALSE(Gui::Selection().testSelection(_doc, _unparented));

    runPython(globals, "Gui.Selection.removeSelectionGate()\n");
    EXPECT_FALSE(Gui::Selection().hasSelectionGate(_doc));

    Py_DECREF(globals);
}

TEST(SelectionHistoryTest, forwardEntriesAreNearestFirst)
{
    constexpr auto marker = "FREECAD_SELECTION_HISTORY_CHILD";
    if (qEnvironmentVariableIsEmpty(marker)) {
        Gui::Test::ensureGuiApplication();
        Gui::Test::expectIsolatedGuiTest(
            QStringLiteral("SelectionHistoryTest.forwardEntriesAreNearestFirst"),
            QString::fromLatin1(marker));
        return;
    }

    Gui::Test::ensureGuiApplication();
    auto& app = App::GetApplication();
    auto* doc = app.newDocument("selection_history", "testUser");
    ASSERT_NE(doc, nullptr);
    auto& selection = Gui::Selection();
    for (const char* name : {"First", "Second", "Third", "Fourth"}) {
        ASSERT_NE(doc->addObject("App::FeatureTest", name), nullptr);
        selection.clearSelection();
        ASSERT_TRUE(selection.addSelection(doc->getName(), name));
        selection.selStackPush();
    }

    selection.selStackGoBack();
    auto forward = selection.selStackGet(nullptr, Gui::ResolveMode::OldStyleElement, -1);
    ASSERT_EQ(forward.size(), 1U);
    EXPECT_STREQ(forward[0].getFeatName(), "Fourth");
    EXPECT_TRUE(selection.selStackGet(nullptr, Gui::ResolveMode::OldStyleElement, -2).empty());

    selection.selStackGoBack();
    forward = selection.selStackGet(nullptr, Gui::ResolveMode::OldStyleElement, -1);
    ASSERT_EQ(forward.size(), 1U);
    EXPECT_STREQ(forward[0].getFeatName(), "Third");
    forward = selection.selStackGet(nullptr, Gui::ResolveMode::OldStyleElement, -2);
    ASSERT_EQ(forward.size(), 1U);
    EXPECT_STREQ(forward[0].getFeatName(), "Fourth");
    selection.clearSelection();
    app.closeDocument(doc->getName());
}

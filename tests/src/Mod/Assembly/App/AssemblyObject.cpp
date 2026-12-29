// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>
#include <string>

#include <algorithm>
#include <functional>
#include <stdexcept>

#include <FCConfig.h>

#include <App/Application.h>
#include <App/Document.h>
#include <App/DocumentObjectGroup.h>
#include <App/Expression.h>
#include <App/FeatureTest.h>
#include <App/Link.h>
#include <App/ObjectIdentifier.h>
#include <App/Part.h>
#include <Base/Console.h>
#include <Base/Interpreter.h>
#include <Mod/Assembly/App/AssemblyLink.h>
#include <Mod/Assembly/App/AssemblyObject.h>
#include <Mod/Assembly/App/AssemblyUtils.h>
#include <Mod/Assembly/App/BomObject.h>
#include <Mod/Assembly/App/Groups.h>
#include <Mod/Assembly/App/OwnerDispatchPy.h>
#include <OndselSolver/ASMTAssembly.h>
#include <src/App/InitApplication.h>

namespace
{
std::string describeException(const Base::Exception& exception)
{
    std::string text = exception.what() ? exception.what() : "";
    if (const auto* py = dynamic_cast<const Base::PyException*>(&exception)) {
        if (!py->getErrorType().empty()) {
            text = py->getErrorType() + ": " + text;
        }
        if (!py->getStackTrace().empty()) {
            text += "\n";
            text += py->getStackTrace();
        }
    }
    if (text.empty()) {
        text = "FreeCAD exception with an empty message";
    }
    return text;
}

[[noreturn]] void throwPyAsRuntimeError()
{
    try {
        const Base::PyException py;
        throw std::runtime_error(describeException(py));
    }
    catch (const std::runtime_error&) {
        throw;
    }
    catch (const Base::Exception& exception) {
        throw std::runtime_error(describeException(exception));
    }
    catch (...) {
        throw std::runtime_error("Python exception with no FreeCAD message");
    }
}

void runChecked(const char* code)
{
    try {
        Base::Interpreter().runString(code);
    }
    catch (const Base::Exception& exception) {
        throw std::runtime_error(describeException(exception));
    }
    catch (const Py::Exception&) {
        throwPyAsRuntimeError();
    }
}

void runChecked(const std::string& code)
{
    runChecked(code.c_str());
}

Py::Object evalChecked(const char* code)
{
    try {
        return Base::Interpreter().runStringObject(code);
    }
    catch (const Base::Exception& exception) {
        throw std::runtime_error(describeException(exception));
    }
    catch (const Py::Exception&) {
        throwPyAsRuntimeError();
    }
}

int evalLong(const char* code)
{
    try {
        return static_cast<int>(Py::Long(evalChecked(code)));
    }
    catch (const std::runtime_error&) {
        throw;
    }
    catch (const Base::Exception& exception) {
        throw std::runtime_error(describeException(exception));
    }
    catch (const Py::Exception&) {
        throwPyAsRuntimeError();
    }
}

bool evalTrue(const char* code)
{
    try {
        return evalChecked(code).isTrue();
    }
    catch (const std::runtime_error&) {
        throw;
    }
    catch (const Base::Exception& exception) {
        throw std::runtime_error(describeException(exception));
    }
    catch (const Py::Exception&) {
        throwPyAsRuntimeError();
    }
}

// start() registers the patch. A C++ exception crossing PyRun_String never runs
// a Python with/finally, so stop from a C++ destructor. Otherwise one failed
// solve leaves UtilsAssembly patched and every later test dies the same way.
void stopStartedPatches() noexcept
{
    try {
        Base::PyGILStateLocker lock;
        runChecked(
            "import unittest.mock as _um\n"
            "_ps = list(getattr(getattr(_um, '_patch', None), '_active_patches', []) or [])\n"
            "for _p in reversed(_ps):\n"
            "    try:\n"
            "        _p.stop()\n"
            "    except Exception:\n"
            "        pass\n"
        );
    }
    catch (...) {
    }
}

// An assembly whose Python wrapper a test can replace, to fail the relation
// check at the point where the assembly is handed to Python.
class AssemblyWithPyObject: public Assembly::AssemblyObject
{
public:
    std::function<PyObject*()> pyObject;

    PyObject* getPyObject() override
    {
        return pyObject ? pyObject() : AssemblyObject::getPyObject();
    }
};

class ThrowingPropertyList: public App::FeatureTest
{
public:
    bool shouldThrow = false;

    void getPropertyList(std::vector<App::Property*>& properties) const override
    {
        if (shouldThrow) {
            throw std::runtime_error("property list failure");
        }
        FeatureTest::getPropertyList(properties);
    }
};
}  // namespace

namespace Assembly
{
class AssemblyObjectTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
        runChecked("import Part");
        runChecked("import Material");
        runChecked("import Spreadsheet");
        runChecked("import AssemblyApp");
    }

    void SetUp() override
    {
        _docName = App::GetApplication().getUniqueDocumentName("test");
        auto* _doc = App::GetApplication().newDocument(_docName.c_str(), "testUser");
        _document = _doc;
        try {
            _assemblyObj = _doc->addObject<Assembly::AssemblyObject>();
            _jointGroupObj = _assemblyObj->addObject<Assembly::JointGroup>("jointGroupTest");
        }
        catch (const Base::Exception& e) {
            FAIL() << "AssemblyObject setup failed: " << e.what();
        }
        catch (const std::exception& e) {
            FAIL() << "AssemblyObject setup failed(std): " << e.what();
        }
    }

    void TearDown() override
    {
        // Body exceptions skip Python mock __exit__. Drop started patches before
        // the next case creates another document.
        stopStartedPatches();
        try {
            App::GetApplication().closeDocument(_docName.c_str());
        }
        catch (const Base::Exception& exception) {
            ADD_FAILURE() << describeException(exception);
        }
        catch (const std::exception& exception) {
            ADD_FAILURE() << exception.what();
        }
        catch (...) {
            ADD_FAILURE() << "unknown exception while closing the test document";
        }
    }

    Assembly::AssemblyObject* getObject()
    {
        return _assemblyObj;
    }

    // Run the following steps of a test on another assembly of the document.
    void useAssembly(Assembly::AssemblyObject* assembly)
    {
        _assemblyObj = assembly;
        _jointGroupObj = assembly->addObject<Assembly::JointGroup>("otherJointGroup");
    }

    App::Document* getDocument() const
    {
        return _document;
    }

    bool hasSolverSystem() const
    {
        return _assemblyObj->mbdAssembly && _assemblyObj->mbdAssembly->mbdSystem;
    }

    void discardSolverSystem()
    {
        _assemblyObj->mbdAssembly->mbdSystem.reset();
    }

    void makeSolveFixture(bool conflicting = false)
    {
        try {
            Base::Interpreter().runStringArg(
                "import FreeCAD as App, Assembly\n"
                "from unittest.mock import patch\n"
                "_c1_a = App.getDocument('%s').getObject('%s')\n"
                "_c1_base = _c1_a.newObject('Part::Box', 'Base')\n"
                "_c1_lid = _c1_a.newObject('Part::Box', 'Lid')\n"
                "_c1_a.Document.recompute()\n"
                "Assembly.createGroundedJoint(_c1_a, _c1_base, recompute=False)\n"
                "_c1_refs = (Assembly.makeJointReference(_c1_base, 'Face1'), "
                "Assembly.makeJointReference(_c1_lid, 'Face1'))\n"
                "_c1_joint = Assembly.createJoint(_c1_a, 'Fixed', *_c1_refs, solve=False, recompute=False)\n",
                getDocument()->getName(),
                getObject()->getNameInDocument()
            );
        }
        catch (const Base::Exception& exception) {
            throw std::runtime_error(describeException(exception));
        }
        catch (const Py::Exception&) {
            throwPyAsRuntimeError();
        }
        if (conflicting) {
            runChecked(
                "Assembly.createJoint(_c1_a, 'Distance', *_c1_refs, Distance=100, "
                "solve=False, presolve=False, recompute=False)\n"
            );
        }
    }

    void makeDragFixture()
    {
        makeSolveFixture();
        // The patch only covers the joint edit. start/stop keeps it on
        // unittest.mock's active list so TearDown can drop it if this throws.
        runChecked(
            "_c1_edit_patch = patch('JointObject.solveIfAllowed')\n"
            "_c1_edit_patch.start()\n"
            "try:\n"
            "    _c1_joint.JointType = 'Slider'\n"
            "    _c1_joint.Detach1 = _c1_joint.Detach2 = True\n"
            "    _c1_joint.Placement1 = _c1_joint.Placement2 = App.Placement()\n"
            "finally:\n"
            "    _c1_edit_patch.stop()\n"
            "_c2_follower = _c1_a.newObject('Part::Box', 'Follower')\n"
            "_c2_follower.recompute()\n"
            "Assembly.createJoint(_c1_a, 'Fixed', "
            "Assembly.makeJointReference(_c1_lid, 'Face1'), "
            "Assembly.makeJointReference(_c2_follower, 'Face1'), "
            "solve=False, presolve=False, recompute=False)\n"
        );
    }

    int pythonSolve(const char* patchExpression = nullptr)
    {
        try {
            Base::PyGILStateLocker lock;
            if (patchExpression) {
                runChecked(std::string("_c1_patch = ") + patchExpression + "\n_c1_patch.start()\n");
                struct StopPatch
                {
                    ~StopPatch()
                    {
                        stopStartedPatches();
                    }
                } stopPatch;
                runChecked("_c1_status = _c1_a.solve(False)\n");
                (void)stopPatch;
            }
            else {
                runChecked("_c1_status = _c1_a.solve(False)");
            }
            return evalLong("_c1_status");
        }
        catch (const std::runtime_error&) {
            throw;
        }
        catch (const Base::Exception& exception) {
            throw std::runtime_error(describeException(exception));
        }
        catch (const Py::Exception&) {
            throwPyAsRuntimeError();
        }
    }

    void expectValidationFailure(const char* patchExpression)
    {
        makeSolveFixture();
        EXPECT_EQ(pythonSolve(patchExpression), -7);
        EXPECT_EQ(getObject()->getLastSolverStatus(), -7);
        getObject()->updateSolveStatus();
        EXPECT_EQ(getObject()->getLastSolverStatus(), -7);
        // A subsequent successful validation must clear the failure.
        EXPECT_EQ(pythonSolve(), 0);
        EXPECT_EQ(getObject()->getLastSolverStatus(), 0);
    }

    // patch.dict(sys.modules) restores by clearing the entire module table.
    // A C++ exception during that clear leaves every later import of
    // UtilsAssembly pointing at the replacement. Swap only that one key, and
    // put the original module back from a C++ destructor.
    void expectUtilsAssemblyReplacement(const char* replacement)
    {
        makeSolveFixture();
        runChecked("import sys\n_c1_saved_utils = sys.modules.get('UtilsAssembly', None)\n");
        {
            struct RestoreUtilsModule
            {
                ~RestoreUtilsModule()
                {
                    try {
                        Base::PyGILStateLocker lock;
                        runChecked(
                            "import sys\n"
                            "if _c1_saved_utils is None:\n"
                            "    sys.modules.pop('UtilsAssembly', None)\n"
                            "else:\n"
                            "    sys.modules['UtilsAssembly'] = _c1_saved_utils\n"
                        );
                    }
                    catch (...) {
                    }
                }
            } restoreUtilsModule;
            runChecked(
                std::string("import sys\nsys.modules['UtilsAssembly'] = ") + replacement
                + "\n_c1_status = _c1_a.solve(False)\n"
            );
            EXPECT_EQ(evalLong("_c1_status"), -7);
            (void)restoreUtilsModule;
        }
        EXPECT_EQ(getObject()->getLastSolverStatus(), -7);
        getObject()->updateSolveStatus();
        EXPECT_EQ(getObject()->getLastSolverStatus(), -7);
        EXPECT_EQ(pythonSolve(), 0);
        EXPECT_EQ(getObject()->getLastSolverStatus(), 0);
    }

private:
    // TODO: use shared_ptr or something else here?
    Assembly::AssemblyObject* _assemblyObj;
    Assembly::JointGroup* _jointGroupObj;
    App::Document* _document = nullptr;
    std::string _docName;
};
}  // namespace Assembly

using Assembly::AssemblyObjectTest;

TEST_F(AssemblyObjectTest, bomMirrorObjectsAndGeneratedRows)  // NOLINT
{
    auto* doc = getDocument();
    auto* plain = doc->addObject("Part::Box", "PlainBox");
    auto* source = doc->addObject("Part::Box", "LinkedBox");
    auto* normal = freecad_cast<App::Link*>(doc->addObject("App::Link", "NormalLink"));
    auto* mirrored = freecad_cast<App::Link*>(doc->addObject("App::Link", "MirroredLink"));
    ASSERT_NE(plain, nullptr);
    ASSERT_NE(source, nullptr);
    ASSERT_NE(normal, nullptr);
    ASSERT_NE(mirrored, nullptr);
    normal->setLink(-1, source);
    mirrored->setLink(-1, source);
    mirrored->Scale.setValue(-1.0);
    getObject()->addObject(plain);
    getObject()->addObject(normal);
    getObject()->addObject(mirrored);

    auto* bom = doc->addObject<Assembly::BomObject>("BOM");
    getObject()->addObject(bom);
    bom->columnsNames.setValues(std::vector<std::string>{"Name", "Quantity"});
    EXPECT_FALSE(bom->isObjMirrored(plain));
    EXPECT_FALSE(bom->isObjMirrored(normal));
    EXPECT_TRUE(bom->isObjMirrored(mirrored));

    auto* array = freecad_cast<App::Link*>(doc->addObject("App::Link", "Array"));
    ASSERT_NE(array, nullptr);
    array->setLink(-1, source);
    array->ShowElement.setValue(true);
    array->ElementCount.setValue(1);
    doc->recompute();
    ASSERT_EQ(array->ElementList.getSize(), 1);
    auto* element = freecad_cast<App::LinkElement*>(array->ElementList.getValues()[0]);
    ASSERT_NE(element, nullptr);
    ASSERT_EQ(element->getLinkGroup(), array);
    EXPECT_FALSE(bom->isObjMirrored(element));
    element->Scale.setValue(-1.0);
    EXPECT_TRUE(bom->isObjMirrored(element));
    array->Scale.setValue(-1.0);
    EXPECT_FALSE(bom->isObjMirrored(element));

    bom->generateBOM();
    EXPECT_EQ(bom->getText(1, 0), "PlainBox");
    EXPECT_EQ(bom->getText(2, 0), "LinkedBox");
    EXPECT_EQ(bom->getText(3, 0), "LinkedBox (mirrored)");
    EXPECT_EQ(bom->getText(4, 0), "");
    EXPECT_EQ(bom->getText(1, 1), "1");
    EXPECT_EQ(bom->getText(2, 1), "1");
    EXPECT_EQ(bom->getText(3, 1), "1");
}

TEST_F(AssemblyObjectTest, extractionBindingTranslatesPropertyListException)  // NOLINT
{
    Base::PyGILStateLocker lock;
    auto* owner = new ThrowingPropertyList;
    ASSERT_TRUE(getDocument()->addObject(owner, "ThrowingOwner"));
    Py::Object module(PyImport_ImportModule("AssemblyApp"), true);
    Py::Object callable(PyObject_GetAttrString(module.ptr(), "_extractionReferences"), true);
    ASSERT_TRUE(PyCFunction_Check(callable.ptr()));
    Py::Object wrapper(owner->getPyObject(), true);
    Py::Object owners(PyList_New(0), true);
    ASSERT_EQ(PyList_Append(owners.ptr(), wrapper.ptr()), 0);
    Py::Object pairs(PyList_New(0), true);
    Py::Object args(PyTuple_Pack(2, owners.ptr(), pairs.ptr()), true);
    ASSERT_NE(args.ptr(), nullptr);

    PyObject* result = nullptr;
    bool escaped = false;
    {
        struct ResetThrow
        {
            ThrowingPropertyList* owner;
            ~ResetThrow() { owner->shouldThrow = false; }
        } reset {owner};
        owner->shouldThrow = true;
        try {
            result = PyCFunction_GET_FUNCTION(callable.ptr())(
                PyCFunction_GET_SELF(callable.ptr()), args.ptr());
        }
        catch (...) {
            escaped = true;
        }
    }
    EXPECT_FALSE(escaped) << "C++ exception escaped the registered binding";
    EXPECT_EQ(result, nullptr);
    Py_XDECREF(result);
    EXPECT_TRUE(PyErr_ExceptionMatches(PyExc_RuntimeError));
    PyObject *type = nullptr, *value = nullptr, *traceback = nullptr;
    PyErr_Fetch(&type, &value, &traceback);
    if (value) {
        PyObject* message = PyObject_Str(value);
        ASSERT_NE(message, nullptr);
        EXPECT_STREQ(PyUnicode_AsUTF8(message), "property list failure");
        Py_DECREF(message);
    }
    else {
        ADD_FAILURE() << "No Python exception value";
    }
    Py_XDECREF(type);
    Py_XDECREF(value);
    Py_XDECREF(traceback);
}

TEST_F(AssemblyObjectTest, pythonBoundaryTranslatesExceptions)  // NOLINT
{
    Base::PyGILStateLocker lock;
    const auto check = [](const std::function<void()>& operation,
                          PyObject* expectedType,
                          const char* expectedMessage,
                          PyObject* expectedValue = nullptr) {
        PyObject* result = nullptr;
        bool escaped = false;
        try {
            result = Assembly::detail::pythonBoundary([&]() -> PyObject* {
                operation();
                Py_RETURN_NONE;
            });
        }
        catch (...) {
            escaped = true;
        }
        EXPECT_FALSE(escaped);
        EXPECT_EQ(result, nullptr);
        Py_XDECREF(result);
        EXPECT_TRUE(PyErr_ExceptionMatches(expectedType));
        PyObject *type = nullptr, *value = nullptr, *traceback = nullptr;
        PyErr_Fetch(&type, &value, &traceback);
        if (expectedValue) {
            EXPECT_EQ(value, expectedValue);
        }
        if (value) {
            PyObject* message = PyObject_Str(value);
            if (message) {
                EXPECT_STREQ(PyUnicode_AsUTF8(message), expectedMessage);
                Py_DECREF(message);
            }
            else {
                ADD_FAILURE() << "Could not stringify Python exception";
                PyErr_Clear();
            }
        }
        else {
            ADD_FAILURE() << "No Python exception value";
        }
        Py_XDECREF(type);
        Py_XDECREF(value);
        Py_XDECREF(traceback);
    };

    check([] { throw Base::ValueError("base error"); }, PyExc_ValueError, "base error");
    PyObject* preserved = PyObject_CallFunction(PyExc_ValueError, "s", "preserved Python error");
    ASSERT_NE(preserved, nullptr);
    check([preserved] {
        PyErr_SetObject(PyExc_ValueError, preserved);
        throw Py::Exception();
    }, PyExc_ValueError, "preserved Python error", preserved);
    Py_DECREF(preserved);
    PyObject* interrupt = PyObject_CallFunction(PyExc_KeyboardInterrupt, "s", "interrupted");
    ASSERT_NE(interrupt, nullptr);
    check([interrupt] {
        PyErr_SetObject(PyExc_KeyboardInterrupt, interrupt);
        throw Py::BaseException();
    }, PyExc_KeyboardInterrupt, "interrupted", interrupt);
    Py_DECREF(interrupt);
    check([] { throw std::runtime_error("standard error"); }, PyExc_RuntimeError, "standard error");
    check([] { throw 1; }, PyExc_RuntimeError, "Unknown C++ exception in Assembly binding");
}

TEST_F(AssemblyObjectTest, createAssemblyObject)  // NOLINT
{
    // Arrange

    // Act

    // Assert
}

TEST_F(AssemblyObjectTest, unsolvedStatusRefreshIsObservational)  // NOLINT
{
    auto prefs = App::GetApplication().GetParameterGroupByPath(
        "User parameter:BaseApp/Preferences/Mod/Assembly"
    );
    const bool previous = prefs->GetBool("SolveOnRecompute", true);
    prefs->SetBool("SolveOnRecompute", false);
    makeSolveFixture();
    prefs->SetBool("SolveOnRecompute", previous);
    // Group changes used to solve implicitly during fixture creation. Start the
    // refresh with no system even on that implementation.
    discardSolverSystem();
    runChecked(
        "import os, tempfile\n"
        "_c1_lid.Placement.Base = App.Vector(30, 0, 0)\n"
        "for _c3_obj in _c1_a.Document.Objects:\n"
        "    _c3_obj.purgeTouched()\n"
        "def _c3_snapshot():\n"
        "    return [(o.Name, list(o.State), "
        "{p: tuple(getattr(o, p).toMatrix().A) for p in o.PropertiesList "
        "if o.getTypeIdOfProperty(p) == 'App::PropertyPlacement'}) "
        "for o in _c1_a.Document.Objects]\n"
        "_c3_path = os.path.join(tempfile.mkdtemp(), 'status.FCStd')\n"
        "_c1_a.Document.saveAs(_c3_path)\n"
    );
    EXPECT_FALSE(hasSolverSystem());
    EXPECT_FALSE(getObject()->hasSolveResult());
    EXPECT_FALSE(getDocument()->hasPendingFileChanges());
    EXPECT_FALSE(getDocument()->isTouched());
    int updates = 0;
    auto connection = getObject()->signalSolverUpdate.connect([&updates]() { ++updates; });
    for (const bool touched : {false, true}) {
        if (touched) {
            getDocument()->getObject("Lid")->touch();
        }
        const auto fileState = getDocument()->getFileChangeState();
        const auto fileChanges = getDocument()->getPendingFileChanges();
        const bool documentTouched = getDocument()->isTouched();
        std::vector<std::pair<App::Property*, unsigned long>> propertyStatuses;
        for (auto* object : getDocument()->getObjects()) {
            std::vector<App::Property*> properties;
            object->getPropertyList(properties);
            for (auto* property : properties) {
                propertyStatuses.emplace_back(property, property->getStatus());
            }
        }
        runChecked("_c3_before = _c3_snapshot()");
        // Exercise the public Python refresh entry point as well as its C++ signal.
        runChecked("_c1_a.updateSolveStatus()");
        Base::PyGILStateLocker lock;
        EXPECT_TRUE(evalTrue("_c3_snapshot() == _c3_before"));
        EXPECT_EQ(getDocument()->getFileChangeState(), fileState);
        EXPECT_EQ(getDocument()->getPendingFileChanges().getFlags(), fileChanges.getFlags());
        EXPECT_EQ(getDocument()->isTouched(), documentTouched);
        for (const auto& [property, status] : propertyStatuses) {
            EXPECT_EQ(property->getStatus(), status) << property->getName();
        }
        EXPECT_FALSE(hasSolverSystem());
        EXPECT_EQ(getObject()->getLastDoF(), -1);  // Unknown until an explicit solve.
    }
    EXPECT_EQ(updates, 2);
    connection.disconnect();
    runChecked("os.remove(_c3_path)\nos.rmdir(os.path.dirname(_c3_path))");
}

TEST_F(AssemblyObjectTest, statusRefreshPreservesLastExplicitSolve)  // NOLINT
{
    makeSolveFixture();
    ASSERT_EQ(pythonSolve(), 0);
    EXPECT_EQ(getObject()->getLastDoF(), 0);
    EXPECT_FALSE(getObject()->getLastHasConflicts());
    const auto redundant = getObject()->getLastRedundant();
    // Changing membership must not reinterpret the old solve using the new model.
    runChecked("_c1_a.newObject('Part::Box', 'UnsolvedPart')");
    getObject()->updateSolveStatus();
    EXPECT_EQ(getObject()->getLastDoF(), 0);
    EXPECT_EQ(getObject()->getLastSolverStatus(), 0);
    EXPECT_FALSE(getObject()->getLastHasConflicts());
    EXPECT_EQ(getObject()->getLastRedundant(), redundant);
    ASSERT_EQ(pythonSolve(), 0);
    EXPECT_EQ(getObject()->getLastDoF(), 6);
}

TEST_F(AssemblyObjectTest, conflictingSolveAgreesWithStoredStatus)  // NOLINT
{
    makeSolveFixture(true);
    EXPECT_EQ(pythonSolve(), -3);
    EXPECT_EQ(getObject()->getLastSolverStatus(), -3);
    const int dof = getObject()->getLastDoF();
    const auto redundant = getObject()->getLastRedundant();
    runChecked("_c1_a.newObject('Part::Box', 'UnsolvedPart')");
    getObject()->updateSolveStatus();
    EXPECT_EQ(getObject()->getLastSolverStatus(), -3);
    EXPECT_TRUE(getObject()->getLastHasConflicts());
    EXPECT_EQ(getObject()->getLastDoF(), dof);
    EXPECT_EQ(getObject()->getLastRedundant(), redundant);
}

TEST_F(AssemblyObjectTest, rejectedSolveCachesFailureAfterRestoringPlacements)  // NOLINT
{
    makeSolveFixture();
    ASSERT_EQ(pythonSolve(), 0);
    ASSERT_EQ(getObject()->getLastDoF(), 0);
    runChecked("_c1_lid.Placement.Base = App.Vector(30, 0, 0)");
    auto* lid = getDocument()->getObject("Lid");
    const auto original = lid->getPlacementProperty()->getValue();
    int updates = 0;
    auto connection = getObject()->signalSolverUpdate.connect([&]() {
        ++updates;
        EXPECT_TRUE(lid->getPlacementProperty()->getValue().isSame(original));
        EXPECT_TRUE(getObject()->hasSolveResult());
        EXPECT_EQ(getObject()->getLastSolverStatus(), -7);
        EXPECT_EQ(getObject()->getLastDoF(), -1);
        EXPECT_TRUE(getObject()->getLastRedundant().empty());
    });
    EXPECT_EQ(pythonSolve("patch('UtilsAssembly.violatedJointLabels', return_value=None)"), -7);
    EXPECT_TRUE(hasSolverSystem());  // The rejected candidate has a solved system.
    getObject()->updateSolveStatus();
    EXPECT_EQ(updates, 2);
    connection.disconnect();
    ASSERT_EQ(pythonSolve(), 0);
    EXPECT_EQ(getObject()->getLastDoF(), 0);
}

TEST_F(AssemblyObjectTest, conflictingExecuteReportsFailure)  // NOLINT
{
    makeSolveFixture(true);
    auto prefs = App::GetApplication().GetParameterGroupByPath(
        "User parameter:BaseApp/Preferences/Mod/Assembly"
    );
    const bool previous = prefs->GetBool("SolveOnRecompute", true);
    prefs->SetBool("SolveOnRecompute", true);
    auto* result = getObject()->execute();
    EXPECT_NE(result, App::DocumentObject::StdReturn);
    if (result != App::DocumentObject::StdReturn) {
        EXPECT_FALSE(result->Why.empty());
        delete result;
    }
    EXPECT_EQ(getObject()->getLastSolverStatus(), -3);
    prefs->SetBool("SolveOnRecompute", false);
    EXPECT_EQ(getObject()->execute(), App::DocumentObject::StdReturn);
    EXPECT_EQ(getObject()->getLastSolverStatus(), -3);
    prefs->SetBool("SolveOnRecompute", previous);
}

TEST_F(AssemblyObjectTest, validatorImportFailureIsFailure)  // NOLINT
{
    expectUtilsAssemblyReplacement("None");
}

TEST_F(AssemblyObjectTest, validatorCallFailureIsFailure)  // NOLINT
{
    expectValidationFailure(
        "patch('UtilsAssembly.violatedJointLabels', "
        "side_effect=RuntimeError('C1 validator error'))"
    );
}

TEST_F(AssemblyObjectTest, validatorMissingFunctionIsFailure)  // NOLINT
{
    expectUtilsAssemblyReplacement("__import__('types').ModuleType('UtilsAssembly')");
}

TEST_F(AssemblyObjectTest, validatorNonCallableIsFailure)  // NOLINT
{
    expectValidationFailure("patch('UtilsAssembly.violatedJointLabels', new=None)");
}

TEST_F(AssemblyObjectTest, validatorNonListIsFailure)  // NOLINT
{
    for (const char* value : {"None", "()", "{}", "False", "'invalid'"}) {
        SCOPED_TRACE(value);
        const std::string patchExpression =
            std::string("patch('UtilsAssembly.violatedJointLabels', return_value=") + value + ")";
        expectValidationFailure(patchExpression.c_str());
    }
}

TEST_F(AssemblyObjectTest, validatorWithoutAssemblyWrapperIsFailure)  // NOLINT
{
    auto* assembly = new AssemblyWithPyObject;
    getDocument()->addObject(assembly, "FailingWrapper");
    useAssembly(assembly);
    makeSolveFixture();

    int calls = 0;
    const auto expectFailure = [&](std::function<PyObject*()> pyObject) {
        calls = 0;
        assembly->pyObject = std::move(pyObject);
        EXPECT_EQ(assembly->solve(), Assembly::SolveResult::ValidationFailed);
        assembly->pyObject = nullptr;
        EXPECT_EQ(calls, 1);
        EXPECT_EQ(assembly->getLastSolverStatus(), -7);
        Base::PyGILStateLocker lock;
        EXPECT_EQ(PyErr_Occurred(), nullptr) << "the Python error must be consumed";
    };
    expectFailure([&]() -> PyObject* {
        ++calls;
        PyErr_SetString(PyExc_RuntimeError, "no wrapper");
        return nullptr;
    });
    expectFailure([&]() -> PyObject* {
        ++calls;
        throw Base::RuntimeError("no wrapper");
    });
    expectFailure([&]() -> PyObject* {
        ++calls;
        throw Py::RuntimeError("no wrapper");
    });
    EXPECT_EQ(assembly->solve(), Assembly::SolveResult::Success);
}

TEST_F(AssemblyObjectTest, placementObserverExceptionsRejectSolve)  // NOLINT
{
    makeSolveFixture();
    ASSERT_EQ(getObject()->solve(), Assembly::SolveResult::Success);
    auto* lid = getDocument()->getObject("Lid");
    const Base::Placement original(Base::Vector3d(30, 0, 0), Base::Rotation());

    const auto expectFailure = [&](const std::function<void()>& raise) {
        lid->getPlacementProperty()->setValue(original);
        bool notified = false;
        auto connection = getDocument()->signalChangedObject.connect(
            [&](const App::DocumentObject& object, const App::Property& property) {
                // Only the tentative placement fails; the rollback must get through.
                if (!notified && &object == lid && &property == lid->getPlacementProperty()) {
                    notified = true;
                    raise();
                }
            }
        );
        EXPECT_EQ(getObject()->solve(), Assembly::SolveResult::SolverFailure);
        connection.disconnect();
        EXPECT_TRUE(notified);
        EXPECT_EQ(getObject()->getLastSolverStatus(), -1);
        EXPECT_TRUE(lid->getPlacementProperty()->getValue().isSame(original));
    };
    expectFailure([] { throw Base::RuntimeError("placement observer failure"); });
    expectFailure([] { throw std::runtime_error("placement observer failure"); });
    expectFailure([] {
        Base::PyGILStateLocker lock;
        throw Py::RuntimeError("placement observer failure");
    });
    expectFailure([] { throw 1; });
    {
        Base::PyGILStateLocker lock;
        EXPECT_EQ(PyErr_Occurred(), nullptr) << "the Python error must be consumed";
    }
    EXPECT_EQ(getObject()->solve(), Assembly::SolveResult::Success);
}

TEST_F(AssemblyObjectTest, rejectedDragPreservesPlacementsAndTouchedState)  // NOLINT
{
    makeSolveFixture();
    auto* base = getDocument()->getObject("Base");
    ASSERT_NE(base, nullptr);
    getObject()->preDrag({base});
    // The drag input is already applied by the caller. The grounded solver body
    // still holds its original position, so this step must be rejected.
    base->getPlacementProperty()->setValue(
        Base::Placement(Base::Vector3d(43, 17, 9), Base::Rotation())
    );
    ASSERT_FALSE(getObject()->validateNewPlacements());
    std::vector<std::pair<App::Property*, unsigned long>> propertyStatuses;
    for (auto* object : getDocument()->getObjects()) {
        std::vector<App::Property*> properties;
        object->getPropertyList(properties);
        for (auto* property : properties) {
            propertyStatuses.emplace_back(property, property->getStatus());
        }
    }
    runChecked(
        "def _c2_snapshot():\n"
        "    return [(o.Name, list(o.State), "
        "{p: tuple(getattr(o, p).toMatrix().A) for p in o.PropertiesList "
        "if o.getTypeIdOfProperty(p) == 'App::PropertyPlacement'}) "
        "for o in _c1_a.Document.Objects]\n"
        "_c2_before = _c2_snapshot()\n"
    );
    getObject()->doDragStep();
    for (const auto& [property, status] : propertyStatuses) {
        EXPECT_EQ(property->getStatus(), status) << property->getName();
    }
    Base::PyGILStateLocker lock;
    EXPECT_TRUE(evalTrue("_c2_snapshot() == _c2_before"));
}

TEST_F(AssemblyObjectTest, recomputeAppliesSolverWritesToMemberPlacements)  // NOLINT
{
    // AssemblyObject::execute() runs solve(), and the whole product of a solve
    // lands on objects *other* than the assembly: ensureIdentityPlacements()
    // normalises member link groups and setNewPlacements() moves every jointed
    // part. The isolated recompute worker publishes only the recomputed
    // target's own declared outputs, so a solve that runs in the detached
    // process converges and is then discarded, leaving the parts exactly where
    // they were -- silently, because the assembly still settles.
    //
    // ensureIdentityPlacements() forcing a displaced member link group back to
    // identity is the observable: it reaches the caller only if the solve ran
    // where its writes could be kept.

    // Arrange
    // Supply a grounded, satisfiable assembly so the regression also exercises
    // successful solver writes alongside the tracked group normalisation.
    makeSolveFixture();
    ASSERT_EQ(pythonSolve(), 0);
    auto* assembly = getObject();
    ASSERT_NE(assembly, nullptr);
    auto* document = getDocument();
    ASSERT_NE(document, nullptr);

    // A link group needs something to link to: with ElementCount set but no
    // LinkedObject the link itself fails to recompute and never reaches the
    // solver.
    auto* linked = document->addObject<App::FeatureTest>("Linked");
    ASSERT_NE(linked, nullptr);
    document->recompute();

    auto* group = document->addObject<App::Link>("LinkGroup");
    ASSERT_NE(group, nullptr);
    group->LinkedObject.setValue(linked);
    group->ElementCount.setValue(1);
    ASSERT_TRUE(group->isLinkGroup());
    assembly->addObject(group);
    document->recompute();
    ASSERT_FALSE(assembly->isError()) << "assembly setup did not recompute cleanly";
    ASSERT_FALSE(group->isError()) << "link group setup did not recompute cleanly";

    // App::Link inherits getPlacementProperty() from both LinkBaseExtension
    // and DocumentObject. ensureIdentityPlacements() reaches it through a
    // DocumentObject*, so resolve the same overload here.
    App::DocumentObject* groupObject = group;
    auto* placement = groupObject->getPlacementProperty();
    ASSERT_NE(placement, nullptr);
    placement->setValue(Base::Placement(Base::Vector3d(10, 20, 30), Base::Rotation()));
    ASSERT_FALSE(placement->getValue().isIdentity());
    // Settle the member so the recompute is driven by the assembly itself.
    group->purgeTouched();
    assembly->touch();
    ASSERT_TRUE(assembly->isTouched());

    // Act
    document->recompute();

    // Assert
    EXPECT_TRUE(placement->getValue().isIdentity())
        << "the assembly settled without its solve reaching the caller: the solve ran "
           "in the worker and its writes to member placements were discarded";
    EXPECT_FALSE(assembly->isTouched());
}

TEST_F(AssemblyObjectTest, failedDragPreparationDoesNotRunStep)  // NOLINT
{
    makeDragFixture();
    auto* lid = getDocument()->getObject("Lid");
    const auto original = lid->getPlacementProperty()->getValue();
    runChecked(
        "_c2_bad = patch('UtilsAssembly.violatedJointLabels', return_value=None)\n"
        "_c2_bad.start()\n"
    );
    getObject()->preDrag({lid});
    runChecked("_c2_bad.stop()");
    ASSERT_EQ(getObject()->getLastSolverStatus(), -7);
    lid->getPlacementProperty()->setValue(
        Base::Placement(Base::Vector3d(0, 0, 12), Base::Rotation())
    );
    runChecked(
        "_c2_redraw_patch = patch('JointObject.Joint.redrawJointPlacements')\n"
        "_c2_redraw = _c2_redraw_patch.start()\n"
    );
    getObject()->doDragStep();
    runChecked("_c2_redraw_patch.stop()");
    Base::PyGILStateLocker lock;
    EXPECT_EQ(evalLong("_c2_redraw.call_count"), 0);
    getObject()->postDrag();
    EXPECT_TRUE(lid->getPlacementProperty()->getValue().isSame(original));
}

TEST_F(AssemblyObjectTest, dragCompletionRejectsViolatedRelations)  // NOLINT
{
    makeDragFixture();
    auto* lid = getDocument()->getObject("Lid");
    const auto original = lid->getPlacementProperty()->getValue();
    getObject()->preDrag({lid});
    ASSERT_EQ(getObject()->getLastSolverStatus(), 0);
    lid->getPlacementProperty()->setValue(
        Base::Placement(Base::Vector3d(0, 0, 12), Base::Rotation())
    );
    getObject()->doDragStep();
    ASSERT_FALSE(lid->getPlacementProperty()->getValue().isSame(original));
    runChecked(
        "_c2_bad = patch('UtilsAssembly.violatedJointLabels', return_value=['joint'])\n"
        "_c2_validator = _c2_bad.start()\n"
    );
    getObject()->postDrag();
    runChecked("_c2_bad.stop()");
    EXPECT_EQ(getObject()->getLastSolverStatus(), -3);
    EXPECT_TRUE(getObject()->hasSolveResult());
    EXPECT_TRUE(getObject()->getLastHasConflicts());
    EXPECT_EQ(getObject()->getLastDoF(), -1);
    getObject()->updateSolveStatus();
    EXPECT_TRUE(getObject()->getLastHasConflicts());
    EXPECT_TRUE(lid->getPlacementProperty()->getValue().isSame(original))
        << "position delta: "
        << (lid->getPlacementProperty()->getValue().getPosition() - original.getPosition()).Length()
        << "; rotation restored: "
        << lid->getPlacementProperty()->getValue().getRotation().isSame(original.getRotation());
    Base::PyGILStateLocker lock;
    EXPECT_EQ(evalLong("_c2_validator.call_count"), 1);
}

TEST_F(AssemblyObjectTest, dragStepsOnlyGuardSolverObjects)  // NOLINT
{
    makeDragFixture();
    auto* lid = getDocument()->getObject("Lid");
    auto* follower = getDocument()->getObject("Follower");
    auto* unrelated = getDocument()->addObject<App::FeatureTest>("Unrelated");
    getObject()->preDrag({lid});
    int inspected = 0;
    auto connection = getDocument()->signalBeforeChangeObject.connect(
        [&](const App::DocumentObject& object, const App::Property& property) {
            if (&object == follower && &property == follower->getPlacementProperty()) {
                ++inspected;
                EXPECT_FALSE(unrelated->testStatus(App::ObjectStatus::NoTouch));
            }
        }
    );
    // Moving the driver writes the bundled follower. Inspect both the first
    // snapshot and its reuse on the next step.
    for (int step = 1; step <= 2; ++step) {
        lid->getPlacementProperty()->setValue(
            Base::Placement(Base::Vector3d(0, 0, step), Base::Rotation())
        );
        inspected = 0;
        getObject()->doDragStep();
        EXPECT_GT(inspected, 0);
    }
    connection.disconnect();
    getObject()->postDrag();
}

TEST_F(AssemblyObjectTest, dragPlacementCallbackDefersNestedSolve)  // NOLINT
{
    makeDragFixture();
    auto* lid = getDocument()->getObject("Lid");
    auto* follower = getDocument()->getObject("Follower");
    getObject()->preDrag({lid});
    const auto solverPart = getObject()->getMbDPart(lid);
    lid->getPlacementProperty()->setValue(
        Base::Placement(Base::Vector3d(0, 0, 12), Base::Rotation())
    );
    bool requested = false;
    auto connection = getDocument()->signalBeforeChangeObject.connect(
        [&](const App::DocumentObject& object, const App::Property& property) {
            if (&object == follower && &property == follower->getPlacementProperty() && !requested) {
                requested = true;
                getObject()->solve();
            }
        }
    );
    getObject()->doDragStep();
    connection.disconnect();
    EXPECT_TRUE(requested);
    EXPECT_EQ(getObject()->getMbDPart(lid), solverPart);
    EXPECT_TRUE(getObject()->isTouched());
    getObject()->postDrag();
    EXPECT_TRUE(getObject()->isTouched());
    getObject()->purgeTouched();
    EXPECT_EQ(getObject()->mustExecute(), 1);
    EXPECT_EQ(getObject()->solve(), Assembly::SolveResult::Success);
    getObject()->purgeTouched();
    EXPECT_EQ(getObject()->mustExecute(), 0);
}

TEST_F(AssemblyObjectTest, dragCompletionRejectsValidatorFailure)  // NOLINT
{
    makeDragFixture();
    auto* lid = getDocument()->getObject("Lid");
    const auto original = lid->getPlacementProperty()->getValue();
    getObject()->preDrag({lid});
    lid->getPlacementProperty()->setValue(
        Base::Placement(Base::Vector3d(0, 0, 12), Base::Rotation())
    );
    getObject()->doDragStep();
    runChecked(
        "_c2_bad = patch('UtilsAssembly.violatedJointLabels', "
        "side_effect=RuntimeError('drag validation'))\n"
        "_c2_bad.start()\n"
    );
    getObject()->postDrag();
    runChecked("_c2_bad.stop()");
    EXPECT_EQ(getObject()->getLastSolverStatus(), -7);
    EXPECT_TRUE(lid->getPlacementProperty()->getValue().isSame(original))
        << "position delta: "
        << (lid->getPlacementProperty()->getValue().getPosition() - original.getPosition()).Length()
        << "; rotation restored: "
        << lid->getPlacementProperty()->getValue().getRotation().isSame(original.getRotation());
}

TEST_F(AssemblyObjectTest, dragCompletionValidatesOnce)  // NOLINT
{
    makeDragFixture();
    auto* lid = getDocument()->getObject("Lid");
    getObject()->preDrag({lid});
    runChecked(
        "_c2_check_patch = patch('UtilsAssembly.violatedJointLabels', return_value=[])\n"
        "_c2_check = _c2_check_patch.start()\n"
    );
    for (int step = 1; step <= 2; ++step) {
        lid->getPlacementProperty()->setValue(
            Base::Placement(Base::Vector3d(0, 0, step), Base::Rotation())
        );
        getObject()->doDragStep();
    }
    {
        Base::PyGILStateLocker lock;
        EXPECT_EQ(evalLong("_c2_check.call_count"), 0);
    }
    getObject()->postDrag();
    runChecked("_c2_check_patch.stop()");
    Base::PyGILStateLocker lock;
    EXPECT_EQ(evalLong("_c2_check.call_count"), 1);
    EXPECT_EQ(getObject()->getLastSolverStatus(), 0);
    EXPECT_NEAR(lid->getPlacementProperty()->getValue().getPosition().z, 2, 1e-6);
}

TEST_F(AssemblyObjectTest, geometryExceptionRejectsSolvePreparation)  // NOLINT
{
    makeSolveFixture();
    runChecked(
        "import Part\n"
        "with patch('JointObject.solveIfAllowed'):\n"
        "    _c1_joint.JointType = 'Distance'\n"
        "    _c1_joint.Detach1 = _c1_joint.Detach2 = True\n"
        "    _c1_lid.Shape = Part.Shape()\n"
    );
    EXPECT_EQ(getObject()->solve(), Assembly::SolveResult::SolverFailure);
    EXPECT_EQ(getObject()->getLastSolverStatus(), -1);
    EXPECT_EQ(getObject()->getLastDoF(), -1);
}

TEST_F(AssemblyObjectTest, geometryExceptionRejectsIslandDragPreparation)  // NOLINT
{
    makeSolveFixture();
    runChecked(
        "import Part\n"
        "with patch('JointObject.solveIfAllowed'):\n"
        "    _c1_base.setEditorMode('Placement', 0)\n"
        "    _c1_joint.JointType = 'Distance'\n"
        "    _c1_joint.Detach1 = _c1_joint.Detach2 = True\n"
        "    _c1_lid.Shape = Part.Shape()\n"
    );
    auto* lid = getDocument()->getObject("Lid");
    EXPECT_EQ(getObject()->preDrag({lid}), Assembly::SolveResult::SolverFailure);
    EXPECT_EQ(getObject()->getLastSolverStatus(), -1);
    EXPECT_FALSE(hasSolverSystem());
    getObject()->doDragStep();
    EXPECT_EQ(getObject()->postDrag(), Assembly::SolveResult::SolverFailure);
}

TEST_F(AssemblyObjectTest, rejectedDragRestoresPreparationReferencesAndFlags)  // NOLINT
{
    makeSolveFixture();
    runChecked(
        "import JointObject\n"
        "with patch('JointObject.solveIfAllowed'):\n"
        "    _c1_joint.JointType = 'Slider'\n"
        "    _c1_joint.Detach1 = _c1_joint.Detach2 = True\n"
        "    _c1_joint.Placement1 = _c1_joint.Placement2 = App.Placement()\n"
        "    _j117_screw = _c1_a.Document.getObject('jointGroupTest').newObject('App::FeaturePython', 'Screw')\n"
        "    JointObject.Joint(_j117_screw, JointObject.JointTypes.index('Screw'))\n"
        "    _j117_screw.Detach1 = _j117_screw.Detach2 = True\n"
        "    _j117_screw.Reference1 = (_c1_lid, ['Face1'])\n"
        "    _j117_screw.Reference2 = (_c1_base, ['Face1'])\n"
        "    _j117_screw.Distance = 10\n"
        "_j117_refs = (_j117_screw.Reference1, _j117_screw.Reference2)\n"
        "for o in _c1_a.Document.Objects: o.purgeTouched()\n"
    );
    std::vector<std::pair<App::Property*, unsigned long>> flags;
    std::vector<std::pair<App::DocumentObject*, unsigned long>> objectFlags;
    for (auto* object : getDocument()->getObjects()) {
        objectFlags.emplace_back(object, object->getStatus());
        std::vector<App::Property*> properties;
        object->getPropertyList(properties);
        for (auto* property : properties) {
            flags.emplace_back(property, property->getStatus());
        }
    }
    auto* lid = getDocument()->getObject("Lid");
    const auto original = lid->getPlacementProperty()->getValue();
    getDocument()->openTransaction("Move part");
    runChecked(
        "_j117_validator = patch('UtilsAssembly.violatedJointLabels', return_value=[])\n"
        "_j117_validator.start()\n"
    );
    EXPECT_EQ(getObject()->preDrag({lid}), Assembly::SolveResult::Success);
    EXPECT_TRUE(getDocument()->hasPendingTransaction());
    runChecked("_j117_validator.stop()");
    {
        Base::PyGILStateLocker lock;
        EXPECT_TRUE(evalTrue(
            "(_j117_screw.Reference1, _j117_screw.Reference2) == _j117_refs[::-1]"
        )) << "preparation must actually swap the references";
    }
    lid->getPlacementProperty()->setValue(
        Base::Placement(Base::Vector3d(0, 0, 12), Base::Rotation())
    );
    runChecked(
        "_j117_validator = patch('UtilsAssembly.violatedJointLabels', return_value=None)\n"
        "_j117_validator.start()\n"
    );
    EXPECT_EQ(getObject()->postDrag(), Assembly::SolveResult::ValidationFailed);
    runChecked("_j117_validator.stop()");
    {
        Base::PyGILStateLocker lock;
        EXPECT_TRUE(evalTrue(
            "(_j117_screw.Reference1, _j117_screw.Reference2) == _j117_refs"
        )) << "native rejection must restore references before transaction abort";
    }
    EXPECT_TRUE(lid->getPlacementProperty()->getValue().isSame(original));
    getDocument()->abortTransaction();
    EXPECT_FALSE(getDocument()->hasPendingTransaction());
    getObject()->finishDrag();
    Base::PyGILStateLocker lock;
    EXPECT_TRUE(evalTrue(
        "(_j117_screw.Reference1, _j117_screw.Reference2) == _j117_refs"
    ));
    EXPECT_TRUE(lid->getPlacementProperty()->getValue().isSame(original));
    for (const auto& [property, status] : flags) {
        EXPECT_EQ(property->getStatus(), status) << property->getFullName();
    }
    for (const auto& [object, status] : objectFlags) {
        EXPECT_EQ(object->getStatus(), status) << object->getNameInDocument();
    }
}

TEST_F(AssemblyObjectTest, contradictoryUngroundedDragIslandIsRejected)  // NOLINT
{
    makeSolveFixture(true);
    runChecked("_c1_base.setEditorMode('Placement', 0)");
    auto* lid = getDocument()->getObject("Lid");
    const auto original = lid->getPlacementProperty()->getValue();
    EXPECT_EQ(getObject()->preDrag({lid}), Assembly::SolveResult::RelationsViolated);
    EXPECT_EQ(getObject()->postDrag(), Assembly::SolveResult::RelationsViolated);
    EXPECT_TRUE(lid->getPlacementProperty()->getValue().isSame(original));
    EXPECT_EQ(getObject()->getLastSolverStatus(), -3);
}

TEST_F(AssemblyObjectTest, ungroundedDragCompletionValidatesSeededIsland)  // NOLINT
{
    makeSolveFixture();
    runChecked("_c1_base.setEditorMode('Placement', 0)");
    auto* lid = getDocument()->getObject("Lid");
    const auto original = lid->getPlacementProperty()->getValue();
    ASSERT_EQ(getObject()->preDrag({lid}), Assembly::SolveResult::Success);
    // Leave a violated real relation at release without calling the solver step.
    lid->getPlacementProperty()->setValue(
        Base::Placement(Base::Vector3d(43, 17, 9), Base::Rotation())
    );
    EXPECT_EQ(getObject()->postDrag(), Assembly::SolveResult::RelationsViolated);
    EXPECT_TRUE(lid->getPlacementProperty()->getValue().isSame(original));
}

TEST_F(AssemblyObjectTest, rejectedSolveRestoresHiddenDependentFlags)  // NOLINT
{
    makeSolveFixture();
    ASSERT_EQ(pythonSolve(), 0);
    runChecked(
        "_c1_lid.Placement.Base = App.Vector(30, 0, 0)\n"
        "_j117_dependent = _c1_a.Document.addObject('App::FeaturePython', 'Dependent')\n"
        "_j117_dependent.addProperty('App::PropertyFloat', 'X')\n"
        "_j117_dependent.setExpression('X', 'hiddenref(Lid.Placement.Base.x)')\n"
        "_j117_dependent.recompute()\n"
        "for o in _c1_a.Document.Objects: o.purgeTouched()\n"
    );
    auto* dependent = getDocument()->getObject("Dependent");
    auto* value = dependent->getPropertyByName<App::PropertyFloat>("X");
    ASSERT_NE(value, nullptr);
    const auto before = value->getValue();
    ASSERT_DOUBLE_EQ(before, 30);
    const auto objectStatus = dependent->getStatus();
    std::vector<std::pair<App::Property*, unsigned long>> flags;
    std::vector<App::Property*> properties;
    dependent->getPropertyList(properties);
    for (auto* property : properties) {
        flags.emplace_back(property, property->getStatus());
    }
    bool bindingChanged = false;
    auto connection = getDocument()->signalChangedObject.connect(
        [&](const App::DocumentObject& object, const App::Property& property) {
            if (&object == dependent && &property == value) {
                bindingChanged = true;
            }
        }
    );
    EXPECT_EQ(pythonSolve("patch('UtilsAssembly.violatedJointLabels', return_value=None)"), -7);
    connection.disconnect();
    EXPECT_TRUE(bindingChanged) << "the hidden binding must observe the tentative placement";
    EXPECT_DOUBLE_EQ(value->getValue(), before);
    EXPECT_EQ(dependent->getStatus(), objectStatus);
    for (const auto& [property, status] : flags) {
        EXPECT_EQ(property->getStatus(), status) << property->getName();
    }
}

TEST_F(AssemblyObjectTest, rejectedDragContainsRollbackObserverExceptions)  // NOLINT
{
    makeSolveFixture();
    auto* lid = getDocument()->getObject("Lid");
    auto* base = getDocument()->getObject("Base");
    const auto lidPlacement = lid->getPlacementProperty()->getValue();
    const auto basePlacement = base->getPlacementProperty()->getValue();
    getObject()->saveDragState();
    lid->getPlacementProperty()->setValue(
        Base::Placement(Base::Vector3d(12, 3, 4), Base::Rotation())
    );
    base->getPlacementProperty()->setValue(
        Base::Placement(Base::Vector3d(7, 8, 9), Base::Rotation())
    );
    int notifications = 0;
    auto connection = getDocument()->signalChangedObject.connect(
        [&](const App::DocumentObject& object, const App::Property& property) {
            if ((&object == lid || &object == base)
                && &property == object.getPlacementProperty()) {
                ++notifications;
                throw std::runtime_error("rollback observer failure");
            }
        }
    );
    EXPECT_NO_THROW(getObject()->postDrag(true));
    connection.disconnect();
    EXPECT_EQ(notifications, 2) << "rollback must continue after each observer throws";
    EXPECT_TRUE(lid->getPlacementProperty()->getValue().isSame(lidPlacement));
    EXPECT_TRUE(base->getPlacementProperty()->getValue().isSame(basePlacement));
    EXPECT_NO_THROW(getObject()->finishDrag());
    // A fresh solve must remain possible after the attempt's guards are released.
    EXPECT_EQ(getObject()->solve(), Assembly::SolveResult::Success);
}

TEST_F(AssemblyObjectTest, rejectedSolveContainsDestructorRollbackExceptions)  // NOLINT
{
    makeSolveFixture();
    ASSERT_EQ(pythonSolve(), 0);
    auto* lid = getDocument()->getObject("Lid");
    const Base::Placement original(Base::Vector3d(30, 0, 0), Base::Rotation());
    lid->getPlacementProperty()->setValue(original);
    bool notified = false;
    auto connection = getDocument()->signalChangedObject.connect(
        [&](const App::DocumentObject& object, const App::Property& property) {
            if (&object == lid && &property == lid->getPlacementProperty()
                && lid->getPlacementProperty()->getValue().isSame(original)) {
                notified = true;
                throw std::runtime_error("destructor rollback observer failure");
            }
        }
    );
    EXPECT_EQ(pythonSolve("patch('UtilsAssembly.violatedJointLabels', return_value=None)"), -7);
    connection.disconnect();
    EXPECT_TRUE(notified);
    EXPECT_TRUE(lid->getPlacementProperty()->getValue().isSame(original));
    EXPECT_EQ(getObject()->solve(), Assembly::SolveResult::Success);
}

TEST_F(AssemblyObjectTest, rejectedDragSkipsDeletedJournalObject)  // NOLINT
{
    makeSolveFixture();
    runChecked(
        "_j119_dependent = _c1_a.Document.addObject('App::FeaturePython', 'DeletedDependent')\n"
        "_j119_dependent.addProperty('App::PropertyFloat', 'X')\n"
        "_j119_dependent.setExpression('X', 'hiddenref(Lid.Placement.Base.x)')\n"
    );
    auto* lid = getDocument()->getObject("Lid");
    const auto original = lid->getPlacementProperty()->getValue();
    ASSERT_EQ(getObject()->preDrag({lid}), Assembly::SolveResult::Success);
    getDocument()->removeObject("DeletedDependent");
    lid->getPlacementProperty()->setValue(
        Base::Placement(Base::Vector3d(12, 3, 4), Base::Rotation())
    );
    EXPECT_EQ(getObject()->postDrag(true), Assembly::SolveResult::SolverFailure);
    getObject()->finishDrag();
    EXPECT_TRUE(lid->getPlacementProperty()->getValue().isSame(original));
    EXPECT_EQ(getDocument()->getObject("DeletedDependent"), nullptr);
}

TEST_F(AssemblyObjectTest, rejectedDragDoesNotRestoreDeletedReferenceTarget)  // NOLINT
{
    makeSolveFixture();
    runChecked(
        "_j119_target = _c1_a.Document.addObject('App::FeaturePython', 'DeletedTarget')\n"
        "_c1_a.addProperty('App::PropertyXLinkSub', 'RollbackTarget')\n"
        "_c1_a.RollbackTarget = (_j119_target, ['Face1'])\n"
    );
    auto* lid = getDocument()->getObject("Lid");
    ASSERT_EQ(getObject()->preDrag({lid}), Assembly::SolveResult::Success);
    getDocument()->removeObject("DeletedTarget");
    auto* reference = getObject()->getPropertyByName<App::PropertyXLinkSub>("RollbackTarget");
    ASSERT_NE(reference, nullptr);
    reference->setValue(lid, {"Face1"});
    EXPECT_EQ(getObject()->postDrag(true), Assembly::SolveResult::SolverFailure);
    getObject()->finishDrag();
    EXPECT_EQ(reference->getValue(), nullptr);
    EXPECT_EQ(getDocument()->getObject("DeletedTarget"), nullptr);
}

TEST_F(AssemblyObjectTest, rejectedSolveRestoresHiddenDependentPropertyFilter)  // NOLINT
{
    makeSolveFixture();
    ASSERT_EQ(pythonSolve(), 0);
    ASSERT_TRUE(App::GetApplication().isFineGrainedRecomputeEnabled());
    runChecked(
        "_c1_lid.Placement.Base = App.Vector(30, 0, 0)\n"
        "_j119_binding = _c1_a.Document.addObject('App::FeaturePython', 'Binding')\n"
        "_j119_binding.addProperty('App::PropertyFloat', 'X')\n"
        "_j119_binding.addProperty('App::PropertyFloat', 'Y')\n"
        "_j119_binding.setExpression('X', 'hiddenref(Lid.Placement.Base.x)')\n"
        "_j119_x = _c1_a.Document.addObject('App::FeaturePython', 'ReadsX')\n"
        "_j119_x.addProperty('App::PropertyFloat', 'Value')\n"
        "_j119_x.setExpression('Value', 'Binding.X')\n"
        "_j119_y = _c1_a.Document.addObject('App::FeaturePython', 'ReadsY')\n"
        "_j119_y.addProperty('App::PropertyFloat', 'Value')\n"
        "_j119_y.setExpression('Value', 'Binding.Y')\n"
        "_j119_binding.recompute()\n"
        "_j119_x.recompute()\n"
        "_j119_y.recompute()\n"
        "for o in _c1_a.Document.Objects: o.purgeTouched()\n"
    );
    auto* binding = getDocument()->getObject("Binding");
    auto* readsX = getDocument()->getObject("ReadsX");
    auto* readsY = getDocument()->getObject("ReadsY");
    // A pre-existing dirty property must survive, while tentative X must not.
    binding->enforceRecompute("Y");
    EXPECT_EQ(pythonSolve("patch('UtilsAssembly.violatedJointLabels', return_value=None)"), -7);
    ASSERT_DOUBLE_EQ(binding->getPropertyByName<App::PropertyFloat>("X")->getValue(), 30);
    // Isolate the propagation filter from any direct expression notifications.
    readsX->purgeTouched();
    readsY->purgeTouched();
    getDocument()->settleRecomputedFeature(*binding);
    EXPECT_FALSE(readsX->isTouched()) << "rejected hidden-binding X must leave no dirty entry";
    EXPECT_TRUE(readsY->isTouched()) << "the original dirty Y entry must be preserved";
}

TEST_F(AssemblyObjectTest, groupingGroundedPartPreservesDegreesOfFreedom)
{
    auto* assembly = getObject();
    auto* part = assembly->addObject<App::Part>("Part");
    part->Placement.setReadOnly(true);
    auto* group = assembly->addObject<App::DocumentObjectGroup>("Group");

    ASSERT_EQ(assembly->solve(), Assembly::SolveResult::Success);
    ASSERT_EQ(assembly->getLastDoF(), 0);

    group->addObject(part);
    ASSERT_TRUE(group->hasObject(part));
    ASSERT_EQ(assembly->solve(), Assembly::SolveResult::Success);
    EXPECT_EQ(assembly->getLastDoF(), 0);
}

TEST_F(AssemblyObjectTest, groupedLinksToSamePartRemainIndependent)
{
    auto* assembly = getObject();
    auto* source = assembly->getDocument()->addObject<App::Part>("Source");
    auto* first = assembly->addObject<App::Link>("First");
    auto* second = assembly->addObject<App::Link>("Second");
    first->setLink(-1, source);
    second->setLink(-1, source);

    auto* group = assembly->addObject<App::DocumentObjectGroup>("Group");
    group->addObjects({first, second});
    ASSERT_EQ(group->getObjects().size(), 2U);
    ASSERT_EQ(assembly->solve(), Assembly::SolveResult::Success);
    EXPECT_EQ(assembly->getLastDoF(), 12);
}

namespace
{
class HasherMismatchObserver: public Base::ILogger
{
public:
    HasherMismatchObserver()
    {
        Base::Console().attachObserver(this);
    }

    ~HasherMismatchObserver() override
    {
        Base::Console().detachObserver(this);
    }

    const char* name() override
    {
        return "AssemblyHasherMismatchObserver";
    }

    void sendLog(
        const std::string&,
        const std::string& message,
        Base::LogStyle,
        Base::IntendedRecipient,
        Base::ContentType
    ) override
    {
        if (message.find("hasher mismatch") != std::string::npos) {
            ++mismatches;
        }
    }

    int mismatches = 0;
};
}  // namespace

TEST_F(AssemblyObjectTest, jointSnappingToExternalBody)
{
    HasherMismatchObserver observer;
    ASSERT_NO_THROW(Base::Interpreter().runString(R"PY(
import os
import tempfile
import FreeCAD as App
import Part
import Sketcher
import UtilsAssembly

with tempfile.TemporaryDirectory() as directory:
    source = App.newDocument()
    target = App.newDocument()
    try:
        body = source.addObject("PartDesign::Body", "Body")
        sketch = body.newObject("Sketcher::SketchObject", "Sketch")
        points = [App.Vector(0, 0, 0), App.Vector(2, 0, 0),
                  App.Vector(2, 3, 0), App.Vector(0, 3, 0)]
        sketch.addGeometry([Part.LineSegment(points[i], points[(i + 1) % 4])
                            for i in range(4)], False)
        pad = body.newObject("PartDesign::Pad", "Pad")
        pad.Profile = sketch
        pad.Length = 7
        source.recompute()
        source.saveAs(os.path.join(directory, "Source.FCStd"))
        source_map = body.Shape.ElementMap
        assert source_map

        assembly = target.addObject("Assembly::AssemblyObject", "Assembly")
        target.saveAs(os.path.join(directory, "Assembly.FCStd"))
        link = assembly.newObject("App::Link", "Link")
        link.LinkedObject = body
        link.Placement = App.Placement(App.Vector(10, 20, 30), App.Rotation(15, 25, 35))
        target.recompute()
        link_map = link.Shape.ElementMap
        shape = Part.getShape(body, noElementMap=True)
        assert shape.isPartner(body.Shape)
        owner_shape = UtilsAssembly.getReferenceOwnerShape([assembly, [link.Name + ".Face1"]])
        assert owner_shape is not None
        assert owner_shape.isPartner(link.Shape)

        for token in ("Face1", "Edge1", "Vertex1"):
            element = shape.getElement(token)
            point = element.Point if token == "Vertex1" else element.Vertexes[0].Point
            ref = [link, [token]]
            mouse = UtilsAssembly.getGlobalPlacement(ref).multVec(point)
            vertex = UtilsAssembly.findElementClosestVertex(ref, mouse)
            assert vertex == "Vertex1", (token, vertex)
            ref = UtilsAssembly.addVertexToReference(ref, vertex)
            placement = UtilsAssembly.findPlacement(ref)
            assert placement.Base.isEqual(point, 1e-7), (token, placement.Base, point)
            vertex_shape = Part.getShape(link, noElementMap=True).getElement(vertex)
            assert UtilsAssembly.findVertexNameInObject(vertex_shape, link) == vertex

        assert body.Shape.ElementMap == source_map
        assert link.Shape.ElementMap == link_map
    finally:
        App.closeDocument(target.Name)
        App.closeDocument(source.Name)
)PY"));
    EXPECT_EQ(observer.mismatches, 0);
}

TEST_F(AssemblyObjectTest, bomSiblingDoesNotGroupNestedPart)  // NOLINT
{
    Base::Interpreter().runStringArg(
        "import FreeCAD as App\n"
        "_bom_top = App.getDocument('%s').getObject('%s')\n"
        "_bom_doc = _bom_top.Document\n"
        "_bom_x = _bom_doc.addObject('Part::Box', 'X')\n"
        "_bom_a = _bom_top.newObject('Assembly::AssemblyObject', 'A')\n"
        "_bom_nested = _bom_a.newObject('App::Link', 'NestedX')\n"
        "_bom_nested.LinkedObject = _bom_x\n"
        "_bom_link = _bom_top.newObject('App::Link', 'TopX')\n"
        "_bom_link.LinkedObject = _bom_x\n"
        "_bom = _bom_top.newObject('Assembly::BomObject', 'BOM')\n"
        "_bom.columnsNames = ['Index', 'Name', 'Quantity']\n"
        "_bom_doc.recompute()\n",
        getDocument()->getName(), getObject()->getNameInDocument()
    );
    auto* bom = freecad_cast<Assembly::BomObject*>(getDocument()->getObject("BOM"));
    ASSERT_NE(bom, nullptr);
    EXPECT_EQ(bom->getText(1, 1), "A");
    EXPECT_EQ(bom->getText(1, 2), "1");
    EXPECT_EQ(bom->getText(2, 1), "X");
    EXPECT_EQ(bom->getText(2, 2), "1");
    EXPECT_EQ(bom->getText(3, 1), "X");
    EXPECT_EQ(bom->getText(3, 2), "1");
}

TEST_F(AssemblyObjectTest, bomSiblingGroupsOnlyTopLevelLinks)  // NOLINT
{
    Base::Interpreter().runStringArg(
        "import FreeCAD as App\n"
        "_bom_top = App.getDocument('%s').getObject('%s')\n"
        "_bom_doc = _bom_top.Document\n"
        "_bom_x = _bom_doc.addObject('Part::Box', 'X')\n"
        "_bom_a = _bom_top.newObject('Assembly::AssemblyObject', 'A')\n"
        "_bom_nested = _bom_a.newObject('App::Link', 'NestedX')\n"
        "_bom_nested.LinkedObject = _bom_x\n"
        "_bom_link = _bom_top.newObject('App::Link', 'TopX')\n"
        "_bom_link.LinkedObject = _bom_x\n"
        "_bom_link2 = _bom_top.newObject('App::Link', 'TopX2')\n"
        "_bom_link2.LinkedObject = _bom_x\n"
        "_bom = _bom_top.newObject('Assembly::BomObject', 'BOM')\n"
        "_bom.columnsNames = ['Index', 'Name', 'Quantity']\n"
        "_bom_doc.recompute()\n",
        getDocument()->getName(), getObject()->getNameInDocument()
    );
    auto* bom = freecad_cast<Assembly::BomObject*>(getDocument()->getObject("BOM"));
    ASSERT_NE(bom, nullptr);
    EXPECT_EQ(bom->getText(1, 1), "A");
    EXPECT_EQ(bom->getText(1, 2), "1");
    EXPECT_EQ(bom->getText(2, 1), "X");
    EXPECT_EQ(bom->getText(2, 2), "1");
    EXPECT_EQ(bom->getText(3, 1), "X");
    EXPECT_EQ(bom->getText(3, 2), "2");
    EXPECT_EQ(bom->getText(4, 1), "");

    runChecked(
        "_bom.columnsNames = ['Index', 'Name']\n"
        "_bom_doc.recompute()\n"
    );
    EXPECT_EQ(bom->getText(1, 1), "A");
    EXPECT_EQ(bom->getText(2, 1), "X");
    EXPECT_EQ(bom->getText(3, 1), "X");
    EXPECT_EQ(bom->getText(4, 1), "X");
    EXPECT_EQ(bom->getText(5, 1), "");
}

TEST_F(AssemblyObjectTest, getAssemblyComponentsDeduplicatesSharedGroupMember)  // NOLINT
{
    auto* doc = getDocument();
    auto* assembly = getObject();
    ASSERT_NE(doc, nullptr);
    ASSERT_NE(assembly, nullptr);
    EXPECT_TRUE(Assembly::getAssemblyComponents(nullptr).empty());

    auto* group = doc->addObject<App::DocumentObjectGroup>("PlainGroup");
    auto* box = doc->addObject("Part::Box", "SharedBox");
    ASSERT_NE(group, nullptr);
    ASSERT_NE(box, nullptr);

    assembly->addObject(group);
    group->addObject(box);
    doc->recompute();

    const auto assemblyGroup = assembly->Group.getValues();
    const auto plainGroup = group->Group.getValues();
    ASSERT_NE(std::ranges::find(assemblyGroup, box), assemblyGroup.end())
        << "Part::Box must be listed directly in AssemblyObject::Group";
    ASSERT_NE(std::ranges::find(plainGroup, box), plainGroup.end())
        << "Part::Box must also be listed in DocumentObjectGroup::Group";

    const auto components = Assembly::getAssemblyComponents(assembly);
    EXPECT_EQ(components.size(), 1u);
    if (!components.empty()) {
        EXPECT_EQ(components[0], box);
    }
    EXPECT_EQ(assembly->numberOfComponents(), 1);

    EXPECT_EQ(assembly->solve(), Assembly::SolveResult::Success);
    EXPECT_EQ(assembly->getLastDoF(), 6);

    // Also verify the reverse Group order: part added directly before a second group claims it.
    auto* secondBox = doc->addObject("Part::Box", "SecondSharedBox");
    auto* secondGroup = doc->addObject<App::DocumentObjectGroup>("SecondGroup");
    ASSERT_NE(secondBox, nullptr);
    ASSERT_NE(secondGroup, nullptr);
    assembly->addObject(secondBox);
    assembly->addObject(secondGroup);
    secondGroup->addObject(secondBox);
    doc->recompute();

    const auto updatedComponents = Assembly::getAssemblyComponents(assembly);
    ASSERT_EQ(updatedComponents.size(), 2u);
    EXPECT_EQ(updatedComponents[0], box);
    EXPECT_EQ(updatedComponents[1], secondBox);
    EXPECT_EQ(assembly->numberOfComponents(), 2);
}

TEST_F(AssemblyObjectTest, getAssemblyComponentsDeduplicatesNestedGroupsLinksAndSubassemblies)  // NOLINT
{
    auto* doc = getDocument();
    auto* assembly = getObject();
    ASSERT_NE(doc, nullptr);
    ASSERT_NE(assembly, nullptr);

    // Nested plain groups: assembly -> outerGroup -> innerGroup -> nestedBox
    auto* outerGroup = doc->addObject<App::DocumentObjectGroup>("OuterGroup");
    auto* innerGroup = doc->addObject<App::DocumentObjectGroup>("InnerGroup");
    auto* nestedBox = doc->addObject("Part::Box", "NestedBox");
    ASSERT_NE(outerGroup, nullptr);
    ASSERT_NE(innerGroup, nullptr);
    ASSERT_NE(nestedBox, nullptr);
    assembly->addObject(outerGroup);
    outerGroup->addObject(innerGroup);
    innerGroup->addObject(nestedBox);

    // Two distinct links to the same external source: one in a plain group, one direct.
    auto* externalSource = doc->addObject("Part::Box", "ExternalSource");
    auto* sharedLink = doc->addObject<App::Link>("SharedLink");
    auto* directLink = doc->addObject<App::Link>("DirectLink");
    ASSERT_NE(externalSource, nullptr);
    ASSERT_NE(sharedLink, nullptr);
    ASSERT_NE(directLink, nullptr);
    sharedLink->LinkedObject.setValue(externalSource);
    directLink->LinkedObject.setValue(externalSource);
    outerGroup->addObject(sharedLink);
    assembly->addObject(directLink);

    // A LinkGroup (ElementCount > 0) shared between assembly->Group and outerGroup->Group.
    auto* linkGroup = doc->addObject<App::Link>("GroupedLinkArray");
    ASSERT_NE(linkGroup, nullptr);
    linkGroup->LinkedObject.setValue(externalSource);
    linkGroup->ElementCount.setValue(2);
    linkGroup->ShowElement.setValue(true);
    outerGroup->addObject(linkGroup);

    // A sub-assembly instanced once as flexible (with its own internal plain group) and once as rigid.
    auto* subAssembly = doc->addObject<Assembly::AssemblyObject>("SubAssembly");
    auto* subBox = doc->addObject("Part::Box", "SubBox");
    ASSERT_NE(subAssembly, nullptr);
    ASSERT_NE(subBox, nullptr);
    subAssembly->addObject(subBox);

    auto* flexLink = doc->addObject<Assembly::AssemblyLink>("FlexibleSubAssembly");
    auto* rigidLink = doc->addObject<Assembly::AssemblyLink>("RigidSubAssembly");
    ASSERT_NE(flexLink, nullptr);
    ASSERT_NE(rigidLink, nullptr);
    flexLink->LinkedObject.setValue(subAssembly);
    flexLink->Rigid.setValue(false);
    rigidLink->LinkedObject.setValue(subAssembly);
    rigidLink->Rigid.setValue(true);
    outerGroup->addObject(flexLink);
    outerGroup->addObject(rigidLink);

    doc->recompute();

    // Find the synchronized local component inside the flexible AssemblyLink and place it
    // into a plain group inside the flexible AssemblyLink so both asmLink->Group and subGroup->Group
    // reference it.
    App::DocumentObject* flexLocalComponent = nullptr;
    for (auto* child : flexLink->Group.getValues()) {
        if (child && child->isDerivedFrom<App::Link>()) {
            flexLocalComponent = child;
            break;
        }
    }
    ASSERT_NE(flexLocalComponent, nullptr);
    auto* subGroup = doc->addObject<App::DocumentObjectGroup>("FlexInternalGroup");
    ASSERT_NE(subGroup, nullptr);
    flexLink->addObject(subGroup);
    subGroup->addObject(flexLocalComponent);
    doc->recompute();

    const auto linkElements = linkGroup->ElementList.getValues();
    ASSERT_EQ(linkElements.size(), 2u);

    const auto components = Assembly::getAssemblyComponents(assembly);
    const auto countOf = [&](const App::DocumentObject* target) {
        return std::ranges::count(components, target);
    };

    EXPECT_EQ(components.size(), 7u);
    EXPECT_EQ(assembly->numberOfComponents(), 7);
    EXPECT_EQ(countOf(nestedBox), 1);
    EXPECT_EQ(countOf(sharedLink), 1);
    EXPECT_EQ(countOf(directLink), 1);
    EXPECT_EQ(countOf(linkElements[0]), 1);
    EXPECT_EQ(countOf(linkElements[1]), 1);
    EXPECT_EQ(countOf(flexLocalComponent), 1);
    EXPECT_EQ(countOf(rigidLink), 1);
}

TEST_F(AssemblyObjectTest, getAssemblyComponentsStopsOnGroupCycle)  // NOLINT
{
    auto* doc = getDocument();
    auto* assembly = getObject();
    ASSERT_NE(doc, nullptr);
    ASSERT_NE(assembly, nullptr);

    auto* groupA = doc->addObject<App::DocumentObjectGroup>("CycleGroupA");
    auto* groupB = doc->addObject<App::DocumentObjectGroup>("CycleGroupB");
    auto* box = doc->addObject("Part::Box", "CycleBox");
    ASSERT_NE(groupA, nullptr);
    ASSERT_NE(groupB, nullptr);
    ASSERT_NE(box, nullptr);

    assembly->addObject(groupA);
    assembly->addObject(groupB);
    groupA->addObject(box);
    doc->recompute();

    // Introduce a cyclic reference between groups plus a back-reference to the assembly itself,
    // and ensure cleanup runs before document teardown.
    struct ClearCycles
    {
        App::DocumentObjectGroup* a;
        App::DocumentObjectGroup* b;
        ~ClearCycles()
        {
            a->Group.setValues({});
            b->Group.setValues({});
        }
    } clearCycles {groupA, groupB};

    groupA->Group.setValues({box, groupB});
    groupB->Group.setValues({groupA, assembly});

    const auto components = Assembly::getAssemblyComponents(assembly);
    ASSERT_EQ(components.size(), 1u);
    EXPECT_EQ(components[0], box);
    (void)clearCycles;
}

TEST_F(AssemblyObjectTest, syncGroundedJointsDoesNotDuplicateForSharedGroupMember)  // NOLINT
{
    auto* doc = getDocument();
    auto* assembly = getObject();
    ASSERT_NE(doc, nullptr);
    ASSERT_NE(assembly, nullptr);

    auto* group = doc->addObject<App::DocumentObjectGroup>("GroundedGroup");
    auto* box = doc->addObject("Part::Box", "GroundedSharedBox");
    ASSERT_NE(group, nullptr);
    ASSERT_NE(box, nullptr);

    assembly->addObject(group);
    group->addObject(box);
    doc->recompute();

    auto* placement = box->getPlacementProperty();
    ASSERT_NE(placement, nullptr);
    placement->setReadOnly(true);

    assembly->syncGroundedJoints();
    const auto grounded = assembly->getGroundedJoints();
    EXPECT_EQ(grounded.size(), 1u);

    placement->setReadOnly(false);
    assembly->syncGroundedJoints();
    EXPECT_TRUE(assembly->getGroundedJoints().empty());
}

// SPDX-License-Identifier: LGPL-2.1-or-later

/****************************************************************************
 *   Copyright (c) 2024 Werner Mayer <wmayer[at]users.sourceforge.net>      *
 *   Copyright (c) 2025 Pieter Hijma <info@pieterhijma.net>                 *
 *                                                                          *
 *   This file is part of the FreeCAD CAx development system.               *
 *                                                                          *
 *   This library is free software; you can redistribute it and/or          *
 *   modify it under the terms of the GNU Library General Public            *
 *   License as published by the Free Software Foundation; either           *
 *   version 2 of the License, or (at your option) any later version.       *
 *                                                                          *
 *   This library  is distributed in the hope that it will be useful,       *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of         *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the          *
 *   GNU Library General Public License for more details.                   *
 *                                                                          *
 *   You should have received a copy of the GNU Library General Public      *
 *   License along with this library; see the file COPYING.LIB. If not,     *
 *   write to the Free Software Foundation, Inc., 59 Temple Place,          *
 *   Suite 330, Boston, MA  02111-1307, USA                                 *
 *                                                                          *
 ****************************************************************************/

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <thread>

#include <FCConfig.h>

#include <algorithm>

#include <Base/Base64.h>
#include <Base/Console.h>
#include <Base/Writer.h>
#include <Base/Reader.h>
#include <Base/Interpreter.h>

#include <App/Application.h>
#include <App/Document.h>
#include <App/Enumeration.h>
#include <App/Expression.h>
#include <App/ObjectIdentifier.h>
#include <App/PropertyContainer.h>
#include <App/PropertyLinks.h>
#include <App/PropertyPythonObject.h>
#include <App/PropertyStandard.h>
#include <App/VarSet.h>

#include <src/App/InitApplication.h>

#include <xercesc/util/PlatformUtils.hpp>

#include "Property.h"

TEST(PropertyCloseAdmission, waitsForAnActiveOwnerDispatch)
{
    using namespace std::chrono_literals;
    tests::initApplication();
    const auto name = App::GetApplication().getUniqueDocumentName("PropertyCloseAdmission");
    auto* document = App::GetApplication().newDocument(name.c_str());
    ASSERT_NE(document, nullptr);
    auto* lane = document->executionLane();
    ASSERT_NE(lane, nullptr);
    std::promise<void> entered;
    auto enteredFuture = entered.get_future();
    std::promise<void> release;
    auto releaseFuture = release.get_future().share();
    auto dispatch = std::async(std::launch::async, [&] {
        lane->dispatchToOwner([&] {
            entered.set_value();
            releaseFuture.wait();
        });
    });
    const bool started = enteredFuture.wait_for(tests::scaledTimeout(5s))
        == std::future_status::ready;
    EXPECT_TRUE(started);
    if (started) {
        EXPECT_FALSE(App::Internal::PropertyTestCloseAdmission::wait(*lane, 0ms));
    }
    release.set_value();
    dispatch.get();
    EXPECT_TRUE(App::Internal::PropertyTestCloseAdmission::wait(
        *lane, tests::scaledTimeout(5s)));
    EXPECT_TRUE(App::GetApplication().closeDocument(name.c_str()));
}

namespace
{
template<typename SetEnums>
void checkEnumerationReplacement(SetEnums setEnums)
{
    App::Enumeration value;
    setEnums(value, 0);
    value.setValue(1L);
    setEnums(value, 1);
    EXPECT_EQ(value.getInt(), 1);
    EXPECT_STREQ(value.getCStr(), "renamed");

    setEnums(value, 2);
    EXPECT_EQ(value.getInt(), 2);
    EXPECT_STREQ(value.getCStr(), "renamed");

    setEnums(value, 3);
    EXPECT_EQ(value.getInt(), 0);
    EXPECT_STREQ(value.getCStr(), "only");

    setEnums(value, 4);
    EXPECT_FALSE(value.isValid());
    EXPECT_EQ(value.getInt(), -1);
    EXPECT_EQ(value.getCStr(), nullptr);
}
}  // namespace

TEST(Enumeration, SetEnumsCStringPreservesSelection)
{
    const char* original[] = {"first", "second", "third", nullptr};
    const char* renamed[] = {"first", "renamed", "third", nullptr};
    const char* moved[] = {"first", "third", "renamed", nullptr};
    const char* shorter[] = {"only", nullptr};
    const char* empty[] = {nullptr};
    const char** lists[] = {original, renamed, moved, shorter, empty};
    checkEnumerationReplacement([&](App::Enumeration& value, int index) {
        value.setEnums(lists[index]);
    });
}

TEST(Enumeration, SetEnumsVectorPreservesSelection)
{
    const std::vector<std::vector<std::string>> lists = {
        {"first", "second", "third"},
        {"first", "renamed", "third"},
        {"first", "third", "renamed"},
        {"only"},
        {},
    };
    checkEnumerationReplacement([&](App::Enumeration& value, int index) {
        value.setEnums(lists[index]);
    });
}

namespace
{
class DestructionCountingProperty: public App::PropertyInteger
{
public:
    explicit DestructionCountingProperty(int& count)
        : destroyed(count)
    {}
    ~DestructionCountingProperty() override
    {
        ++destroyed;
    }

private:
    int& destroyed;
};
}  // namespace

TEST(PropertyDestroy, propertyRemovedOnAnEndedThreadIsDeletedLater)
{
    int destroyed = 0;

    std::thread remover([&destroyed] {
        App::Property::destroy(new DestructionCountingProperty(destroyed));
    });
    remover.join();
    EXPECT_EQ(destroyed, 0);

    App::Property::deleteDestroyed();
    EXPECT_EQ(destroyed, 1);
}

TEST(PropertyLink, TestSetValues)
{
    App::PropertyLinkSubList prop;
    std::vector<App::DocumentObject*> objs {nullptr, nullptr};
    std::vector<const char*> subs {"Sub1", "Sub2"};
    prop.setValues(objs, subs);
    const auto& sub = prop.getSubValues();
    EXPECT_EQ(sub.size(), 2);
    EXPECT_EQ(sub[0], "Sub1");
    EXPECT_EQ(sub[1], "Sub2");
}

class PropertyFloatTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        XERCES_CPP_NAMESPACE::XMLPlatformUtils::Initialize();
    }
};

TEST_F(PropertyFloatTest, testWriteRead)
{
#if defined(FC_OS_LINUX) || defined(FC_OS_BSD)
    setlocale(LC_ALL, "");
    setlocale(LC_NUMERIC, "C");  // avoid rounding of floating point numbers
#endif
    double value = 1.2345;
    App::PropertyFloat prop;
    prop.setValue(value);
    Base::StringWriter writer;
    prop.Save(writer);

    std::string str = "<?xml version='1.0' encoding='utf-8'?>\n";
    str.append("<Property name='Length' type='App::PropertyFloat'>\n");
    str.append(writer.getString());
    str.append("</Property>\n");

    std::stringstream data(str);
    Base::XMLReader reader("Document.xml", data);
    App::PropertyFloat prop2;
    prop2.Restore(reader);
    EXPECT_DOUBLE_EQ(prop2.getValue(), value);
}

TEST(PropertyPythonObject, RestoreReleasesAllocatedInstance)
{
    tests::initApplication();
    XERCES_CPP_NAMESPACE::XMLPlatformUtils::Initialize();
    Base::PyGILStateLocker lock;
    constexpr auto moduleName = "_freecad_test_issue816";
    PyObject* module = PyImport_AddModule(moduleName);
    ASSERT_NE(module, nullptr);
    struct ModuleCleanup
    {
        const char* name;
        ~ModuleCleanup()
        {
            PyDict_DelItemString(PyImport_GetModuleDict(), name);
        }
    } cleanup {moduleName};
    PyObject* dict = PyModule_GetDict(module);
    PyObject* result = PyRun_String(
        "destroyed = 0\n"
        "class Probe:\n"
        "    def loads(self, state):\n"
        "        self.answer = state['answer']\n"
        "    def __del__(self):\n"
        "        global destroyed\n"
        "        destroyed += 1\n",
        Py_file_input,
        dict,
        dict
    );
    ASSERT_NE(result, nullptr);
    Py_DECREF(result);
    App::PropertyPythonObject prop;
    auto restore = [&prop](const char* value) {
        std::stringstream data;
        data << "<Property><Python module='_freecad_test_issue816' class='Probe' value='" << value
             << "'/></Property>";
        Base::XMLReader reader("Document.xml", data);
        Base::PyGILStateRelease release;
        prop.Restore(reader);
    };
    restore("");
    EXPECT_TRUE(prop.getValue().isNone());
    EXPECT_EQ(PyLong_AsLong(PyDict_GetItemString(dict, "destroyed")), 1);
    restore("{&quot;answer&quot;:42}");
    {
        Py::Object value = prop.getValue();
        EXPECT_EQ(PyObject_IsInstance(value.ptr(), PyDict_GetItemString(dict, "Probe")), 1);
        PyObject* answer = PyObject_GetAttrString(value.ptr(), "answer");
        ASSERT_NE(answer, nullptr);
        EXPECT_EQ(PyLong_AsLong(answer), 42);
        Py_DECREF(answer);
    }
    prop.setValue(Py::None());
    EXPECT_EQ(PyLong_AsLong(PyDict_GetItemString(dict, "destroyed")), 2);
}

TEST(PropertyPythonObject, ConstructionAndDestructionHoldGil)
{
    tests::initApplication();
    ASSERT_NE(Py_IsInitialized(), 0);

    std::optional<Base::PyGILStateRelease> release;
    if (PyGILState_Check()) {
        release.emplace();
    }

    std::atomic<bool> helperHoldsGil {false};
    std::atomic<bool> startOperation {false};
    std::atomic<bool> operationCompleted {false};
    std::atomic<bool> completedWhileHelperHeldGil {false};
    std::thread helper([&] {
        Base::PyGILStateLocker lock;
        helperHoldsGil.store(true, std::memory_order_release);
        while (!startOperation.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
        while (!operationCompleted.load(std::memory_order_acquire)
               && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        completedWhileHelperHeldGil.store(
            operationCompleted.load(std::memory_order_acquire),
            std::memory_order_release
        );
    });

    while (!helperHoldsGil.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    startOperation.store(true, std::memory_order_release);
    {
        App::PropertyPythonObject prop;
        operationCompleted.store(true, std::memory_order_release);
    }
    helper.join();
    EXPECT_FALSE(completedWhileHelperHeldGil.load(std::memory_order_acquire));

    release.reset();
    App::PropertyPythonObject original;
    original.fromString("[1, 2]");
    std::unique_ptr<App::Property> copy(original.Copy());
    ASSERT_NE(copy, nullptr);
}

TEST(PropertyPythonObject, RestoreDoesNotMutateModDirs)
{
    tests::initApplication();
    XERCES_CPP_NAMESPACE::XMLPlatformUtils::Initialize();
    Base::PyGILStateLocker lock;

    Py::Object freecad(PyImport_ImportModule("FreeCAD"), true);
    ASSERT_FALSE(freecad.isNull());

    struct AttrGuard
    {
        Py::Object module;
        const char* name;
        Py::Object saved;
        bool existed = false;

        AttrGuard(const Py::Object& module, const char* name)
            : module(module)
            , name(name)
        {
            PyObject* attr = PyObject_GetAttrString(this->module.ptr(), name);
            if (attr) {
                existed = true;
                saved = Py::Object(attr, true);
            }
            else {
                PyErr_Clear();
            }
        }

        ~AttrGuard()
        {
            if (existed) {
                PyObject_SetAttrString(module.ptr(), name, saved.ptr());
            }
            else {
                PyObject_DelAttrString(module.ptr(), name);
            }
            PyErr_Clear();
        }
    } modDirsGuard(freecad, "__ModDirs__"), macroDirsGuard(freecad, "__MacroDirs__");

    struct TemporaryDirectory
    {
        std::filesystem::path path;

        TemporaryDirectory()
        {
            static std::atomic<unsigned long long> sequence {0};
            const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
            path = std::filesystem::temp_directory_path()
                / ("freecad-issue826-" + std::to_string(stamp) + "-"
                   + std::to_string(sequence.fetch_add(1)));
            std::filesystem::create_directories(path);
        }

        ~TemporaryDirectory()
        {
            std::error_code ignored;
            std::filesystem::remove_all(path, ignored);
        }
    } tempDir;

    constexpr const char* moduleName = "_freecad_test_issue826_mod";
    const std::string modDir = tempDir.path.string();
    const std::string macroDir = (tempDir.path / "Macro").string();
    std::filesystem::create_directories(macroDir);
    {
        std::ofstream moduleFile(tempDir.path / (std::string(moduleName) + ".py"));
        ASSERT_TRUE(moduleFile.is_open());
        moduleFile << "class Probe:\n"
                      "    def loads(self, state):\n"
                      "        self.answer = state['answer']\n";
    }

    Py::List modDirs;
    modDirs.append(Py::String(modDir));
    Py::List macroDirs;
    macroDirs.append(Py::String(macroDir));
    ASSERT_EQ(PyObject_SetAttrString(freecad.ptr(), "__ModDirs__", modDirs.ptr()), 0);
    ASSERT_EQ(PyObject_SetAttrString(freecad.ptr(), "__MacroDirs__", macroDirs.ptr()), 0);

    PyObject* sysPath = PySys_GetObject("path");
    ASSERT_NE(sysPath, nullptr);
    const Py_ssize_t sysPathSize = PyList_Size(sysPath);
    ASSERT_GE(sysPathSize, 0);
    ASSERT_EQ(PyList_Append(sysPath, Py::String(modDir).ptr()), 0);
    struct SysPathGuard
    {
        PyObject* path;
        Py_ssize_t size;

        ~SysPathGuard()
        {
            if (PyList_Size(path) >= size) {
                PyList_SetSlice(path, size, PyList_Size(path), nullptr);
            }
            PyErr_Clear();
        }
    } sysPathGuard {sysPath, sysPathSize};

    struct ModuleCleanup
    {
        const char* name;

        ~ModuleCleanup()
        {
            PyDict_DelItemString(PyImport_GetModuleDict(), name);
            PyErr_Clear();
        }
    } moduleCleanup {moduleName};
    PyDict_DelItemString(PyImport_GetModuleDict(), moduleName);
    PyErr_Clear();

    App::PropertyPythonObject prop;
    auto restore = [&] {
        std::stringstream data;
        data << "<Property><Python module='" << moduleName << "' class='Probe' "
                "value='{&quot;answer&quot;:42}'/></Property>";
        Base::XMLReader reader("Document.xml", data);
        Base::PyGILStateRelease release;
        prop.Restore(reader);
    };
    auto expectDirsUnchanged = [&] {
        Py::Object currentModDirs = freecad.getAttr("__ModDirs__");
        Py::Object currentMacroDirs = freecad.getAttr("__MacroDirs__");
        ASSERT_TRUE(currentModDirs.isList());
        ASSERT_TRUE(currentMacroDirs.isList());
        ASSERT_EQ(PyList_Size(currentModDirs.ptr()), 1);
        EXPECT_STREQ(
            PyUnicode_AsUTF8(PyList_GetItem(currentModDirs.ptr(), 0)),
            modDir.c_str()
        );
        ASSERT_EQ(PyList_Size(currentMacroDirs.ptr()), 1);
        EXPECT_STREQ(
            PyUnicode_AsUTF8(PyList_GetItem(currentMacroDirs.ptr(), 0)),
            macroDir.c_str()
        );
    };

    restore();
    {
        Py::Object value = prop.getValue();
        ASSERT_FALSE(value.isNone());
        PyObject* answer = PyObject_GetAttrString(value.ptr(), "answer");
        ASSERT_NE(answer, nullptr);
        EXPECT_EQ(PyLong_AsLong(answer), 42);
        Py_DECREF(answer);
    }
    expectDirsUnchanged();

    // A second restore repeats the module-origin check and must not accumulate paths either.
    restore();
    expectDirsUnchanged();
    prop.setValue(Py::None());
}

namespace
{
// PyType_GenericAlloc mallocs the instance before that instance increfs its
// type, so the class refcount there is the references that still exist: the
// one this test holds plus the one getAttr handed to Restore. The slot list
// makes that malloc large; its size is measured, not assumed.
//
// The object allocator is process-wide. Counters are thread-local, and the
// probe records the first matching allocation on this thread, then disarms.
// loads() allocates another DynamicProbe of the same size after that, and a
// later hit must not replace the sample or fail the one-allocation check.
// The saved allocator stays process-wide so other threads still forward to it.
thread_local PyObject* gHeldClass = nullptr;
thread_local Py_ssize_t gRefAtHandoff = 0;
thread_local Py_ssize_t gRefAtAlloc = -1;
thread_local int gAllocHits = 0;
thread_local int gArmed = 0;
thread_local int gCalibrating = 0;
thread_local int gCalibHits = 0;
thread_local size_t gBasicSize = 0;
thread_local size_t gInstanceAllocSize = 0;
PyMemAllocatorEx gPreviousAllocator {};

void* watchInstanceMalloc(void* ctx, size_t size)
{
    if (gCalibrating && size >= gBasicSize) {
        ++gCalibHits;
        gInstanceAllocSize = size;
    }
    else if (gArmed && gInstanceAllocSize != 0 && size == gInstanceAllocSize) {
        gRefAtAlloc = Py_REFCNT(gHeldClass);
        gAllocHits = 1;
        gArmed = 0;
    }
    return gPreviousAllocator.malloc(ctx, size);
}

// Returns a new reference to the held class and records its refcount, which
// includes the reference Restore is about to own.
PyObject* holdAndReturnClass(PyObject* /*self*/, PyObject* /*args*/)
{
    if (!gHeldClass) {
        PyErr_SetString(PyExc_RuntimeError, "DynamicProbe is not held");
        return nullptr;
    }
    Py_INCREF(gHeldClass);
    gRefAtHandoff = Py_REFCNT(gHeldClass);
    gRefAtAlloc = -1;
    gAllocHits = 0;
    gArmed = 1;
    return gHeldClass;
}

PyMethodDef gHoldClassMethod[] = {
    {"hold_and_return_class", holdAndReturnClass, METH_NOARGS, nullptr},
    {nullptr, nullptr, 0, nullptr},
};
}  // namespace

TEST(PropertyPythonObject, RestoreKeepsClassAttributeAlive)
{
    gHeldClass = nullptr;
    gRefAtHandoff = 0;
    gRefAtAlloc = -1;
    gAllocHits = 0;
    gArmed = 0;
    gCalibrating = 0;
    gCalibHits = 0;
    gBasicSize = 0;
    gInstanceAllocSize = 0;

    tests::initApplication();
    XERCES_CPP_NAMESPACE::XMLPlatformUtils::Initialize();
    Base::PyGILStateLocker lock;
    constexpr auto moduleName = "_freecad_test_issue824";
    PyObject* module = PyImport_AddModule(moduleName);
    ASSERT_NE(module, nullptr);
    struct ModuleCleanup
    {
        const char* name;
        ~ModuleCleanup()
        {
            PyDict_DelItemString(PyImport_GetModuleDict(), name);
            PyErr_Clear();
        }
    } cleanup {moduleName};
    struct HeldClassGuard
    {
        ~HeldClassGuard()
        {
            Py_XDECREF(gHeldClass);
            gHeldClass = nullptr;
        }
    } heldGuard;
    struct GcStateGuard
    {
        PyObject* gc = nullptr;
        int incoming = 0;
        explicit GcStateGuard(PyObject* module)
            : gc(module)
        {
            if (gc) {
                incoming = isEnabled();
            }
        }
        ~GcStateGuard()
        {
            if (gc) {
                setEnabled(incoming);
                Py_DECREF(gc);
            }
        }
        int isEnabled() const
        {
            PyObject* value = PyObject_CallMethod(gc, "isenabled", nullptr);
            const int enabled = value != nullptr && PyObject_IsTrue(value) == 1;
            Py_XDECREF(value);
            PyErr_Clear();
            return enabled;
        }
        void setEnabled(int enabled) const
        {
            PyObject* value = PyObject_CallMethod(gc, enabled ? "enable" : "disable", nullptr);
            Py_XDECREF(value);
            PyErr_Clear();
        }
    } gcGuard(PyImport_ImportModule("gc"));
    ASSERT_NE(gcGuard.gc, nullptr);

    ASSERT_EQ(PyModule_AddFunctions(module, gHoldClassMethod), 0);
    PyObject* dict = PyModule_GetDict(module);
    PyObject* result = PyRun_String(
        "pad = tuple(f'p{i}' for i in range(400))\n"
        "class DynamicProbe:\n"
        "    __slots__ = pad + ('answer',)\n"
        "    def loads(self, state):\n"
        "        self.answer = state['answer']\n"
        "        type(self)()  # same-sized instance after Restore's allocation\n"
        "def __getattr__(name):\n"
        "    if name != 'DynamicProbe':\n"
        "        raise AttributeError(name)\n"
        "    return hold_and_return_class()\n",
        Py_file_input,
        dict,
        dict
    );
    if (!result) {
        PyErr_Print();
    }
    ASSERT_NE(result, nullptr);
    Py_DECREF(result);

    PyObject* cls = PyDict_GetItemString(dict, "DynamicProbe");
    ASSERT_NE(cls, nullptr);
    Py_INCREF(cls);
    gHeldClass = cls;
    ASSERT_EQ(PyDict_DelItemString(dict, "DynamicProbe"), 0);
    // One owned reference must move the count. An immortal class would not, and
    // the allocation check below would then pass even if Restore dropped its ref.
    const Py_ssize_t owned = Py_REFCNT(gHeldClass);
    Py_INCREF(gHeldClass);
    ASSERT_EQ(Py_REFCNT(gHeldClass), owned + 1);
    Py_DECREF(gHeldClass);
    ASSERT_EQ(Py_REFCNT(gHeldClass), owned);

    gBasicSize = static_cast<size_t>(reinterpret_cast<PyTypeObject*>(gHeldClass)->tp_basicsize);
    ASSERT_GT(gBasicSize, static_cast<size_t>(2000));
    struct AllocatorGuard
    {
        bool installed = false;
        AllocatorGuard()
        {
            PyMem_GetAllocator(PYMEM_DOMAIN_OBJ, &gPreviousAllocator);
            PyMemAllocatorEx hooked = gPreviousAllocator;
            hooked.malloc = watchInstanceMalloc;
            PyMem_SetAllocator(PYMEM_DOMAIN_OBJ, &hooked);
            installed = true;
        }
        ~AllocatorGuard()
        {
            if (installed) {
                gArmed = 0;
                gCalibrating = 0;
                PyMem_SetAllocator(PYMEM_DOMAIN_OBJ, &gPreviousAllocator);
                installed = false;
            }
        }
    } allocatorGuard;

    gCalibrating = 1;
    gCalibHits = 0;
    gInstanceAllocSize = 0;
    PyObject* sample = PyType_GenericAlloc(reinterpret_cast<PyTypeObject*>(gHeldClass), 0);
    gCalibrating = 0;
    ASSERT_NE(sample, nullptr);
    ASSERT_EQ(gCalibHits, 1) << "allocation size " << gInstanceAllocSize;
    Py_DECREF(sample);
    ASSERT_EQ(Py_REFCNT(gHeldClass), owned);

    App::PropertyPythonObject prop;
    for (int enabled : {0, 1}) {
        gcGuard.setEnabled(enabled);
        ASSERT_EQ(gcGuard.isEnabled(), enabled);
        {
            std::stringstream data;
            data << "<Property><Python module='_freecad_test_issue824' class='DynamicProbe' "
                    "value='{&quot;answer&quot;:7}'/></Property>";
            Base::XMLReader reader("Document.xml", data);
            struct Disarm
            {
                ~Disarm()
                {
                    gArmed = 0;
                }
            } disarm;
            Base::PyGILStateRelease release;
            prop.Restore(reader);
        }
        EXPECT_EQ(gAllocHits, 1) << "allocation size " << gInstanceAllocSize;
        EXPECT_EQ(gRefAtAlloc, gRefAtHandoff);
        EXPECT_EQ(gcGuard.isEnabled(), enabled);
        {
            Py::Object value = prop.getValue();
            EXPECT_FALSE(value.isNone());
            PyObject* answer = PyObject_GetAttrString(value.ptr(), "answer");
            if (!answer) {
                PyErr_Print();
            }
            ASSERT_NE(answer, nullptr);
            EXPECT_EQ(PyLong_AsLong(answer), 7);
            Py_DECREF(answer);
        }
    }
    prop.setValue(Py::None());
    // Cleanup must put back a disabled collector. The old probe called gc.enable()
    // unconditionally, so a caller that entered with GC off left with it on.
    gcGuard.setEnabled(0);
    {
        GcStateGuard nested(PyImport_ImportModule("gc"));
        ASSERT_NE(nested.gc, nullptr);
        ASSERT_EQ(nested.incoming, 0);
    }
    EXPECT_EQ(gcGuard.isEnabled(), 0);
    gcGuard.setEnabled(gcGuard.incoming);
}

TEST(PropertyPythonObject, RestoreTrailingBackslashUnencoded)
{
    tests::initApplication();
    XERCES_CPP_NAMESPACE::XMLPlatformUtils::Initialize();
    Base::PyGILStateLocker lock;
    std::stringstream data;
    data << R"(<Property><Python json='yes' value='{&quot;answer&quot;:\n42}\'/></Property>)";
    Base::XMLReader reader("Document.xml", data);
    App::PropertyPythonObject prop;
    {
        Base::PyGILStateRelease release;
        prop.Restore(reader);
    }
    Py::Object value = prop.getValue();
    ASSERT_TRUE(value.isDict());
    PyObject* answer = PyDict_GetItemString(value.ptr(), "answer");
    ASSERT_NE(answer, nullptr);
    EXPECT_EQ(PyLong_AsLong(answer), 42);
}

TEST(PropertyPythonObject, RestoreUnencodedKeepsOnlyNewlineEscapes)
{
    tests::initApplication();
    XERCES_CPP_NAMESPACE::XMLPlatformUtils::Initialize();
    Base::PyGILStateLocker lock;
    std::stringstream data;
    data << R"(<Property><Python json='yes' value='{&quot;answer&quot;:\n4\t2}'/></Property>)";
    Base::XMLReader reader("Document.xml", data);
    App::PropertyPythonObject prop;
    {
        Base::PyGILStateRelease release;
        prop.Restore(reader);
    }
    Py::Object value = prop.getValue();
    ASSERT_TRUE(value.isDict());
    PyObject* answer = PyDict_GetItemString(value.ptr(), "answer");
    ASSERT_NE(answer, nullptr);
    EXPECT_EQ(PyLong_AsLong(answer), 42);
}

TEST(PropertyPythonObject, RestoreFailurePreservesSavedProxyState)
{
    tests::initApplication();
    XERCES_CPP_NAMESPACE::XMLPlatformUtils::Initialize();
    Base::PyGILStateLocker lock;

    struct WarningLog final: Base::ILogger
    {
        std::vector<std::string> warnings;
        void sendLog(
            const std::string&,
            const std::string& message,
            Base::LogStyle level,
            Base::IntendedRecipient,
            Base::ContentType
        ) override
        {
            if (level == Base::LogStyle::Warning) {
                warnings.push_back(message);
            }
        }
        const char* name() override
        {
            return "Issue986WarningLog";
        }
    } warnings;
    Base::Console().attachObserver(&warnings);
    struct Detach
    {
        Base::ILogger& logger;
        ~Detach()
        {
            Base::Console().detachObserver(&logger);
        }
    } detach {warnings};

    auto restore = [](App::PropertyPythonObject& property, const std::string& xml) {
        std::stringstream data;
        data << "<Property>" << xml << "</Property>";
        Base::XMLReader reader("Document.xml", data);
        property.Restore(reader);
    };
    auto save = [](const App::PropertyPythonObject& property) {
        Base::StringWriter writer;
        property.Save(writer);
        return writer.getString();
    };
    auto encode = [](const std::string& value) {
        return Base::base64_encode(
            reinterpret_cast<const unsigned char*>(value.data()),
            value.size()
        );
    };

    const std::string missingModule = "_freecad_test_issue986_missing_addon";
    const std::string state = R"({"kind": "demo"})";
    const std::string original = "<Python value=\"" + encode(state)
        + "\" encoded=\"yes\" module=\"" + missingModule + "\" class=\"Demo\"/>";
    const std::string nullValue = "<Python value=\"bnVsbA==\" encoded=\"yes\" json=\"yes\"/>";

    App::PropertyContainer container;
    auto* propertyPtr = dynamic_cast<App::PropertyPythonObject*>(
        container.addDynamicProperty("App::PropertyPythonObject", "Proxy")
    );
    ASSERT_NE(propertyPtr, nullptr);
    auto& property = *propertyPtr;
    restore(property, original);
    EXPECT_TRUE(property.getValue().isNone());

    bool warnedAboutMissingAddon = false;
    for (const auto& warning : warnings.warnings) {
        if (warning.find(missingModule) != std::string::npos
            && warning.find("missing") != std::string::npos) {
            warnedAboutMissingAddon = true;
        }
    }
    EXPECT_TRUE(warnedAboutMissingAddon);
    ASSERT_EQ(save(property), original + "\n");
    {
        Base::StringWriter docWriter;
        property.SaveDocFile(docWriter);
        EXPECT_EQ(docWriter.getString(), state);
    }

    std::unique_ptr<App::Property> copy(property.Copy());
    auto* copied = dynamic_cast<App::PropertyPythonObject*>(copy.get());
    ASSERT_NE(copied, nullptr);
    EXPECT_EQ(save(*copied), original + "\n");

    App::PropertyPythonObject pasted;
    pasted.Paste(*copied);
    EXPECT_EQ(save(pasted), original + "\n");

    App::PropertyPythonObject replacement;
    replacement.setValue(Py::None());
    pasted.Paste(replacement);
    EXPECT_EQ(save(pasted), nullValue + "\n");

    property.setValue(Py::None());
    EXPECT_EQ(save(property), nullValue + "\n");
    restore(property, original);
    property.setPyObject(Py::None().ptr());
    EXPECT_EQ(save(property), nullValue + "\n");
    restore(property, original);
    property.fromString("[1, 2]");
    {
        App::PropertyPythonObject expected;
        expected.fromString("[1, 2]");
        EXPECT_EQ(save(property), save(expected));
        Base::StringWriter docWriter;
        expected.SaveDocFile(docWriter);
        EXPECT_EQ(docWriter.getString(), "[1, 2]");
    }
    restore(property, original);
    {
        std::istringstream input("[3]");
        Base::Reader reader(input, "Payload.json", 1);
        property.RestoreDocFile(reader);
    }
    {
        App::PropertyPythonObject expected;
        expected.fromString("[3]");
        EXPECT_EQ(save(property), save(expected));
    }

    const std::string liveModule = "_freecad_test_issue986";
    PyObject* module = PyImport_AddModule(liveModule.c_str());
    ASSERT_NE(module, nullptr);
    struct ModuleCleanup
    {
        const char* name;
        ~ModuleCleanup()
        {
            PyDict_DelItemString(PyImport_GetModuleDict(), name);
            PyErr_Clear();
        }
    } cleanup {liveModule.c_str()};
    PyObject* dict = PyModule_GetDict(module);
    PyObject* result = PyRun_String("class Demo:\n    pass\n", Py_file_input, dict, dict);
    ASSERT_NE(result, nullptr);
    Py_DECREF(result);

    const std::string liveState = R"({"kind": "live"})";
    const std::string liveXml = "<Python value=\"" + encode(liveState)
        + "\" encoded=\"yes\" module=\"" + liveModule + "\" class=\"Demo\"/>";
    restore(property, liveXml);
    ASSERT_FALSE(property.getValue().isNone());
    EXPECT_EQ(save(property), liveXml + "\n");

    const std::string missingClassState = R"({"kind": "missing-class"})";
    const std::string missingClassXml = "<Python value=\"" + encode(missingClassState)
        + "\" encoded=\"yes\" module=\"" + liveModule + "\" class=\"Missing\"/>";
    App::PropertyPythonObject missingClass;
    restore(missingClass, missingClassXml);
    EXPECT_TRUE(missingClass.getValue().isNone());
    EXPECT_EQ(save(missingClass), missingClassXml + "\n");
    EXPECT_TRUE(std::any_of(
        warnings.warnings.begin(),
        warnings.warnings.end(),
        [&](const std::string& warning) {
            return warning.find(liveModule) != std::string::npos
                && warning.find("missing") != std::string::npos;
        }
    ));

    App::PropertyPythonObject malformedState;
    restore(
        malformedState,
        "<Python value=\"" + encode("{") + "\" encoded=\"yes\" module=\"" + liveModule
            + "\" class=\"Demo\"/>"
    );
    EXPECT_TRUE(malformedState.getValue().isNone());
    EXPECT_EQ(
        save(malformedState),
        "<Python value=\"" + encode("{") + "\" encoded=\"yes\" module=\"" + liveModule
            + "\" class=\"Demo\"/>\n"
    );

    App::PropertyPythonObject malformedJson;
    malformedJson.setValue(Py::None());
    restore(malformedJson, "<Python value=\"" + encode("{") + "\" encoded=\"yes\" json=\"yes\"/>");
    EXPECT_TRUE(malformedJson.getValue().isNone());
    EXPECT_EQ(save(malformedJson), nullValue + "\n");

    App::PropertyPythonObject standalone;
    restore(standalone, original);
    EXPECT_EQ(save(standalone), original + "\n");
    standalone.setValue(Py::None());
    EXPECT_EQ(save(standalone), nullValue + "\n");
}

TEST(PropertyPythonObject, RestoreFailurePreservesObjectMarkers)
{
    tests::initApplication();
    XERCES_CPP_NAMESPACE::XMLPlatformUtils::Initialize();
    Base::PyGILStateLocker lock;

    auto restore = [](App::PropertyPythonObject& property, const std::string& xml) {
        std::stringstream data;
        data << "<Property>" << xml << "</Property>";
        Base::XMLReader reader("Document.xml", data);
        property.Restore(reader);
    };
    auto save = [](const App::PropertyPythonObject& property) {
        Base::StringWriter writer;
        property.Save(writer);
        return writer.getString();
    };
    auto encode = [](const std::string& value) {
        return Base::base64_encode(
            reinterpret_cast<const unsigned char*>(value.data()),
            value.size()
        );
    };

    const std::string missingModule = "_freecad_test_issue986_markers_missing_addon";
    const std::string state = R"({"kind": "marked"})";
    const std::string prefix = "<Python value=\"" + encode(state)
        + "\" encoded=\"yes\" module=\"" + missingModule + "\" class=\"Demo\"";
    const std::string markedXml = prefix + " object=\"yes\" vobject=\"yes\"/>";
    const std::string unmarkedXml = prefix + "/>";
    const std::string disabledXml = prefix + " object=\"no\" vobject=\"no\"/>";
    const std::string nullValue = "<Python value=\"bnVsbA==\" encoded=\"yes\" json=\"yes\"/>";

    const std::string docName = App::GetApplication().getUniqueDocumentName("Issue986Markers");
    App::Document* doc = App::GetApplication().newDocument(docName.c_str());
    ASSERT_NE(doc, nullptr);
    struct DocumentGuard
    {
        App::Document* doc;
        ~DocumentGuard()
        {
            if (doc) {
                App::GetApplication().closeDocument(doc->getName());
            }
        }
    } docGuard {doc};
    auto* object = doc->addObject("App::FeatureTest", "MarkerTarget");
    ASSERT_NE(object, nullptr);
    auto* propertyPtr = dynamic_cast<App::PropertyPythonObject*>(
        object->addDynamicProperty("App::PropertyPythonObject", "Proxy")
    );
    ASSERT_NE(propertyPtr, nullptr);
    auto& property = *propertyPtr;

    restore(property, markedXml);
    ASSERT_TRUE(property.getValue().isNone());
    ASSERT_EQ(save(property), markedXml + "\n");

    restore(property, disabledXml);
    ASSERT_TRUE(property.getValue().isNone());
    ASSERT_EQ(save(property), unmarkedXml + "\n");

    restore(property, markedXml);
    std::unique_ptr<App::Property> copy(property.Copy());
    auto* copied = dynamic_cast<App::PropertyPythonObject*>(copy.get());
    ASSERT_NE(copied, nullptr);
    EXPECT_EQ(save(*copied), markedXml + "\n");

    App::PropertyPythonObject pasted;
    pasted.Paste(*copied);
    EXPECT_EQ(save(pasted), markedXml + "\n");
    App::PropertyPythonObject replacement;
    replacement.setValue(Py::None());
    pasted.Paste(replacement);
    EXPECT_EQ(save(pasted), nullValue + "\n");

    property.setValue(Py::None());
    EXPECT_EQ(save(property), nullValue + "\n");

    const std::string liveModule = "_freecad_test_issue986_markers";
    PyObject* module = PyImport_AddModule(liveModule.c_str());
    ASSERT_NE(module, nullptr);
    struct ModuleCleanup
    {
        const char* name;
        ~ModuleCleanup()
        {
            PyDict_DelItemString(PyImport_GetModuleDict(), name);
            PyErr_Clear();
        }
    } cleanup {liveModule.c_str()};
    PyObject* dict = PyModule_GetDict(module);
    PyObject* result = PyRun_String(
        "class Demo:\n"
        "    def loads(self, state):\n"
        "        self.state = state\n"
        "    def dumps(self):\n"
        "        return self.state\n",
        Py_file_input,
        dict,
        dict
    );
    ASSERT_NE(result, nullptr);
    Py_DECREF(result);

    const std::string liveState = R"({"kind": "live"})";
    const std::string liveXml = "<Python value=\"" + encode(liveState)
        + "\" encoded=\"yes\" module=\"" + liveModule
        + "\" class=\"Demo\" object=\"yes\" vobject=\"yes\"/>";
    {
        restore(property, liveXml);
        Py::Object liveValue = property.getValue();
        ASSERT_FALSE(liveValue.isNone());
        EXPECT_TRUE(liveValue.hasAttr("__object__"));
        EXPECT_TRUE(liveValue.hasAttr("__vobject__"));
        EXPECT_FALSE(liveValue.getAttr("__object__").isNone());
        EXPECT_FALSE(liveValue.getAttr("__vobject__").isNone());
        EXPECT_EQ(
            save(property),
            "<Python value=\"" + encode(liveState) + "\" encoded=\"yes\" module=\""
                + liveModule + "\" class=\"Demo\" object=\"yes\"/>\n"
        );
    }
    property.setValue(Py::None());

    const std::string malformedState = "{";
    const std::string malformedXml = "<Python value=\"" + encode(malformedState)
        + "\" encoded=\"yes\" module=\"" + liveModule
        + "\" class=\"Demo\" object=\"yes\" vobject=\"yes\"/>";
    App::PropertyPythonObject malformed;
    restore(malformed, malformedXml);
    EXPECT_TRUE(malformed.getValue().isNone());
    EXPECT_EQ(save(malformed), malformedXml + "\n");

    EXPECT_TRUE(App::GetApplication().closeDocument(doc->getName()));
    docGuard.doc = nullptr;
}

App::Document* RenameProperty::doc {nullptr};

namespace App::TransactionPropertyTest
{
class CountedInteger final: public PropertyInteger
{
    TYPESYSTEM_HEADER_WITH_OVERRIDE();

public:
    CountedInteger()
    {
        ++live;
    }
    ~CountedInteger() override
    {
        --live;
    }

    Property* Copy() const override
    {
        auto* copy = new CountedInteger;
        copy->_lValue = _lValue;
        return copy;
    }

    static inline std::atomic<int> live {0};
};
}  // namespace App::TransactionPropertyTest

TYPESYSTEM_SOURCE(App::TransactionPropertyTest::CountedInteger, App::PropertyInteger)

TEST_F(RenameProperty, clearingUndoReleasesChangedPropertySnapshot)
{
    using App::TransactionPropertyTest::CountedInteger;
    if (CountedInteger::getClassTypeId().isBad()) {
        CountedInteger::init();
    }
    auto* tracked = static_cast<CountedInteger*>(
        varSet->addDynamicProperty("App::TransactionPropertyTest::CountedInteger", "Tracked")
    );
    ASSERT_NE(tracked, nullptr);

    for (bool renameFirst : {false, true}) {
        SCOPED_TRACE(renameFirst ? "rename then change" : "change then rename");
        const int live = CountedInteger::live;
        doc->openTransaction("Change and rename");
        if (renameFirst) {
            EXPECT_TRUE(varSet->renameDynamicProperty(tracked, "Tracked"));
        }
        tracked->setValue(tracked->getValue() + 1);
        if (!renameFirst) {
            EXPECT_TRUE(varSet->renameDynamicProperty(tracked, "Renamed"));
        }
        doc->commitTransaction();
        EXPECT_EQ(CountedInteger::live.load(), live + (renameFirst ? 0 : 1));
        doc->clearUndos();
        EXPECT_EQ(CountedInteger::live.load(), live);
        EXPECT_EQ(varSet->getDynamicPropertyByName(renameFirst ? "Tracked" : "Renamed"), tracked);
    }
}

// Tests whether we can rename a property
TEST_F(RenameProperty, simple)
{
    // Act
    bool isRenamed = varSet->renameDynamicProperty(prop, "NewName");

    // Assert
    EXPECT_TRUE(isRenamed);
    EXPECT_STREQ(varSet->getPropertyName(prop), "NewName");
    EXPECT_EQ(prop->getValue(), value);
    EXPECT_EQ(varSet->getDynamicPropertyByName("Variable"), nullptr);
    EXPECT_EQ(varSet->getDynamicPropertyByName("NewName"), prop);
}

// Tests whether we can rename a property from Python
TEST_F(RenameProperty, fromPython)
{
    // Act
    Base::Interpreter().runString(
        "App.ActiveDocument.getObject('VarSet').renameProperty('Variable', 'NewName')"
    );

    // Assert
    EXPECT_STREQ(varSet->getPropertyName(prop), "NewName");
    EXPECT_EQ(prop->getValue(), value);
    EXPECT_EQ(varSet->getDynamicPropertyByName("Variable"), nullptr);
    EXPECT_EQ(varSet->getDynamicPropertyByName("NewName"), prop);
}

// Tests whether we can rename a property in a chain
TEST_F(RenameProperty, chain)
{
    // Act 1
    bool isRenamed = varSet->renameDynamicProperty(prop, "Name1");

    // Assert 1
    EXPECT_TRUE(isRenamed);
    EXPECT_STREQ(varSet->getPropertyName(prop), "Name1");
    EXPECT_EQ(varSet->getDynamicPropertyByName("Variable"), nullptr);
    EXPECT_EQ(varSet->getDynamicPropertyByName("Name1"), prop);

    // Act 2
    auto prop1 = freecad_cast<App::PropertyInteger*>(varSet->getDynamicPropertyByName("Name1"));
    isRenamed = varSet->renameDynamicProperty(prop1, "Name2");

    // Assert 2
    EXPECT_TRUE(isRenamed);
    EXPECT_EQ(prop, prop1);
    EXPECT_STREQ(varSet->getPropertyName(prop1), "Name2");
    EXPECT_EQ(varSet->getDynamicPropertyByName("Name1"), nullptr);
    EXPECT_EQ(varSet->getDynamicPropertyByName("Name2"), prop1);
}

// Tests whether we can rename a static property
TEST_F(RenameProperty, staticProperty)
{
    // Arrange
    App::Property* prop = varSet->getPropertyByName("Label");

    // Act
    bool isRenamed = varSet->renameDynamicProperty(prop, "MyLabel");

    // Assert
    EXPECT_FALSE(isRenamed);
    EXPECT_STREQ(varSet->getPropertyName(prop), "Label");
    EXPECT_EQ(varSet->getDynamicPropertyByName("MyLabel"), nullptr);
}

// Tests whether we can rename a static property from Python
TEST_F(RenameProperty, staticPropertyFromPython)
{
    // Arrange
    App::Property* prop = varSet->getPropertyByName("Label");

    // Act / Assert
    EXPECT_THROW(
        Base::Interpreter().runString(
            "App.ActiveDocument.getObject('VarSet006').renameProperty('Label', 'NewName')"
        ),
        Base::Exception
    );

    // Assert
    EXPECT_STREQ(varSet->getPropertyName(prop), "Label");
    EXPECT_EQ(varSet->getDynamicPropertyByName("NewName"), nullptr);
}

// Tests whether we can rename a locked property
TEST_F(RenameProperty, lockedProperty)
{
    // Arrange
    prop->setStatus(App::Property::LockDynamic, true);

    // Act / Assert
    EXPECT_THROW(varSet->renameDynamicProperty(prop, "NewName"), Base::RuntimeError);

    // Assert
    EXPECT_STREQ(varSet->getPropertyName(prop), "Variable");
    EXPECT_EQ(prop->getValue(), value);
    EXPECT_EQ(varSet->getDynamicPropertyByName("Variable"), prop);
    EXPECT_EQ(varSet->getDynamicPropertyByName("NewName"), nullptr);
}

// Tests whether we can rename to a property that already exists
TEST_F(RenameProperty, toExistingProperty)
{
    // Arrange
    App::Property* prop2 = varSet->addDynamicProperty("App::PropertyInteger", "Variable2", "Variables");

    // Act / Assert
    EXPECT_THROW(varSet->renameDynamicProperty(prop2, "Variable"), Base::NameError);

    // Assert
    EXPECT_STREQ(varSet->getPropertyName(prop), "Variable");
    EXPECT_STREQ(varSet->getPropertyName(prop2), "Variable2");
    EXPECT_EQ(prop->getValue(), value);
    EXPECT_EQ(varSet->getDynamicPropertyByName("Variable"), prop);
    EXPECT_EQ(varSet->getDynamicPropertyByName("Variable2"), prop2);
}

// Tests whether we can rename to a property that is invalid
TEST_F(RenameProperty, toInvalidProperty)
{
    // Act / Assert
    EXPECT_THROW(varSet->renameDynamicProperty(prop, "0Variable"), Base::NameError);

    // Assert
    EXPECT_STREQ(varSet->getPropertyName(prop), "Variable");
    EXPECT_EQ(prop->getValue(), value);
    EXPECT_EQ(varSet->getDynamicPropertyByName("Variable"), prop);
    EXPECT_EQ(varSet->getDynamicPropertyByName("0Variable"), nullptr);
}

// Tests whether we can rename a property that is used in an expression in the same container
TEST_F(RenameProperty, updateExpressionSameContainer)
{
    // Arrange
    const auto* prop2 = freecad_cast<App::PropertyInteger*>(
        varSet->addDynamicProperty("App::PropertyInteger", "Variable2", "Variables")
    );

    App::ObjectIdentifier path(*prop2);
    std::shared_ptr<App::Expression> expr(App::Expression::parse(varSet, "Variable"));
    varSet->setExpression(path, expr);
    varSet->ExpressionEngine.execute();

    // Assert before the rename
    EXPECT_EQ(prop->getValue(), value);
    EXPECT_EQ(prop2->getValue(), value);

    // Act
    bool isRenamed = varSet->renameDynamicProperty(prop, "NewName");
    varSet->ExpressionEngine.execute();

    // Assert after the rename
    EXPECT_TRUE(isRenamed);
    EXPECT_STREQ(varSet->getPropertyName(prop), "NewName");
    EXPECT_EQ(prop->getValue(), value);
    EXPECT_EQ(varSet->getDynamicPropertyByName("Variable"), nullptr);
    EXPECT_EQ(varSet->getDynamicPropertyByName("NewName"), prop);
    EXPECT_EQ(prop2->getValue(), value);
}

// Tests whether we can rename a property that is used in an expression in a different container
TEST_F(RenameProperty, updateExpressionDifferentContainer)
{
    // Arrange
    auto* varSet2 = freecad_cast<App::VarSet*>(doc->addObject("App::VarSet", "VarSet2"));
    const auto* prop2 = freecad_cast<App::PropertyInteger*>(
        varSet2->addDynamicProperty("App::PropertyInteger", "Variable2", "Variables")
    );

    App::ObjectIdentifier path(*prop2);
    std::shared_ptr<App::Expression> expr(App::Expression::parse(varSet, "VarSet.Variable"));
    varSet2->setExpression(path, expr);
    varSet2->ExpressionEngine.execute();

    // Assert before the rename
    EXPECT_EQ(prop->getValue(), value);
    EXPECT_EQ(prop2->getValue(), value);

    // Act
    bool isRenamed = varSet->renameDynamicProperty(prop, "NewName");
    varSet2->ExpressionEngine.execute();

    // Assert after the rename
    EXPECT_TRUE(isRenamed);
    EXPECT_STREQ(varSet->getPropertyName(prop), "NewName");
    EXPECT_EQ(prop->getValue(), value);
    EXPECT_EQ(varSet->getDynamicPropertyByName("Variable"), nullptr);
    EXPECT_EQ(varSet->getDynamicPropertyByName("NewName"), prop);
    EXPECT_EQ(prop2->getValue(), value);

    // Tear down
    doc->removeObject(varSet2->getNameInDocument());
}

// Tests whether we can rename a property that is used in an expression in a different document
TEST_F(RenameProperty, updateExpressionDifferentDocument)
{
    // Arrange
    std::string docName = App::GetApplication().getUniqueDocumentName("test2");
    App::Document* doc2 = App::GetApplication().newDocument(docName.c_str(), "testUser");

    auto* varSet2 = freecad_cast<App::VarSet*>(doc2->addObject("App::VarSet", "VarSet2"));
    const auto* prop2 = freecad_cast<App::PropertyInteger*>(
        varSet2->addDynamicProperty("App::PropertyInteger", "Variable2", "Variables")
    );

    App::ObjectIdentifier path(*prop2);
    std::shared_ptr<App::Expression> expr(App::Expression::parse(varSet, "test#VarSet.Variable"));
    doc->saveAs("test.FCStd");
    doc2->saveAs("test2.FCStd");
    varSet2->setExpression(path, expr);
    varSet2->ExpressionEngine.execute();

    // Assert before the rename
    EXPECT_EQ(prop->getValue(), value);
    EXPECT_EQ(prop2->getValue(), value);

    // Act
    bool isRenamed = varSet->renameDynamicProperty(prop, "NewName");
    varSet2->ExpressionEngine.execute();

    // Assert after the rename
    EXPECT_TRUE(isRenamed);
    EXPECT_STREQ(varSet->getPropertyName(prop), "NewName");
    EXPECT_EQ(prop->getValue(), value);
    EXPECT_EQ(varSet->getDynamicPropertyByName("Variable"), nullptr);
    EXPECT_EQ(varSet->getDynamicPropertyByName("NewName"), prop);
    EXPECT_EQ(prop2->getValue(), value);

    // Tear down
    doc2->removeObject(varSet2->getNameInDocument());
    App::GetApplication().closeDocument(doc2->getName());
}

// Test if we can rename a property which value is the result of an expression
TEST_F(RenameProperty, withExpression)
{
    // Arrange
    auto* prop2 = freecad_cast<App::PropertyInteger*>(
        varSet->addDynamicProperty("App::PropertyInteger", "Variable2", "Variables")
    );
    prop2->setValue(value);

    App::ObjectIdentifier path(*prop);
    std::shared_ptr<App::Expression> expr(App::Expression::parse(varSet, "Variable2"));
    varSet->setExpression(path, expr);
    varSet->ExpressionEngine.execute();

    // Assert before the rename
    EXPECT_EQ(prop2->getValue(), value);
    EXPECT_EQ(prop->getValue(), value);

    // Act
    bool isRenamed = varSet->renameDynamicProperty(prop, "NewName");
    varSet->ExpressionEngine.execute();

    // Assert after the rename
    EXPECT_TRUE(isRenamed);
    EXPECT_STREQ(varSet->getPropertyName(prop), "NewName");
    EXPECT_EQ(prop->getValue(), value);
    EXPECT_EQ(varSet->getDynamicPropertyByName("Variable"), nullptr);
    EXPECT_EQ(varSet->getDynamicPropertyByName("NewName"), prop);

    // Act
    prop2->setValue(value + 1);
    varSet->ExpressionEngine.execute();

    // Assert
    EXPECT_EQ(prop2->getValue(), value + 1);
    EXPECT_EQ(prop->getValue(), value + 1);
}

// Tests whether we can rename a property and undo it
TEST_F(RenameProperty, undo)
{
    // Act
    bool isRenamed = false;
    {
        doc->openTransaction("Rename Property");
        isRenamed = varSet->renameDynamicProperty(prop, "NewName");
        doc->commitTransaction();
    }

    // Assert
    EXPECT_TRUE(isRenamed);
    EXPECT_STREQ(varSet->getPropertyName(prop), "NewName");
    EXPECT_EQ(prop->getValue(), value);
    EXPECT_EQ(varSet->getDynamicPropertyByName("Variable"), nullptr);
    EXPECT_EQ(varSet->getDynamicPropertyByName("NewName"), prop);

    // Act: Undo the rename
    bool undone = doc->undo();

    // Assert: The property should be back to its original name and value
    EXPECT_TRUE(undone);
    EXPECT_STREQ(varSet->getPropertyName(prop), "Variable");
    EXPECT_EQ(prop->getValue(), value);
    EXPECT_EQ(varSet->getDynamicPropertyByName("Variable"), prop);
    EXPECT_EQ(varSet->getDynamicPropertyByName("NewName"), nullptr);
}


// Tests whether we can rename a property, undo, and redo it
TEST_F(RenameProperty, redo)
{
    // Act
    bool isRenamed = false;
    {
        doc->openTransaction("Rename Property");
        isRenamed = varSet->renameDynamicProperty(prop, "NewName");
        doc->commitTransaction();
    }

    // Assert
    EXPECT_TRUE(isRenamed);
    EXPECT_STREQ(varSet->getPropertyName(prop), "NewName");
    EXPECT_EQ(prop->getValue(), value);
    EXPECT_EQ(varSet->getDynamicPropertyByName("Variable"), nullptr);
    EXPECT_EQ(varSet->getDynamicPropertyByName("NewName"), prop);

    // Act: Undo the rename
    bool undone = doc->undo();

    // Assert: The property should be back to its original name and value
    EXPECT_TRUE(undone);
    EXPECT_STREQ(varSet->getPropertyName(prop), "Variable");
    EXPECT_EQ(prop->getValue(), value);
    EXPECT_EQ(varSet->getDynamicPropertyByName("Variable"), prop);
    EXPECT_EQ(varSet->getDynamicPropertyByName("NewName"), nullptr);

    // Act: Redo the rename
    bool redone = doc->redo();
    EXPECT_TRUE(redone);
    EXPECT_STREQ(varSet->getPropertyName(prop), "NewName");
    EXPECT_EQ(prop->getValue(), value);
    EXPECT_EQ(varSet->getDynamicPropertyByName("Variable"), nullptr);
    EXPECT_EQ(varSet->getDynamicPropertyByName("NewName"), prop);
}

/*
 * For these tests we have the following variables that correspond to the
 * following names:
 *
 * The documents:
 * - doc1: "test"
 * - doc2: "test1"
 *
 * The VarSet objects in doc1 are:
 * - varSet1Doc1: "VarSet"
 * - varSet2Doc1: "VarSet001"
 *
 * The VarSet object in doc2 is:
 * - varSetDoc2: "VarSet"
 *
 * The property to move:
 * - prop: "Variable" and is an integer with value 123 and is initially in varSet1Doc1.
 */

void MoveProperty::assertMovedProperty(App::Property* property, App::DocumentObject* target)

{
    ASSERT_TRUE(property != nullptr);
    EXPECT_EQ(property->getContainer(), target);
    EXPECT_EQ(varSet1Doc1->getDynamicPropertyByName("Variable"), nullptr);

    auto* movedPropWithType = freecad_cast<App::PropertyInteger*>(
        target->getDynamicPropertyByName("Variable")
    );
    ASSERT_TRUE(movedPropWithType != nullptr);
    EXPECT_EQ(movedPropWithType->getValue(), value);
}

// Helper function to test moving a property
void MoveProperty::testMoveProperty(App::DocumentObject* target)
{
    // Act
    App::Property* movedProp = varSet1Doc1->moveDynamicProperty(prop, target);

    assertMovedProperty(movedProp, target);
    // Assert
}

// Tests whether we can move a property to a different container
// test#VarSet.Variable -> test#VarSet001.Variable
TEST_F(MoveProperty, simple)
{
    testMoveProperty(varSet2Doc1);
}

// Tests whether we can move a property to a container in a different document
// test#VarSet.Variable -> test1#VarSet.Variable
TEST_F(MoveProperty, otherDoc)
{
    testMoveProperty(varSetDoc2);
}

// Tests whether we can move a static property
// test#Cube.Length -> FAIL
TEST_F(MoveProperty, staticProperty)
{
    // Arrange
    App::DocumentObject* cube = doc1->addObject("Part::Box", "Cube");
    App::Property* prop = cube->getPropertyByName("Length");

    // Act
    EXPECT_THROW(varSet1Doc1->moveDynamicProperty(prop, varSet2Doc1), Base::RuntimeError);

    // Assert
    EXPECT_EQ(cube->getPropertyByName("Length"), prop);
    EXPECT_EQ(varSet2Doc1->getDynamicPropertyByName("Length"), nullptr);

    // Tear down
    doc1->removeObject(cube->getNameInDocument());
}

// Tests whether we can move a static property
// test#VarSet.Variable (locked) -> FAIL
TEST_F(MoveProperty, lockedProperty)
{
    // Arrange
    prop->setStatus(App::Property::LockDynamic, true);

    // Act / Assert
    EXPECT_THROW(varSet1Doc1->moveDynamicProperty(prop, varSet2Doc1), Base::RuntimeError);
    EXPECT_EQ(varSet1Doc1->getPropertyByName("Variable"), prop);
}

// Tests whether we can move to a property that already exists
// test#VarSet.Variable -> test#VarSet001.Variable (already existing): FAIL
TEST_F(MoveProperty, toExistingProperty)
{
    // Arrange
    App::Property* prop2
        = varSet2Doc1->addDynamicProperty("App::PropertyInteger", "Variable", "Variables");

    // Act / Assert
    EXPECT_THROW(varSet1Doc1->moveDynamicProperty(prop, varSet2Doc1), Base::NameError);

    EXPECT_EQ(varSet1Doc1->getPropertyByName("Variable"), prop);
    EXPECT_EQ(varSet2Doc1->getPropertyByName("Variable"), prop2);
}

void MoveProperty::testMovePropertyExpressionWithAct(
    App::DocumentObject* sourceProp2,
    App::DocumentObject* target,
    const char* exprString,
    const std::function<App::Property*()>& act
)
{
    // Arrange
    const auto* prop2 = freecad_cast<App::PropertyInteger*>(
        sourceProp2->addDynamicProperty("App::PropertyInteger", "Variable2", "Variables")
    );

    App::ObjectIdentifier path(*prop2);
    std::shared_ptr<App::Expression> expr(App::Expression::parse(varSet1Doc1, "Variable"));
    doc1->saveAs("test.FCStd");
    doc2->saveAs("test1.FCStd");

    sourceProp2->setExpression(path, expr);
    sourceProp2->ExpressionEngine.execute();

    // Assert before the move
    EXPECT_EQ(prop->getValue(), value);
    EXPECT_EQ(prop2->getValue(), value);

    // Act
    App::Property* movedProp = act();
    sourceProp2->ExpressionEngine.execute();

    // Assert after the move
    ASSERT_TRUE(movedProp != nullptr);
    EXPECT_EQ(varSet1Doc1->getPropertyByName("Variable"), nullptr);

    auto* movedPropWithType = freecad_cast<App::PropertyInteger*>(
        target->getDynamicPropertyByName("Variable")
    );
    ASSERT_TRUE(movedPropWithType != nullptr);
    EXPECT_EQ(movedPropWithType->getValue(), value);
    EXPECT_STREQ(
        sourceProp2->ExpressionEngine.getExpressions().begin()->second->toString().c_str(),
        exprString
    );
}

void MoveProperty::testMovePropertyExpression(
    App::DocumentObject* sourceProp2,
    App::DocumentObject* target,
    const char* exprString
)
{
    auto act = [this, target]() -> App::Property* {
        return varSet1Doc1->moveDynamicProperty(prop, target);
    };
    testMovePropertyExpressionWithAct(sourceProp2, target, exprString, act);
}

// Tests whether we can move a property that is used in an expression in the
// originating container
// test#VarSet.Variable -> test#VarSet001.Variable where
// test#VarSet.Variable2 = Variable -> test#VarSet.Variable2 = VarSet001.Variable
TEST_F(MoveProperty, updateExpressionOriginatingContainer)
{
    testMovePropertyExpression(varSet1Doc1, varSet2Doc1, "VarSet001.Variable");
}

// Tests whether we can move a property that is used in an expression in the
// target container
// test#VarSet.Variable -> test#VarSet001.Variable where
// test#VarSet001.Variable2 = VarSet.Variable -> test#VarSet001.Variable2 = Variable
TEST_F(MoveProperty, updateExpressionTargetContainer)
{
    testMovePropertyExpression(varSet2Doc1, varSet2Doc1, "Variable");
}

// Tests whether we can move a property to another document that is used in an
// expression in the originating container
// test#VarSet.Variable -> test1#VarSet.Variable where
// test#VarSet.Variable2 = Variable -> test#VarSet.Variable2 = test1#VarSet.Variable
TEST_F(MoveProperty, updateExpressionOriginatingContainerOtherDoc)
{
    testMovePropertyExpression(varSet1Doc1, varSetDoc2, "test1#VarSet.Variable");
}

// Tests whether we can move a property to another document that is used in an
// expression in the target container
// test#VarSet.Variable -> test1#VarSet.Variable where
// test1#VarSet.Variable2 = test#VarSet.Variable -> test1#VarSet.Variable2 = Variable
TEST_F(MoveProperty, updateExpressionTargetContainerOtherDoc)
{
    testMovePropertyExpression(varSetDoc2, varSetDoc2, "Variable");
}

// Tests whether we can move a property that obtains its value from an expression.
// test#VarSet.Variable -> test#VarSet001.Variable where
// test#VarSet.Variable = Variable2 -> test#VarSet001.Variable = VarSet.Variable2
TEST_F(MoveProperty, updateExpressionMovedProp)
{
    // Arrange
    auto* prop2 = freecad_cast<App::PropertyInteger*>(
        varSet1Doc1->addDynamicProperty("App::PropertyInteger", "Variable2", "Variables")
    );
    int valueVar2 = 10;
    prop2->setValue(valueVar2);

    App::ObjectIdentifier path(*prop);
    std::shared_ptr<App::Expression> expr(App::Expression::parse(varSet1Doc1, "Variable2"));
    varSet1Doc1->setExpression(path, expr);
    varSet1Doc1->ExpressionEngine.execute();

    // Assert before the move
    EXPECT_EQ(prop->getValue(), valueVar2);
    EXPECT_EQ(prop2->getValue(), valueVar2);

    // Act
    App::Property* movedProp = nullptr;
    movedProp = varSet1Doc1->moveDynamicProperty(prop, varSet2Doc1);
    varSet1Doc1->ExpressionEngine.execute();
    varSet2Doc1->ExpressionEngine.execute();

    // Assert after the move
    ASSERT_TRUE(movedProp != nullptr);
    EXPECT_EQ(varSet1Doc1->getPropertyByName("Variable"), nullptr);
    EXPECT_EQ(varSet1Doc1->ExpressionEngine.getExpressions().size(), 0);

    auto* movedPropWithType = freecad_cast<App::PropertyInteger*>(
        varSet2Doc1->getDynamicPropertyByName("Variable")
    );
    ASSERT_TRUE(movedPropWithType != nullptr);
    EXPECT_EQ(movedPropWithType->getValue(), valueVar2);

    std::map<App::ObjectIdentifier, const App::Expression*> expressions
        = varSet2Doc1->ExpressionEngine.getExpressions();
    ASSERT_EQ(expressions.size(), 1);
    EXPECT_STREQ(expressions.begin()->first.getPropertyName().c_str(), "Variable");
    EXPECT_STREQ(expressions.begin()->second->toString().c_str(), "VarSet.Variable2");
}

void MoveProperty::testUndoProperty(App::DocumentObject* target)
{
    // Act
    App::Property* movedProp = nullptr;
    {
        doc1->openTransaction("Move Property");
        movedProp = varSet1Doc1->moveDynamicProperty(prop, target);
        doc1->commitTransaction();
    }

    // Assert
    assertMovedProperty(movedProp, target);

    // Act: Undo the move
    bool undone = doc1->undo();

    // Assert: The property should be back to its original container and value
    EXPECT_TRUE(undone);
    auto* originalProp = freecad_cast<App::PropertyInteger*>(
        varSet1Doc1->getDynamicPropertyByName("Variable")
    );
    ASSERT_TRUE(originalProp != nullptr);
    EXPECT_EQ(originalProp->getValue(), value);
    EXPECT_EQ(target->getPropertyByName("Variable"), nullptr);
}

// Tests whether we can move a property and undo it
// test#VarSet.Variable -> test#VarSet001.Variable and back
TEST_F(MoveProperty, undo)
{
    testUndoProperty(varSet2Doc1);
}

// Tests whether we can move a property to a container in a different document
// test#VarSet.Variable -> test1#VarSet.Variable and back
TEST_F(MoveProperty, undoOtherDoc)
{
    testUndoProperty(varSetDoc2);
}

void MoveProperty::testUndoMovePropertyExpression(
    App::DocumentObject* sourceProp2,
    App::DocumentObject* target,
    const char* exprString,
    const char* exprStringAfterUndo
)
{
    // Arrange
    auto act = [this, target] {
        App::Property* movedProp = nullptr;
        {
            doc1->openTransaction("Move Property");
            movedProp = varSet1Doc1->moveDynamicProperty(prop, target);
            doc1->commitTransaction();
        }
        return movedProp;
    };


    testMovePropertyExpressionWithAct(sourceProp2, target, exprString, act);

    // Act: Undo the move
    bool undone = doc1->undo();

    doc1->recompute();
    doc2->recompute();
    sourceProp2->ExpressionEngine.execute();

    // Assert
    EXPECT_TRUE(undone);
    auto* originalProp = freecad_cast<App::PropertyInteger*>(
        varSet1Doc1->getDynamicPropertyByName("Variable")
    );
    ASSERT_TRUE(originalProp != nullptr);
    EXPECT_EQ(originalProp->getValue(), value);
    EXPECT_STREQ(
        sourceProp2->ExpressionEngine.getExpressions().begin()->second->toString().c_str(),
        exprStringAfterUndo
    );

    EXPECT_EQ(target->getPropertyByName("Variable"), nullptr);
}

// Tests whether we can undo a move of a property that is used in an expression
// in the originating container.
//
// test#VarSet.Variable -> test#VarSet001.Variable where
// test#VarSet.Variable2 = Variable -> test#VarSet.Variable2 = VarSet001.Variable
// and back
TEST_F(MoveProperty, undoExpressionOriginatingContainer)
{
    testUndoMovePropertyExpression(varSet1Doc1, varSet2Doc1, "VarSet001.Variable", "Variable");
}

// Tests whether we can undo a move of a property that is used in an expression
// in the target container.
//
// test#VarSet.Variable -> test#VarSet001.Variable where
// test#VarSet001.Variable2 = VarSet.Variable -> test#VarSet001.Variable2 = Variable
// and back
TEST_F(MoveProperty, undoExpressionTargetContainer)
{
    testUndoMovePropertyExpression(varSet2Doc1, varSet2Doc1, "Variable", "VarSet.Variable");
}

// Tests whether we can undo a move of a property that is used in an expression
// in the originating container.
//
// test#VarSet.Variable -> test1#VarSet.Variable where
// test#VarSet.Variable2 = Variable -> test#VarSet.Variable2 = test1#VarSet.Variable
// and back
TEST_F(MoveProperty, undoExpressionOriginatingContainerOtherDoc)
{
    testUndoMovePropertyExpression(varSet1Doc1, varSetDoc2, "test1#VarSet.Variable", "Variable");
}

// Tests whether we can undo a move of a property that is used in an expression
// in the target container.
//
// test#VarSet.Variable -> test1#VarSet.Variable where
// test1#VarSet.Variable2 = test#VarSet.Variable -> test1#VarSet.Variable2 = Variable
// and back
TEST_F(MoveProperty, undoExpressionTargetContainerOtherDoc)
{
    testUndoMovePropertyExpression(varSetDoc2, varSetDoc2, "Variable", "test#VarSet.Variable");
}

// Tests whether we can undo and redo a property move
//
// test#VarSet.Variable -> test#VarSet001.Variable and back and back again.
TEST_F(MoveProperty, redoSimple)
{
    testUndoProperty(varSet2Doc1);
    // Act: Redo the move
    bool redone = doc1->redo();

    // Assert: The property should be moved to the new container again
    EXPECT_TRUE(redone);
    App::Property* movedPropWithType = freecad_cast<App::PropertyInteger*>(
        varSet2Doc1->getDynamicPropertyByName("Variable")
    );
    assertMovedProperty(movedPropWithType, varSet2Doc1);
}

// Tests whether we can undo and redo a property move to a different document
//
// test#VarSet.Variable -> test1#VarSet001.Variable and back and back again.
TEST_F(MoveProperty, redoOtherDoc)
{
    testUndoProperty(varSetDoc2);

    // Act: Redo the move
    bool redone = doc1->redo();
    doc1->recompute();
    doc2->recompute();

    // Assert: The property should be moved to the new container again
    EXPECT_TRUE(redone);
    App::Property* movedPropWithType = freecad_cast<App::PropertyInteger*>(
        varSetDoc2->getDynamicPropertyByName("Variable")
    );
    assertMovedProperty(movedPropWithType, varSetDoc2);
}

void MoveProperty::testRedoMovePropertyExpression(
    App::DocumentObject* sourceProp2,
    App::DocumentObject* target,
    const char* exprString,
    const char* exprStringAfterUndo
)
{
    testUndoMovePropertyExpression(sourceProp2, target, exprString, exprStringAfterUndo);

    bool redone = doc1->redo();
    doc1->recompute();
    doc2->recompute();
    sourceProp2->ExpressionEngine.execute();

    // Assert: The property should be moved to the target container again
    EXPECT_TRUE(redone);
    auto* movedPropWithType = freecad_cast<App::PropertyInteger*>(
        target->getDynamicPropertyByName("Variable")
    );
    ASSERT_TRUE(movedPropWithType != nullptr);
    EXPECT_EQ(movedPropWithType->getValue(), value);
    EXPECT_STREQ(
        sourceProp2->ExpressionEngine.getExpressions().begin()->second->toString().c_str(),
        exprString
    );
}

// Tests whether we can undo and redo a move of a property that is used in an
// expression in the originating container.
//
// test#VarSet.Variable -> test#VarSet001.Variable where
// test#VarSet.Variable2 = Variable -> test#VarSet.Variable2 = VarSet001.Variable
// and back and back again.
TEST_F(MoveProperty, redoExpressionOriginatingContainer)
{
    testRedoMovePropertyExpression(varSet1Doc1, varSet2Doc1, "VarSet001.Variable", "Variable");
}

// Tests whether we can undo and redo a move of a property that is used in an expression
// in the target container.
//
// test#VarSet.Variable -> test#VarSet001.Variable where
// test#VarSet001.Variable2 = VarSet.Variable -> test#VarSet001.Variable2 = Variable
// and back and back again.
TEST_F(MoveProperty, redoExpressionTargetContainer)
{
    testRedoMovePropertyExpression(varSet2Doc1, varSet2Doc1, "Variable", "VarSet.Variable");
}

// Tests whether we can undo and redo a move of a property that is used in an
// expression in the originating container.
//
// test#VarSet.Variable -> test1#VarSet.Variable where
// test#VarSet.Variable2 = Variable -> test#VarSet.Variable2 = test1#VarSet.Variable
// and back and back again.
TEST_F(MoveProperty, redoExpressionOriginatingContainerOtherDoc)
{
    testRedoMovePropertyExpression(varSet1Doc1, varSetDoc2, "test1#VarSet.Variable", "Variable");
}

// Tests whether we can undo and redo a move of a property that is used in an
// expression in the target container.
//
// test#VarSet.Variable -> test1#VarSet.Variable where
// test1#VarSet.Variable2 = test#VarSet.Variable -> test1#VarSet.Variable2 = Variable
// and back and back again
TEST_F(MoveProperty, redoExpressionTargetContainerOtherDoc)
{
    testRedoMovePropertyExpression(varSetDoc2, varSetDoc2, "Variable", "test#VarSet.Variable");
}

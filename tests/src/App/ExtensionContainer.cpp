// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <QScopeGuard>
#include <string>

#include <src/App/InitApplication.h>

#include <App/Application.h>
#include <App/Document.h>
#include <App/DocumentObject.h>
#include <App/Extension.h>
#include <App/ExtensionContainer.h>
#include <App/ExtensionContainerPy.h>
#include <Base/Interpreter.h>

namespace ExtensionContainerPyTestInternal
{

struct TestExtensionPyObject
{
    PyObject_HEAD
};

PyObject* getRuntimeErrorAttr(PyObject* /*self*/, void* /*closure*/)
{
    PyErr_SetString(PyExc_RuntimeError, "extension getter failed");
    return nullptr;
}

PyObject* getImportErrorAttr(PyObject* /*self*/, void* /*closure*/)
{
    PyErr_SetString(PyExc_ImportError, "missing helper module");
    return nullptr;
}

PyObject* getAttributeErrorAttr(PyObject* /*self*/, void* /*closure*/)
{
    PyErr_SetString(PyExc_AttributeError, "getter attribute error");
    return nullptr;
}

PyObject* getGoodAttr(PyObject* /*self*/, void* /*closure*/)
{
    return PyUnicode_FromString("extension-value");
}

PyObject* pingMethod(PyObject* /*self*/, PyObject* /*args*/)
{
    return PyUnicode_FromString("pong");
}

PyMethodDef primaryMethods[] = {
    {"ping", pingMethod, METH_NOARGS, "Return pong"},
    {nullptr, nullptr, 0, nullptr},
};

PyGetSetDef primaryGetSet[] = {
    {"RuntimeErrorAttr", getRuntimeErrorAttr, nullptr, "Raises RuntimeError", nullptr},
    {"ImportErrorAttr", getImportErrorAttr, nullptr, "Raises ImportError", nullptr},
    {"AttributeErrorAttr", getAttributeErrorAttr, nullptr, "Raises AttributeError", nullptr},
    {"GoodAttr", getGoodAttr, nullptr, "Returns string value", nullptr},
    {nullptr, nullptr, nullptr, nullptr, nullptr},
};

PyObject* getFallbackAttr(PyObject* /*self*/, void* /*closure*/)
{
    return PyUnicode_FromString("fallback-value");
}

PyObject* getSecondAttr(PyObject* /*self*/, void* /*closure*/)
{
    return PyUnicode_FromString("second-value");
}

PyObject* secondPingMethod(PyObject* /*self*/, PyObject* /*args*/)
{
    return PyUnicode_FromString("second-pong");
}

PyMethodDef secondaryMethods[] = {
    {"secondPing", secondPingMethod, METH_NOARGS, "Return second-pong"},
    {nullptr, nullptr, 0, nullptr},
};

PyGetSetDef secondaryGetSet[] = {
    {"AttributeErrorAttr", getFallbackAttr, nullptr, "Fallback for AttributeError", nullptr},
    {"SecondAttr", getSecondAttr, nullptr, "Returns second-value", nullptr},
    {nullptr, nullptr, nullptr, nullptr, nullptr},
};

#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#endif

PyTypeObject PrimaryExtensionPyType = {
    .ob_base = PyVarObject_HEAD_INIT(nullptr, 0)
    .tp_name = "TestPrimaryExtensionPy",
    .tp_basicsize = sizeof(TestExtensionPyObject),
    .tp_itemsize = 0,
    .tp_flags = Py_TPFLAGS_DEFAULT,
    .tp_doc = "Test primary extension wrapper",
    .tp_methods = primaryMethods,
    .tp_getset = primaryGetSet,
    .tp_new = PyType_GenericNew,
};

PyTypeObject SecondaryExtensionPyType = {
    .ob_base = PyVarObject_HEAD_INIT(nullptr, 0)
    .tp_name = "TestSecondaryExtensionPy",
    .tp_basicsize = sizeof(TestExtensionPyObject),
    .tp_itemsize = 0,
    .tp_flags = Py_TPFLAGS_DEFAULT,
    .tp_doc = "Test secondary extension wrapper",
    .tp_methods = secondaryMethods,
    .tp_getset = secondaryGetSet,
    .tp_new = PyType_GenericNew,
};

#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

class PrimaryTestExtension final: public App::Extension
{
    EXTENSION_PROPERTY_HEADER_WITH_OVERRIDE(PrimaryTestExtension);

public:
    explicit PrimaryTestExtension(bool ownedByContainer = false)
    {
        m_isPythonExtension = ownedByContainer;
        initExtensionType(getExtensionClassTypeId());
    }

    ~PrimaryTestExtension() override
    {
        Base::PyGILStateLocker lock;
        Py_XDECREF(pyObj);
    }

    PyObject* getExtensionPyObject() override
    {
        if (!pyObj) {
            pyObj = PyObject_New(TestExtensionPyObject, &PrimaryExtensionPyType);
        }
        Py_XINCREF(pyObj);
        return reinterpret_cast<PyObject*>(pyObj);
    }

private:
    TestExtensionPyObject* pyObj {nullptr};
};

EXTENSION_PROPERTY_SOURCE(PrimaryTestExtension, App::Extension)

class SecondaryTestExtension final: public App::Extension
{
    EXTENSION_PROPERTY_HEADER_WITH_OVERRIDE(SecondaryTestExtension);

public:
    explicit SecondaryTestExtension(bool ownedByContainer = false)
    {
        m_isPythonExtension = ownedByContainer;
        initExtensionType(getExtensionClassTypeId());
    }

    ~SecondaryTestExtension() override
    {
        Base::PyGILStateLocker lock;
        Py_XDECREF(pyObj);
    }

    PyObject* getExtensionPyObject() override
    {
        ++lookupCount;
        if (!pyObj) {
            pyObj = PyObject_New(TestExtensionPyObject, &SecondaryExtensionPyType);
        }
        Py_XINCREF(pyObj);
        return reinterpret_cast<PyObject*>(pyObj);
    }

    int lookupCount {0};

private:
    TestExtensionPyObject* pyObj {nullptr};
};

EXTENSION_PROPERTY_SOURCE(SecondaryTestExtension, App::Extension)

std::string fetchPyExceptionText(PyObject* expectedType)
{
    PyObject* type {nullptr};
    PyObject* value {nullptr};
    PyObject* traceback {nullptr};
    PyErr_Fetch(&type, &value, &traceback);
    PyErr_NormalizeException(&type, &value, &traceback);

    const bool matches = type && PyErr_GivenExceptionMatches(type, expectedType);
    std::string message;
    if (value) {
        PyObject* str = PyObject_Str(value);
        if (str) {
            const char* utf8 = PyUnicode_AsUTF8(str);
            if (utf8) {
                message = utf8;
            }
            Py_DECREF(str);
        }
    }
    Py_XDECREF(type);
    Py_XDECREF(value);
    Py_XDECREF(traceback);
    EXPECT_TRUE(matches);
    return message;
}

PyObject* callBuiltinHasAttr(PyObject* target, const char* attr)
{
    PyObject* builtins = PyEval_GetBuiltins();
    PyObject* hasattrFunc = PyDict_GetItemString(builtins, "hasattr");
    return PyObject_CallFunction(hasattrFunc, "Os", target, attr);
}

}  // namespace ExtensionContainerPyTestInternal

using namespace ExtensionContainerPyTestInternal;

class ExtensionContainerPyTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
        Base::PyGILStateLocker lock;
        ASSERT_EQ(PyType_Ready(&PrimaryExtensionPyType), 0);
        ASSERT_EQ(PyType_Ready(&SecondaryExtensionPyType), 0);
        if (PrimaryTestExtension::getExtensionClassTypeId().isBad()) {
            PrimaryTestExtension::init();
        }
        if (SecondaryTestExtension::getExtensionClassTypeId().isBad()) {
            SecondaryTestExtension::init();
        }
        ASSERT_LT(
            PrimaryTestExtension::getExtensionClassTypeId(),
            SecondaryTestExtension::getExtensionClassTypeId()
        );
    }

    void SetUp() override
    {
        _docName = App::GetApplication().getUniqueDocumentName("ext_container_test");
        _doc = App::GetApplication().newDocument(_docName.c_str(), "testUser");
    }

    void TearDown() override
    {
        {
            Base::PyGILStateLocker lock;
            PyErr_Clear();
        }
        App::GetApplication().closeDocument(_docName.c_str());
    }

    std::string _docName {};
    App::Document* _doc {nullptr};
};

TEST_F(ExtensionContainerPyTest, PropagatesNonAttributeErrorsFromExtensionGetters)
{
    Base::PyGILStateLocker lock;

    PrimaryTestExtension primary;
    SecondaryTestExtension secondary;
    App::ExtensionContainer container;
    primary.initExtension(&container);
    secondary.initExtension(&container);

    auto* rawPyContainer = new App::ExtensionContainerPy(&container);
    Py::Object pyContainer(rawPyContainer, true);
    auto invalidate = qScopeGuard([rawPyContainer]() { rawPyContainer->setInvalid(); });
    secondary.lookupCount = 0;

    PyObject* runtimeResult = PyObject_GetAttrString(pyContainer.ptr(), "RuntimeErrorAttr");
    EXPECT_EQ(runtimeResult, nullptr);
    Py_XDECREF(runtimeResult);
    ASSERT_NE(PyErr_Occurred(), nullptr);
    EXPECT_EQ(fetchPyExceptionText(PyExc_RuntimeError), "extension getter failed");
    EXPECT_EQ(secondary.lookupCount, 0);

    PyObject* hasattrRuntime = callBuiltinHasAttr(pyContainer.ptr(), "RuntimeErrorAttr");
    EXPECT_EQ(hasattrRuntime, nullptr);
    Py_XDECREF(hasattrRuntime);
    ASSERT_NE(PyErr_Occurred(), nullptr);
    EXPECT_EQ(fetchPyExceptionText(PyExc_RuntimeError), "extension getter failed");
    EXPECT_EQ(secondary.lookupCount, 0);

    PyObject* importResult = PyObject_GetAttrString(pyContainer.ptr(), "ImportErrorAttr");
    EXPECT_EQ(importResult, nullptr);
    Py_XDECREF(importResult);
    ASSERT_NE(PyErr_Occurred(), nullptr);
    EXPECT_EQ(fetchPyExceptionText(PyExc_ImportError), "missing helper module");
    EXPECT_EQ(secondary.lookupCount, 0);

    PyObject* hasattrImport = callBuiltinHasAttr(pyContainer.ptr(), "ImportErrorAttr");
    EXPECT_EQ(hasattrImport, nullptr);
    Py_XDECREF(hasattrImport);
    ASSERT_NE(PyErr_Occurred(), nullptr);
    EXPECT_EQ(fetchPyExceptionText(PyExc_ImportError), "missing helper module");
    EXPECT_EQ(secondary.lookupCount, 0);
}

TEST_F(ExtensionContainerPyTest, PropagatesErrorsThroughDocumentObjectLookup)
{
    Base::PyGILStateLocker lock;

    App::DocumentObject* object = _doc->addObject("App::FeatureTest", "Feature");
    ASSERT_NE(object, nullptr);

    auto* primary = new PrimaryTestExtension(true);
    auto* secondary = new SecondaryTestExtension(true);
    primary->initExtension(object);
    secondary->initExtension(object);

    Py::Object pyObject(object->getPyObject(), true);
    secondary->lookupCount = 0;

    PyObject* runtimeResult = PyObject_GetAttrString(pyObject.ptr(), "RuntimeErrorAttr");
    EXPECT_EQ(runtimeResult, nullptr);
    Py_XDECREF(runtimeResult);
    ASSERT_NE(PyErr_Occurred(), nullptr);
    EXPECT_EQ(fetchPyExceptionText(PyExc_RuntimeError), "extension getter failed");
    EXPECT_EQ(secondary->lookupCount, 0);

    PyObject* hasattrRuntime = callBuiltinHasAttr(pyObject.ptr(), "RuntimeErrorAttr");
    EXPECT_EQ(hasattrRuntime, nullptr);
    Py_XDECREF(hasattrRuntime);
    ASSERT_NE(PyErr_Occurred(), nullptr);
    EXPECT_EQ(fetchPyExceptionText(PyExc_RuntimeError), "extension getter failed");
    EXPECT_EQ(secondary->lookupCount, 0);

    PyObject* label = PyObject_GetAttrString(pyObject.ptr(), "Label");
    ASSERT_NE(label, nullptr);
    EXPECT_STREQ(PyUnicode_AsUTF8(label), "Feature");
    Py_DECREF(label);
}

TEST_F(ExtensionContainerPyTest, ClearsAttributeErrorAndResolvesExtensionAttributes)
{
    Base::PyGILStateLocker lock;

    PrimaryTestExtension primary;
    SecondaryTestExtension secondary;
    App::ExtensionContainer container;
    primary.initExtension(&container);
    secondary.initExtension(&container);

    auto* rawPyContainer = new App::ExtensionContainerPy(&container);
    Py::Object pyContainer(rawPyContainer, true);
    auto invalidate = qScopeGuard([rawPyContainer]() { rawPyContainer->setInvalid(); });

    // Non-method attribute on the first extension must not be clobbered by subsequent extensions.
    PyObject* good = PyObject_GetAttrString(pyContainer.ptr(), "GoodAttr");
    EXPECT_NE(good, nullptr);
    if (good) {
        EXPECT_STREQ(PyUnicode_AsUTF8(good), "extension-value");
        Py_DECREF(good);
    }
    else {
        PyErr_Clear();
    }

    // Missing attribute on the first extension clears AttributeError and resolves on the second.
    PyObject* second = PyObject_GetAttrString(pyContainer.ptr(), "SecondAttr");
    ASSERT_NE(second, nullptr);
    EXPECT_STREQ(PyUnicode_AsUTF8(second), "second-value");
    Py_DECREF(second);

    // Explicit AttributeError from the first extension clears and falls through to the second.
    PyObject* fallback = PyObject_GetAttrString(pyContainer.ptr(), "AttributeErrorAttr");
    ASSERT_NE(fallback, nullptr);
    EXPECT_STREQ(PyUnicode_AsUTF8(fallback), "fallback-value");
    Py_DECREF(fallback);

    // Methods on both extensions remain bound and callable.
    PyObject* ping = PyObject_CallMethod(pyContainer.ptr(), "ping", nullptr);
    ASSERT_NE(ping, nullptr);
    EXPECT_STREQ(PyUnicode_AsUTF8(ping), "pong");
    Py_DECREF(ping);

    PyObject* secondPing = PyObject_CallMethod(pyContainer.ptr(), "secondPing", nullptr);
    ASSERT_NE(secondPing, nullptr);
    EXPECT_STREQ(PyUnicode_AsUTF8(secondPing), "second-pong");
    Py_DECREF(secondPing);

    // Genuinely missing attributes still raise AttributeError and hasattr() returns False.
    PyObject* missing = PyObject_GetAttrString(pyContainer.ptr(), "NoSuchExtensionAttr");
    EXPECT_EQ(missing, nullptr);
    Py_XDECREF(missing);
    ASSERT_NE(PyErr_Occurred(), nullptr);
    fetchPyExceptionText(PyExc_AttributeError);

    PyObject* hasMissing = callBuiltinHasAttr(pyContainer.ptr(), "NoSuchExtensionAttr");
    ASSERT_NE(hasMissing, nullptr);
    EXPECT_EQ(hasMissing, Py_False);
    Py_DECREF(hasMissing);
}

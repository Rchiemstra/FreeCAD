// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <QApplication>
#include <QEvent>
#include <QPointer>
#include <QScopeGuard>

#include <Inventor/errors/SoDebugError.h>
#include <Inventor/draggers/SoDragger.h>

#include <App/Application.h>
#include <App/Document.h>
#include <Base/Interpreter.h>
#include <Gui/Application.h>
#include <Gui/Document.h>
#include <Gui/MainWindow.h>
#include <Gui/View3DInventor.h>
#include <src/App/InitApplication.h>

// Registered functions and draggers must remain valid until removal or native view close.
// Exercise the real Coin callback lists as well as Python reference ownership.

namespace
{

void initializeHeadlessGui()
{
    if (qgetenv("QT_QPA_PLATFORM").isEmpty()) {
        qputenv("QT_QPA_PLATFORM", "offscreen");
    }

    static int argc = 1;
    static char executable[] = "Gui_tests_run";
    static char* argv[] = {executable, nullptr};
    if (!QApplication::instance()) {
        // The shared Gui test program keeps these objects until it exits.
        new QApplication(argc, argv);
    }

    tests::initApplication();
    if (!Gui::Application::Instance) {
        Gui::Application::initApplication();
        Gui::Application::initOpenInventor();
        new Gui::Application(true);
    }
    if (!Gui::MainWindow::getInstance()) {
        new Gui::MainWindow();
    }
}

Py::Object evaluate(const std::string& expression)
{
    Py::Dict names;
    PyObject* result = PyRun_String(expression.c_str(), Py_eval_input, names.ptr(), names.ptr());
    if (!result) {
        PyErr_Print();
        throw std::runtime_error("Python cannot evaluate " + expression);
    }
    return Py::asObject(result);
}

Py::Object coin(const std::string& name)
{
    return evaluate("__import__('pivy.coin', fromlist=['coin'])." + name);
}

struct Callback
{
    explicit Callback(Py::Object method = evaluate("lambda *args: None"))
        : function(std::move(method)), spare(function)
    {}

    Py::Object function;
    // With a second reference, one release too many gives a wrong count, not a crash.
    Py::Object spare;

    Py_ssize_t heldByViews() const
    {
        return Py_REFCNT(function.ptr()) - 2;
    }
};

SoDragger* draggerNode(const Py::Object& object)
{
    void* node = nullptr;
    Base::Interpreter().convertSWIGPointerObj("pivy.coin", "SoDragger *", object.ptr(), &node, 0);
    if (!node) {
        throw std::runtime_error("test dragger conversion failed");
    }
    return static_cast<SoDragger*>(node);
}

Py::Object nativeCallback(std::function<void()> callback)
{
    auto owned = std::make_unique<std::function<void()>>(std::move(callback));
    PyObject* capsule = PyCapsule_New(owned.get(), "View3DCallbackTest", [](PyObject* value) {
        delete static_cast<std::function<void()>*>(PyCapsule_GetPointer(value, "View3DCallbackTest"));
    });
    if (!capsule) {
        throw Py::Exception();
    }
    owned.release();
    Py::Object holder(capsule, true);
    static PyMethodDef definition {
        "callback",
        [](PyObject* self, PyObject*) -> PyObject* {
            auto* function = static_cast<std::function<void()>*>(
                PyCapsule_GetPointer(self, "View3DCallbackTest"));
            if (!function) {
                return nullptr;
            }
            try {
                (*function)();
            }
            catch (const Py::Exception&) {
                if (!PyErr_Occurred()) {
                    PyErr_SetString(PyExc_RuntimeError, "test callback failed");
                }
                return nullptr;
            }
            catch (const std::exception& error) {
                PyErr_SetString(PyExc_RuntimeError, error.what());
                return nullptr;
            }
            Py_RETURN_NONE;
        },
        METH_VARARGS,
        nullptr,
    };
    return Py::Object(PyCFunction_New(&definition, holder.ptr()), true);
}

class CallbackView: public Gui::View3DInventor
{
public:
    using Gui::View3DInventor::View3DInventor;
    using Gui::MDIView::markDeleting;
};

class View3DCallbacksTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        initializeHeadlessGui();
    }

    void SetUp() override
    {
        // Keep every diagnostic visible, including during view destruction.
        // A Coin error must also fail the native test.
        coinHandler = SoDebugError::getHandlerCallback();
        coinHandlerData = SoDebugError::getHandlerData();
        SoDebugError::setHandlerCallback(
            [](const SoError* error, void* data) {
                auto* test = static_cast<View3DCallbacksTest*>(data);
                const auto* debug = static_cast<const SoDebugError*>(error);
                if (debug->getSeverity() == SoDebugError::ERROR) {
                    ADD_FAILURE() << "Unexpected Coin error: " << error->getDebugString().getString();
                }
                if (test->coinHandler) {
                    test->coinHandler(error, test->coinHandlerData);
                }
            },
            this
        );

        App::DocumentInitFlags flags;
        flags.createView = false;
        documentName = App::GetApplication().getUniqueDocumentName("viewCallbacks");
        auto* document
            = App::GetApplication().newDocument(documentName.c_str(), "viewCallbacks", flags);
        guiDocument = Gui::Application::Instance->getDocument(document);
        ASSERT_NE(guiDocument, nullptr);

        first = std::make_unique<CallbackView>(guiDocument, nullptr);
        second = std::make_unique<CallbackView>(guiDocument, nullptr);
    }

    void TearDown() override
    {
        const auto restoreCoinHandler = qScopeGuard([this] {
            SoDebugError::setHandlerCallback(coinHandler, coinHandlerData);
        });
        // Deleting the last view closes its document in the background. Close the document
        // instead, which deletes the views that are left.
        static_cast<void>(first.release());
        static_cast<void>(second.release());
        App::GetApplication().closeDocument(documentName.c_str());
        QApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QApplication::processEvents();
    }

    template<typename... Args>
    static void call(Gui::View3DInventor& view, const char* method, const Args&... args)
    {
        Py::Object python(view.getPyObject(), true);
        python.callMemberFunction(method, Py::TupleN(args...));
    }

    std::unique_ptr<CallbackView> first;
    std::unique_ptr<CallbackView> second;

private:
    std::string documentName;
    Gui::Document* guiDocument {nullptr};
    SoErrorCB* coinHandler {nullptr};
    void* coinHandlerData {nullptr};
};

Py::String keyboard()
{
    return Py::String("SoKeyboardEvent");
}

Py::String mouseButton()
{
    return Py::String("SoMouseButtonEvent");
}

}  // namespace

TEST_F(View3DCallbacksTest, viewHoldsCallbackUntilItIsRemoved)
{
    Base::PyGILStateLocker lock;
    Callback callback;

    call(*first, "addEventCallback", keyboard(), callback.function);
    EXPECT_EQ(callback.heldByViews(), 1);

    call(*first, "removeEventCallback", keyboard(), callback.function);
    EXPECT_EQ(callback.heldByViews(), 0);
}

TEST_F(View3DCallbacksTest, closedViewReleasesItsCallbacks)
{
    Base::PyGILStateLocker lock;
    Callback callback;

    call(*first, "addEventCallback", keyboard(), callback.function);
    call(*first, "addEventCallback", mouseButton(), callback.function);
    EXPECT_EQ(callback.heldByViews(), 2);

    first.reset();
    EXPECT_EQ(callback.heldByViews(), 0);
}

TEST_F(View3DCallbacksTest, unknownCallbackIsNotReleased)
{
    Base::PyGILStateLocker lock;
    Callback callback;

    call(*first, "removeEventCallback", keyboard(), callback.function);

    EXPECT_EQ(callback.heldByViews(), 0);
}

TEST_F(View3DCallbacksTest, otherViewDoesNotReleaseCallback)
{
    Base::PyGILStateLocker lock;
    Callback callback;
    call(*first, "addEventCallback", keyboard(), callback.function);

    call(*second, "removeEventCallback", keyboard(), callback.function);
    EXPECT_EQ(callback.heldByViews(), 1) << "Coin still calls the function for the first view";

    call(*first, "removeEventCallback", keyboard(), callback.function);
    EXPECT_EQ(callback.heldByViews(), 0);
}

TEST_F(View3DCallbacksTest, otherEventKeepsItsReference)
{
    Base::PyGILStateLocker lock;
    Callback callback;
    call(*first, "addEventCallback", keyboard(), callback.function);
    call(*first, "addEventCallback", mouseButton(), callback.function);

    call(*first, "removeEventCallback", keyboard(), callback.function);
    EXPECT_EQ(callback.heldByViews(), 1);

    first.reset();
    EXPECT_EQ(callback.heldByViews(), 0);
}

TEST_F(View3DCallbacksTest, pivyCallbackIsReleasedOnlyForItsOwnRegistration)
{
    Base::PyGILStateLocker lock;
    Callback callback;
    const Py::Object keyboardType = coin("SoKeyboardEvent.getClassTypeId()");
    const Py::Object mouseButtonType = coin("SoMouseButtonEvent.getClassTypeId()");
    const Py::Long eventNode(0);  // pass the event callback node as "SoEventCallback *"
    call(*first, "addEventCallbackPivy", keyboardType, callback.function, eventNode);
    EXPECT_EQ(callback.heldByViews(), 1);

    call(*first, "removeEventCallbackPivy", mouseButtonType, callback.function, eventNode);
    call(*first, "removeEventCallbackPivy", keyboardType, callback.function);
    call(*second, "removeEventCallbackPivy", keyboardType, callback.function, eventNode);
    EXPECT_EQ(callback.heldByViews(), 1);

    call(*first, "removeEventCallbackPivy", keyboardType, callback.function, eventNode);
    EXPECT_EQ(callback.heldByViews(), 0);
}

TEST_F(View3DCallbacksTest, draggerCallbackIsReleasedOnce)
{
    Base::PyGILStateLocker lock;
    Callback callback;
    const Py::Object dragger = coin("SoTranslate1Dragger()");
    const Py::Object otherDragger = coin("SoTranslate1Dragger()");
    const Py::String finish("addFinishCallback");
    const Py::String motion("addMotionCallback");
    Callback unregistered;
    call(*first, "addDraggerCallback", dragger, finish, callback.function);
    call(*first, "removeDraggerCallback", dragger, finish, unregistered.function);
    EXPECT_EQ(unregistered.heldByViews(), 0);
    EXPECT_EQ(callback.heldByViews(), 1);

    call(*first, "removeDraggerCallback", otherDragger, finish, callback.function);
    call(*first, "removeDraggerCallback", dragger, motion, callback.function);
    EXPECT_EQ(callback.heldByViews(), 1);

    call(*first, "removeDraggerCallback", dragger, finish, callback.function);
    EXPECT_EQ(callback.heldByViews(), 0);
}

TEST_F(View3DCallbacksTest, draggerCallbackRemovedThroughOtherViewIsReleasedOnce)
{
    Base::PyGILStateLocker lock;
    Callback callback;
    const Py::Object dragger = coin("SoTranslate1Dragger()");
    const Py::String finish("addFinishCallback");
    call(*first, "addDraggerCallback", dragger, finish, callback.function);

    // Removal through another view releases the actual registration owner.
    call(*second, "removeDraggerCallback", dragger, finish, callback.function);
    EXPECT_EQ(callback.heldByViews(), 0);
    first.reset();

    EXPECT_EQ(callback.heldByViews(), 0);
}

TEST_F(View3DCallbacksTest, allDraggerCallbackKindsHoldAndReleaseTheirFunction)
{
    Base::PyGILStateLocker lock;
    Callback callback;
    const Py::Object dragger = coin("SoTranslate1Dragger()");
    for (const char* kind : {"addFinishCallback", "addStartCallback", "addMotionCallback",
                             "addValueChangedCallback"}) {
        SCOPED_TRACE(kind);
        call(*first, "addDraggerCallback", dragger, Py::String(kind), callback.function);
        EXPECT_EQ(callback.heldByViews(), 1);
        call(*first, "removeDraggerCallback", dragger, Py::String(kind), callback.function);
        EXPECT_EQ(callback.heldByViews(), 0);
    }
}

TEST_F(View3DCallbacksTest, duplicateDraggerCallbacksRemoveLastRegistrationAcrossViews)
{
    Base::PyGILStateLocker lock;
    Callback callback;
    const Py::Object dragger = coin("SoTranslate1Dragger()");
    const Py::String kind("addValueChangedCallback");
    call(*first, "addDraggerCallback", dragger, kind, callback.function);
    call(*second, "addDraggerCallback", dragger, kind, callback.function);
    call(*first, "addDraggerCallback", dragger, kind, callback.function);
    EXPECT_EQ(callback.heldByViews(), 3);
    call(*second, "removeDraggerCallback", dragger, kind, callback.function);
    EXPECT_EQ(callback.heldByViews(), 2);
    first.reset();
    EXPECT_EQ(callback.heldByViews(), 1) << "the most recent first-view registration was removed";
    call(*second, "removeDraggerCallback", dragger, kind, callback.function);
    EXPECT_EQ(callback.heldByViews(), 0);
    call(*second, "removeDraggerCallback", dragger, kind, callback.function);
    EXPECT_EQ(callback.heldByViews(), 0);
}

TEST_F(View3DCallbacksTest, nativeCloseUnregistersDraggerWithRetainedPythonView)
{
    Base::PyGILStateLocker lock;
    int calls = 0;
    Callback callback(nativeCallback([&] { ++calls; }));
    const Py::Object dragger = coin("SoTranslate1Dragger()");
    Py::Object retained(first->getPyObject(), true);
    const auto close = qScopeGuard([&] { first.reset(); });
    call(*first, "addDraggerCallback", dragger, Py::String("addValueChangedCallback"), callback.function);
    draggerNode(dragger)->valueChanged();
    ASSERT_EQ(calls, 1);
    first.reset();
    EXPECT_EQ(callback.heldByViews(), 0);
    draggerNode(dragger)->valueChanged();
    EXPECT_EQ(calls, 1);
}

TEST_F(View3DCallbacksTest, retainedDraggerCannotInvokeReleasedFunctionAfterViewCloses)
{
    Base::PyGILStateLocker lock;
    const Py::Object dragger = coin("SoTranslate1Dragger()");
    Py::Object function = evaluate("lambda *args: None");
    Py::Object weak(PyWeakref_NewRef(function.ptr(), nullptr), true);
    call(*first, "addDraggerCallback", dragger, Py::String("addValueChangedCallback"), function);
    function = Py::None();
    EXPECT_NE(PyWeakref_GetObject(weak.ptr()), Py_None);
    first.reset();
    EXPECT_EQ(PyWeakref_GetObject(weak.ptr()), Py_None);
    EXPECT_NO_THROW(draggerNode(dragger)->valueChanged());
}

TEST_F(View3DCallbacksTest, removalCancelsPendingSnapshotAndReplacementWaitsForNextInvocation)
{
    Base::PyGILStateLocker lock;
    std::vector<char> events;
    bool replace = true;
    const Py::Object dragger = coin("SoTranslate1Dragger()");
    const Py::String kind("addValueChangedCallback");
    Callback removed(nativeCallback([&] { events.push_back('B'); }));
    Callback replacement(nativeCallback([&] { events.push_back('C'); }));
    Callback leading(nativeCallback([&] {
        events.push_back('A');
        if (replace) {
            replace = false;
            call(*first, "removeDraggerCallback", dragger, kind, removed.function);
            call(*first, "addDraggerCallback", dragger, kind, replacement.function);
        }
    }));
    const auto close = qScopeGuard([&] {
        first.reset();
        call(*second, "removeDraggerCallback", dragger, kind, removed.function);
    });
    call(*first, "addDraggerCallback", dragger, kind, leading.function);
    call(*second, "addDraggerCallback", dragger, kind, removed.function);
    draggerNode(dragger)->valueChanged();
    EXPECT_EQ(events, (std::vector<char> {'A'}));
    EXPECT_EQ(removed.heldByViews(), 0);
    draggerNode(dragger)->valueChanged();
    EXPECT_EQ(events, (std::vector<char> {'A', 'A', 'C'}));
}

TEST_F(View3DCallbacksTest, closingOwnerCancelsRemainingSnapshotAndKeepsCurrentCallbackAlive)
{
    Base::PyGILStateLocker lock;
    std::vector<char> events;
    const Py::Object dragger = coin("SoTranslate1Dragger()");
    const Py::String kind("addValueChangedCallback");
    Py::Object retained(first->getPyObject(), true);
    Callback leading(nativeCallback([&] {
        events.push_back('A');
        first.reset();
        events.push_back('a');
    }));
    Callback trailing(nativeCallback([&] { events.push_back('B'); }));
    const auto close = qScopeGuard([&] { first.reset(); });
    call(*first, "addDraggerCallback", dragger, kind, leading.function);
    call(*first, "addDraggerCallback", dragger, kind, trailing.function);
    draggerNode(dragger)->valueChanged();
    EXPECT_EQ(events, (std::vector<char> {'A', 'a'}));
    EXPECT_EQ(leading.heldByViews(), 0);
    EXPECT_EQ(trailing.heldByViews(), 0);
    draggerNode(dragger)->valueChanged();
    EXPECT_EQ(events, (std::vector<char> {'A', 'a'}));
}

TEST_F(View3DCallbacksTest, nativeCloseBreaksCallableCycleWithPythonView)
{
    Base::PyGILStateLocker lock;
    const Py::Object dragger = coin("SoTranslate1Dragger()");
    Py::Dict names;
    names.setItem("view", Py::Object(first->getPyObject(), true));
    PyObject* result = PyRun_String(
        "import weakref\n"
        "class Receiver:\n"
        "    def __init__(self, view): self.view = view\n"
        "    def __call__(self, *args): pass\n"
        "callback = Receiver(view)\n"
        "reference = weakref.ref(callback)\n", Py_file_input, names.ptr(), names.ptr());
    ASSERT_NE(result, nullptr);
    Py_DECREF(result);
    Py::Object function = names.getItem("callback");
    Py::Object weak = names.getItem("reference");
    call(*first, "addDraggerCallback", dragger, Py::String("addValueChangedCallback"), function);
    PyDict_Clear(names.ptr());
    function = Py::None();
    EXPECT_NE(PyWeakref_GetObject(weak.ptr()), Py_None);
    first.reset();
    PyGC_Collect();
    EXPECT_EQ(PyWeakref_GetObject(weak.ptr()), Py_None);
    EXPECT_NO_THROW(draggerNode(dragger)->valueChanged());
}

TEST_F(View3DCallbacksTest, registrationKeepsDraggerAliveAfterCallerReleasesIt)
{
    Base::PyGILStateLocker lock;
    int calls = 0;
    Callback callback(nativeCallback([&] { ++calls; }));
    Py::Object dragger = coin("SoTranslate1Dragger()");
    auto* node = draggerNode(dragger);
    const auto close = qScopeGuard([&] { first.reset(); });
    call(*first, "addDraggerCallback", dragger, Py::String("addValueChangedCallback"), callback.function);
    dragger = Py::None();
    node->valueChanged();
    EXPECT_EQ(calls, 1);
    first.reset();
    EXPECT_EQ(callback.heldByViews(), 0);
}

TEST_F(View3DCallbacksTest, invalidRegistrationsDoNotHoldFunctionsOrTouchCoin)
{
    Base::PyGILStateLocker lock;
    Callback callback;
    const Py::Object dragger = coin("SoTranslate1Dragger()");
    const Py::String kind("addValueChangedCallback");
    for (const char* operation : {"addDraggerCallback", "removeDraggerCallback"}) {
        Py::Object view(first->getPyObject(), true);
        for (const auto& args : std::vector<Py::Tuple> {Py::Tuple(), Py::TupleN(Py::Long(1), kind, callback.function),
                                 Py::TupleN(dragger, Py::String("invalid"), callback.function),
                                 Py::TupleN(dragger, kind, Py::Long(1))}) {
            try {
                view.callMemberFunction(operation, args);
                ADD_FAILURE() << operation << " accepted invalid arguments";
            }
            catch (const Py::Exception&) {
                EXPECT_NE(PyErr_Occurred(), nullptr);
                PyErr_Clear();
            }
        }
    }
    EXPECT_EQ(callback.heldByViews(), 0);
}

TEST_F(View3DCallbacksTest, deletingNativeViewRejectsRegistrationThroughFreshWrapper)
{
    Base::PyGILStateLocker lock;
    Callback callback;
    const Py::Object dragger = coin("SoTranslate1Dragger()");
    first->markDeleting();
    try {
        call(*first, "addDraggerCallback", dragger, Py::String("addValueChangedCallback"), callback.function);
        ADD_FAILURE() << "deleting view accepted a dragger callback";
    }
    catch (const Py::Exception&) {
        EXPECT_TRUE(PyErr_ExceptionMatches(PyExc_RuntimeError));
        PyErr_Clear();
    }
    EXPECT_EQ(callback.heldByViews(), 0);
    first.reset();
}

TEST_F(View3DCallbacksTest, activeDispatchKeepsSoleCallableReferenceThroughNativeClose)
{
    Base::PyGILStateLocker lock;
    std::vector<char> events;
    const Py::Object dragger = coin("SoTranslate1Dragger()");
    const Py::String kind("addValueChangedCallback");
    Py::Object weak;
    Py::Object function = nativeCallback([&] {
        events.push_back('A');
        first.reset();
        EXPECT_NE(PyWeakref_GetObject(weak.ptr()), Py_None);
        events.push_back('a');
    });
    const auto close = qScopeGuard([&] { first.reset(); });
    PyObject* reference = PyWeakref_NewRef(function.ptr(), nullptr);
    ASSERT_NE(reference, nullptr);
    weak = Py::Object(reference, true);
    call(*first, "addDraggerCallback", dragger, kind, function);
    function = Py::None();
    ASSERT_NE(PyWeakref_GetObject(weak.ptr()), Py_None);
    draggerNode(dragger)->valueChanged();
    EXPECT_EQ(events, (std::vector<char> {'A', 'a'}));
    EXPECT_EQ(PyWeakref_GetObject(weak.ptr()), Py_None);
    draggerNode(dragger)->valueChanged();
    EXPECT_EQ(events, (std::vector<char> {'A', 'a'}));
}

TEST_F(View3DCallbacksTest, logicalCloseUnregistersBeforeDeferredNativeDeletion)
{
    Base::PyGILStateLocker lock;
    int calls = 0;
    Callback callback(nativeCallback([&] { ++calls; }));
    const Py::Object dragger = coin("SoTranslate1Dragger()");
    Py::Object retained(first->getPyObject(), true);
    const auto close = qScopeGuard([&] {
        first.reset();
        QApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    });
    call(*first, "addDraggerCallback", dragger, Py::String("addValueChangedCallback"), callback.function);
    draggerNode(dragger)->valueChanged();
    ASSERT_EQ(calls, 1);
    QPointer<CallbackView> closing(first.get());
    static_cast<void>(first.release());
    closing->deleteSelf();
    ASSERT_FALSE(closing.isNull());
    try {
        retained.callMemberFunction("addDraggerCallback",
            Py::TupleN(dragger, Py::String("addValueChangedCallback"), callback.function));
        ADD_FAILURE() << "logically closed view accepted a dragger callback";
    }
    catch (const Py::Exception&) {
        EXPECT_TRUE(PyErr_ExceptionMatches(PyExc_RuntimeError));
        PyErr_Clear();
    }
    EXPECT_EQ(callback.heldByViews(), 0);
    draggerNode(dragger)->valueChanged();
    EXPECT_EQ(calls, 1);
    QApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    EXPECT_TRUE(closing.isNull());
    draggerNode(dragger)->valueChanged();
    EXPECT_EQ(calls, 1);
}

TEST_F(View3DCallbacksTest, pythonFailureDoesNotEscapeCoinOrStopFollowingCallbacks)
{
    Base::PyGILStateLocker lock;
    int calls = 0;
    Py::Object previous(PySys_GetObject("stderr"), false);
    Py::Object diagnostics = evaluate("__import__('io').StringIO()");
    const auto restore = qScopeGuard([&] { PySys_SetObject("stderr", previous.ptr()); });
    ASSERT_EQ(PySys_SetObject("stderr", diagnostics.ptr()), 0);
    Callback failing(evaluate(
        "lambda *args: (_ for _ in ()).throw(ValueError('expected dragger callback failure'))"));
    Callback following(nativeCallback([&] { ++calls; }));
    const Py::Object dragger = coin("SoTranslate1Dragger()");
    const Py::String kind("addValueChangedCallback");
    const auto close = qScopeGuard([&] { first.reset(); });
    call(*first, "addDraggerCallback", dragger, kind, failing.function);
    call(*first, "addDraggerCallback", dragger, kind, following.function);
    EXPECT_NO_THROW(draggerNode(dragger)->valueChanged());
    EXPECT_NO_THROW(draggerNode(dragger)->valueChanged());
    EXPECT_EQ(PyErr_Occurred(), nullptr);
    EXPECT_EQ(calls, 2);
    const std::string text = Py::String(diagnostics.callMemberFunction("getvalue")).as_std_string();
    EXPECT_NE(text.find("ValueError: expected dragger callback failure"), std::string::npos);
}

TEST_F(View3DCallbacksTest, eventRemovalWithUnregisteredCallableKeepsRegisteredFunction)
{
    Base::PyGILStateLocker lock;
    Callback registered;
    Callback unregistered;
    call(*first, "addEventCallback", keyboard(), registered.function);
    call(*first, "removeEventCallback", keyboard(), unregistered.function);
    EXPECT_EQ(registered.heldByViews(), 1);
    EXPECT_EQ(unregistered.heldByViews(), 0);
    call(*first, "removeEventCallback", keyboard(), registered.function);
    EXPECT_EQ(registered.heldByViews(), 0);
}

TEST_F(View3DCallbacksTest, documentlessPreviewClosesWithoutPythonCallbacks)
{
    auto preview = std::make_unique<CallbackView>(nullptr, nullptr);
    QPointer<CallbackView> closing(preview.get());
    const auto cleanup = qScopeGuard([&] {
        preview.reset();
        QApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    });
    static_cast<void>(preview.release());
    closing->deleteSelf();
    ASSERT_FALSE(closing.isNull());
    QApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    EXPECT_TRUE(closing.isNull());
}

// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <memory>
#include <stdexcept>
#include <string>

#include <QApplication>
#include <QEvent>

#include <Inventor/errors/SoDebugError.h>

#include <App/Application.h>
#include <App/Document.h>
#include <Base/Interpreter.h>
#include <Gui/Application.h>
#include <Gui/Document.h>
#include <Gui/MainWindow.h>
#include <Gui/View3DInventor.h>
#include <src/App/InitApplication.h>

// Coin keeps only the address of a Python callback, so the view that registered it holds a
// reference. These tests count the references that the views hold.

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
    Py::Object function {evaluate("lambda *args: None")};
    // With a second reference, one release too many gives a wrong count, not a crash.
    Py::Object spare {function};

    Py_ssize_t heldByViews() const
    {
        return Py_REFCNT(function.ptr()) - 2;
    }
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
        // Coin warns about each callback that it does not know. Some tests do that on purpose.
        coinHandler = SoDebugError::getHandlerCallback();
        coinHandlerData = SoDebugError::getHandlerData();
        SoDebugError::setHandlerCallback([](const SoError*, void*) {}, nullptr);

        App::DocumentInitFlags flags;
        flags.createView = false;
        documentName = App::GetApplication().getUniqueDocumentName("viewCallbacks");
        auto* document
            = App::GetApplication().newDocument(documentName.c_str(), "viewCallbacks", flags);
        guiDocument = Gui::Application::Instance->getDocument(document);
        ASSERT_NE(guiDocument, nullptr);

        first = std::make_unique<Gui::View3DInventor>(guiDocument, nullptr);
        second = std::make_unique<Gui::View3DInventor>(guiDocument, nullptr);
    }

    void TearDown() override
    {
        // Deleting the last view closes its document in the background. Close the document
        // instead, which deletes the views that are left.
        static_cast<void>(first.release());
        static_cast<void>(second.release());
        App::GetApplication().closeDocument(documentName.c_str());
        QApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QApplication::processEvents();
        SoDebugError::setHandlerCallback(coinHandler, coinHandlerData);
    }

    template<typename... Args>
    static void call(Gui::View3DInventor& view, const char* method, const Args&... args)
    {
        Py::Object python(view.getPyObject(), true);
        python.callMemberFunction(method, Py::TupleN(args...));
    }

    std::unique_ptr<Gui::View3DInventor> first;
    std::unique_ptr<Gui::View3DInventor> second;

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
    call(*first, "addDraggerCallback", dragger, finish, callback.function);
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

    // The dragger belongs to no view, so Coin removes the callback. The view that
    // registered it releases it when it is closed.
    call(*second, "removeDraggerCallback", dragger, finish, callback.function);
    first.reset();

    EXPECT_EQ(callback.heldByViews(), 0);
}

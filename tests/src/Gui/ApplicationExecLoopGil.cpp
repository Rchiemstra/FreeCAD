// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>
#include <QApplication>
#include <QCoreApplication>
#include <QTimer>

#include <Base/Exception.h>
#include <Base/Interpreter.h>
#include <Gui/Application.h>
#include <Gui/ApplicationPy.h>
#include <src/App/InitApplication.h>

#include <atomic>
#include <chrono>
#include <thread>

namespace Gui
{
class ApplicationPyTestAccess
{
public:
    static PyObject* execLoop()
    {
        return ApplicationPy::sExec_loop(nullptr, PyTuple_New(0));
    }

    static void setExecLoopTestHook(void (*hook)())
    {
        ApplicationPy::setExecLoopTestHook(hook);
    }
};
}  // namespace Gui

namespace
{
class ApplicationExecLoopGilTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        if (!QApplication::instance()) {
            static int argc = 1;
            static char name[] = "ApplicationExecLoopGil";
            static char* argv[] = {name, nullptr};
            new QApplication(argc, argv);
        }
        tests::initApplication();
    }

    void TearDown() override
    {
        Gui::ApplicationPyTestAccess::setExecLoopTestHook(nullptr);
    }
};
}  // namespace

// A Python worker thread must be able to take the GIL while the calling thread
// sits in the embedded Qt event loop.
TEST_F(ApplicationExecLoopGilTest, workerThreadRunsWhileEventLoopIsActive)
{
    std::atomic<bool> workerRan {false};
    std::atomic<bool> timedOut {false};

    Base::PyGILStateLocker gil;
    std::thread worker([&] {
        Base::PyGILStateLocker workerGil;
        workerRan = true;
        QMetaObject::invokeMethod(qApp, [] { qApp->quit(); }, Qt::QueuedConnection);
    });
    // Safety net so the pre-fix behaviour fails instead of hanging.
    QTimer safetyTimer;
    safetyTimer.setSingleShot(true);
    QObject::connect(&safetyTimer, &QTimer::timeout, &safetyTimer, [&] {
        timedOut = true;
        qApp->quit();
    });
    safetyTimer.start(3000);

    PyObject* result = Gui::ApplicationPyTestAccess::execLoop();
    safetyTimer.stop();
    ASSERT_NE(result, nullptr);
    Py_DECREF(result);

    // The calling thread owns the GIL again; let a blocked worker finish.
    {
        Base::PyGILStateRelease release;
        worker.join();
    }
    EXPECT_TRUE(workerRan);
    EXPECT_FALSE(timedOut) << "worker could not take the GIL during exec_loop";
}

// The calling thread state is restored and the C++ exception becomes a Python
// RuntimeError instead of unwinding through the interpreter. The exceptions are
// thrown from a test hook that replaces qApp->exec(): throwing through the real
// Qt/glib dispatcher leaves its main context locked and aborts later tests.
TEST_F(ApplicationExecLoopGilTest, exceptionInEventLoopBecomesRuntimeError)
{
    Base::PyGILStateLocker gil;
    Gui::ApplicationPyTestAccess::setExecLoopTestHook([] { throw Base::RuntimeError("loop failure"); });

    PyObject* result = Gui::ApplicationPyTestAccess::execLoop();
    EXPECT_EQ(result, nullptr);
    EXPECT_TRUE(PyErr_ExceptionMatches(PyExc_RuntimeError));
    PyErr_Clear();
    EXPECT_TRUE(PyGILState_Check());
}

TEST_F(ApplicationExecLoopGilTest, plainStdExceptionBecomesRuntimeError)
{
    Base::PyGILStateLocker gil;
    Gui::ApplicationPyTestAccess::setExecLoopTestHook([] { throw std::logic_error("std failure"); });

    PyObject* result = Gui::ApplicationPyTestAccess::execLoop();
    EXPECT_EQ(result, nullptr);
    EXPECT_TRUE(PyErr_ExceptionMatches(PyExc_RuntimeError));
    PyErr_Clear();
}

TEST_F(ApplicationExecLoopGilTest, unknownExceptionBecomesRuntimeError)
{
    Base::PyGILStateLocker gil;
    Gui::ApplicationPyTestAccess::setExecLoopTestHook([] { throw 42; });

    PyObject* result = Gui::ApplicationPyTestAccess::execLoop();
    EXPECT_EQ(result, nullptr);
    EXPECT_TRUE(PyErr_ExceptionMatches(PyExc_RuntimeError));
    PyErr_Clear();
}

TEST_F(ApplicationExecLoopGilTest, hookRunsWithoutGilAndReturnsNone)
{
    static std::atomic<bool> sawGilReleased {false};
    sawGilReleased.store(false);

    Base::PyGILStateLocker gil;
    Gui::ApplicationPyTestAccess::setExecLoopTestHook([] {
        sawGilReleased.store(PyGILState_Check() == 0);
    });

    PyObject* result = Gui::ApplicationPyTestAccess::execLoop();
    ASSERT_EQ(result, Py_None);
    Py_DECREF(result);
    EXPECT_TRUE(sawGilReleased.load());
    EXPECT_TRUE(PyGILState_Check());
}

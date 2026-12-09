// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <Python.h>

#include <atomic>
#include <chrono>
#include <future>
#include <thread>

#include "Base/Interpreter.h"

using namespace std::chrono_literals;

namespace Base
{
class PyGILStateReleaseTestAccess
{
public:
    static void setYieldWaitHook(void (*hook)())
    {
        PyGILStateRelease::setYieldWaitHook(hook);
    }
};
}  // namespace Base

namespace
{
std::atomic<bool> releaseYieldWaitObserved {false};

void onReleaseYieldWait()
{
    releaseYieldWaitObserved.store(true, std::memory_order_release);
}
}  // namespace

/**
 * @brief Test fixture for PyGILStateLocker and the GUI GIL handoff (M6).
 *
 * The test thread holds the GIL for the whole test, like a Python thread that runs bytecode.
 */
class PyGILStateLockerTest: public ::testing::Test
{
protected:
    void SetUp() override
    {
        Py_Initialize();
        gilState = PyGILState_Ensure();
    }

    void TearDown() override
    {
        PyGILState_Release(gilState);
    }

private:
    PyGILState_STATE gilState {};
};

/**
 * Reserves the handoff from a thread of its own, as the GUI thread does; the reserving thread
 * itself never yields. The thread stays alive until the reservation ends, so that no new thread
 * reuses its id.
 */
class HandoffReservation
{
public:
    HandoffReservation()
    {
        std::promise<void> reserved;
        auto isReserved = reserved.get_future();
        _thread = std::thread([reserved = std::move(reserved), done = _done.get_future()]() mutable {
            Base::GilGuiHandoff::reserve();
            reserved.set_value();
            done.wait();
        });
        isReserved.wait();
    }

    ~HandoffReservation()
    {
        Base::GilGuiHandoff::release();
        _done.set_value();
        _thread.join();
    }

    HandoffReservation(const HandoffReservation&) = delete;
    HandoffReservation& operator=(const HandoffReservation&) = delete;

private:
    std::promise<void> _done;
    std::thread _thread;
};

TEST_F(PyGILStateLockerTest, threadHoldingTheGilDoesNotYieldToTheHandoff)  // NOLINT
{
    // Arrange: the GUI thread has reserved the handoff and waits for the GIL this thread holds.
    HandoffReservation reservation;
    std::promise<void> locked;
    std::atomic<bool> releasedByWatchdog {false};
    std::thread watchdog([&releasedByWatchdog, done = locked.get_future()] {
        if (done.wait_for(5s) == std::future_status::timeout) {
            releasedByWatchdog = true;
            Base::GilGuiHandoff::release();
        }
    });

    // Act
    {
        Base::PyGILStateLocker locker;
        locked.set_value();
    }
    watchdog.join();

    // Assert: waiting would never end, because the GUI thread needs the GIL to release the handoff.
    EXPECT_FALSE(releasedByWatchdog);
}

TEST_F(PyGILStateLockerTest, threadWithoutTheGilWaitsForTheHandoff)  // NOLINT
{
    // Arrange
    HandoffReservation reservation;
    PyThreadState* testThreadState = PyEval_SaveThread();
    std::atomic<bool> locked {false};

    // Act
    std::thread worker([&locked] {
        Base::PyGILStateLocker locker;
        locked = true;
    });
    std::this_thread::sleep_for(100ms);
    const bool lockedWhileReserved = locked;
    Base::GilGuiHandoff::release();
    worker.join();
    PyEval_RestoreThread(testThreadState);

    // Assert
    EXPECT_FALSE(lockedWhileReserved);
    EXPECT_TRUE(locked);
}

TEST_F(PyGILStateLockerTest, releaseWaitsForTheHandoffBeforeRestoring)  // NOLINT
{
    // Arrange: the worker acquires and then drops the interpreter. Only after
    // that does a GUI thread reserve the handoff, as a probe start does.
    releaseYieldWaitObserved.store(false, std::memory_order_release);
    Base::PyGILStateReleaseTestAccess::setYieldWaitHook(&onReleaseYieldWait);
    PyThreadState* testThreadState = PyEval_SaveThread();
    std::atomic<bool> detached {false};
    std::atomic<bool> go {false};
    std::atomic<bool> restored {false};

    std::thread worker([&detached, &go, &restored] {
        Base::PyGILStateLocker locker;
        {
            Base::PyGILStateRelease release;
            detached.store(true, std::memory_order_release);
            while (!go.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(1ms);
            }
        }
        restored.store(true, std::memory_order_release);
    });

    const auto detachedDeadline = std::chrono::steady_clock::now() + 5s;
    while (!detached.load(std::memory_order_acquire)
           && std::chrono::steady_clock::now() < detachedDeadline) {
        std::this_thread::sleep_for(1ms);
    }

    // Act: reserve the handoff while the worker is about to restore.
    HandoffReservation reservation;
    go.store(true, std::memory_order_release);
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!releaseYieldWaitObserved.load(std::memory_order_acquire)
           && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    const bool waited = releaseYieldWaitObserved.load(std::memory_order_acquire);
    const bool restoredWhileReserved = restored.load(std::memory_order_acquire);

    Base::GilGuiHandoff::release();
    worker.join();
    PyEval_RestoreThread(testThreadState);
    Base::PyGILStateReleaseTestAccess::setYieldWaitHook(nullptr);

    // Assert
    EXPECT_TRUE(detached.load(std::memory_order_acquire));
    EXPECT_TRUE(waited);
    EXPECT_FALSE(restoredWhileReserved);
    EXPECT_TRUE(restored.load(std::memory_order_acquire));
}

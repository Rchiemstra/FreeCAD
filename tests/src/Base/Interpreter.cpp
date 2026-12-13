// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <Python.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <mutex>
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

    static void setBeforeRestoreHook(void (*hook)())
    {
        PyGILStateRelease::setBeforeRestoreHook(hook);
    }
};
}  // namespace Base

namespace
{
struct ReleaseWaitState
{
    std::mutex mutex;
    std::condition_variable cv;
    bool detached {false};
    bool go {false};
    bool beforeRestore {false};
    bool allowRestore {false};
    bool yieldWait {false};
    bool restored {false};
};

ReleaseWaitState releaseWait;

void onReleaseYieldWait()
{
    std::lock_guard lock(releaseWait.mutex);
    releaseWait.yieldWait = true;
    releaseWait.cv.notify_all();
}

void onReleaseBeforeRestore()
{
    std::unique_lock lock(releaseWait.mutex);
    releaseWait.beforeRestore = true;
    releaseWait.cv.notify_all();
    releaseWait.cv.wait(lock, [] { return releaseWait.allowRestore; });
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
    {
        std::lock_guard lock(releaseWait.mutex);
        releaseWait.detached = false;
        releaseWait.go = false;
        releaseWait.beforeRestore = false;
        releaseWait.allowRestore = false;
        releaseWait.yieldWait = false;
        releaseWait.restored = false;
    }
    // Arrange: the worker acquires and then drops the interpreter. Only after
    // that does a GUI thread reserve the handoff, as a probe start does.
    Base::PyGILStateReleaseTestAccess::setYieldWaitHook(&onReleaseYieldWait);
    Base::PyGILStateReleaseTestAccess::setBeforeRestoreHook(nullptr);
    PyThreadState* testThreadState = PyEval_SaveThread();

    std::thread worker([] {
        Base::PyGILStateLocker locker;
        {
            Base::PyGILStateRelease release;
            std::unique_lock lock(releaseWait.mutex);
            releaseWait.detached = true;
            releaseWait.cv.notify_all();
            releaseWait.cv.wait(lock, [] { return releaseWait.go; });
        }
        {
            std::lock_guard lock(releaseWait.mutex);
            releaseWait.restored = true;
        }
        releaseWait.cv.notify_all();
    });

    struct Cleanup
    {
        std::thread& worker;
        PyThreadState*& state;
        ~Cleanup()
        {
            Base::PyGILStateReleaseTestAccess::setYieldWaitHook(nullptr);
            Base::PyGILStateReleaseTestAccess::setBeforeRestoreHook(nullptr);
            {
                std::lock_guard lock(releaseWait.mutex);
                releaseWait.go = true;
                releaseWait.allowRestore = true;
            }
            releaseWait.cv.notify_all();
            if (worker.joinable()) {
                worker.join();
            }
            if (state) {
                PyEval_RestoreThread(state);
                state = nullptr;
            }
        }
    } cleanup {worker, testThreadState};

    {
        std::unique_lock lock(releaseWait.mutex);
        EXPECT_TRUE(releaseWait.cv.wait_for(lock, 5s, [] { return releaseWait.detached; }));
    }

    // Act: reserve the handoff while the worker is about to restore.
    HandoffReservation reservation;
    {
        std::lock_guard lock(releaseWait.mutex);
        releaseWait.go = true;
    }
    releaseWait.cv.notify_all();

    bool waited = false;
    {
        std::unique_lock lock(releaseWait.mutex);
        waited = releaseWait.cv.wait_for(lock, 5s, [] { return releaseWait.yieldWait; });
    }
    bool restoredWhileReserved = false;
    {
        std::lock_guard lock(releaseWait.mutex);
        restoredWhileReserved = releaseWait.restored;
    }

    Base::GilGuiHandoff::release();
    bool restored = false;
    {
        std::unique_lock lock(releaseWait.mutex);
        restored = releaseWait.cv.wait_for(lock, 5s, [] { return releaseWait.restored; });
    }

    // Assert
    EXPECT_TRUE(waited);
    EXPECT_FALSE(restoredWhileReserved);
    EXPECT_TRUE(restored);
}

TEST_F(PyGILStateLockerTest, releaseDetachesWhenHandoffStartsDuringRestore)  // NOLINT
{
    {
        std::lock_guard lock(releaseWait.mutex);
        releaseWait.detached = false;
        releaseWait.go = false;
        releaseWait.beforeRestore = false;
        releaseWait.allowRestore = false;
        releaseWait.yieldWait = false;
        releaseWait.restored = false;
    }
    // Arrange: the handoff is taken only after the worker has passed the
    // yield check and is about to restore, which exercises the retry path.
    Base::PyGILStateReleaseTestAccess::setYieldWaitHook(&onReleaseYieldWait);
    Base::PyGILStateReleaseTestAccess::setBeforeRestoreHook(&onReleaseBeforeRestore);
    PyThreadState* testThreadState = PyEval_SaveThread();

    std::thread worker([] {
        Base::PyGILStateLocker locker;
        {
            Base::PyGILStateRelease release;
            std::unique_lock lock(releaseWait.mutex);
            releaseWait.detached = true;
            releaseWait.cv.notify_all();
            releaseWait.cv.wait(lock, [] { return releaseWait.go; });
        }
        {
            std::lock_guard lock(releaseWait.mutex);
            releaseWait.restored = true;
        }
        releaseWait.cv.notify_all();
    });

    struct Cleanup
    {
        std::thread& worker;
        PyThreadState*& state;
        ~Cleanup()
        {
            Base::PyGILStateReleaseTestAccess::setYieldWaitHook(nullptr);
            Base::PyGILStateReleaseTestAccess::setBeforeRestoreHook(nullptr);
            {
                std::lock_guard lock(releaseWait.mutex);
                releaseWait.go = true;
                releaseWait.allowRestore = true;
            }
            releaseWait.cv.notify_all();
            if (worker.joinable()) {
                worker.join();
            }
            if (state) {
                PyEval_RestoreThread(state);
                state = nullptr;
            }
        }
    } cleanup {worker, testThreadState};

    {
        std::unique_lock lock(releaseWait.mutex);
        EXPECT_TRUE(releaseWait.cv.wait_for(lock, 5s, [] { return releaseWait.detached; }));
        releaseWait.go = true;
    }
    releaseWait.cv.notify_all();

    // Act: the worker is at its restore point without a reservation. Take the
    // handoff now and let it continue, so its post-restore check must retry.
    {
        std::unique_lock lock(releaseWait.mutex);
        EXPECT_TRUE(releaseWait.cv.wait_for(lock, 5s, [] { return releaseWait.beforeRestore; }));
    }
    HandoffReservation reservation;
    {
        std::lock_guard lock(releaseWait.mutex);
        releaseWait.allowRestore = true;
    }
    releaseWait.cv.notify_all();

    bool waited = false;
    {
        std::unique_lock lock(releaseWait.mutex);
        waited = releaseWait.cv.wait_for(lock, 5s, [] { return releaseWait.yieldWait; });
    }
    bool restoredWhileReserved = false;
    {
        std::lock_guard lock(releaseWait.mutex);
        restoredWhileReserved = releaseWait.restored;
    }

    Base::GilGuiHandoff::release();
    bool restored = false;
    {
        std::unique_lock lock(releaseWait.mutex);
        restored = releaseWait.cv.wait_for(lock, 5s, [] { return releaseWait.restored; });
    }

    // Assert
    EXPECT_TRUE(waited);
    EXPECT_FALSE(restoredWhileReserved);
    EXPECT_TRUE(restored);
}

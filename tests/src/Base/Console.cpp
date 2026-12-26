// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <Python.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <future>
#include <iterator>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "Base/Builder3D.h"
#include "Base/Console.h"
#include "Base/ConsoleModulePy.h"
#include "Base/ConsoleObserver.h"
#include "Base/PyObjectBase.h"
#include <src/TempDirectory.h>

namespace
{

using namespace std::chrono_literals;

struct CapturedLog
{
    std::string notifier;
    std::string msg;
    Base::LogStyle level;
    Base::IntendedRecipient recipient;
    Base::ContentType content;
};

class CapturingLogger final: public Base::ILogger
{
public:
    explicit CapturingLogger(std::vector<CapturedLog>& out, std::mutex& outMutex)
        : output(out)
        , mutex(outMutex)
    {}

    void sendLog(
        const std::string& notifiername,
        const std::string& msg,
        Base::LogStyle level,
        Base::IntendedRecipient recipient,
        Base::ContentType content
    ) override
    {
        std::lock_guard<std::mutex> lock(mutex);
        output.push_back({notifiername, msg, level, recipient, content});
    }

    const char* name() override
    {
        return "CapturingLogger";
    }

private:
    std::vector<CapturedLog>& output;
    std::mutex& mutex;
};

class ScopedObserver
{
public:
    explicit ScopedObserver(Base::ILogger& logger)
        : logger(logger)
    {
        Base::Console().attachObserver(&logger);
    }

    ~ScopedObserver()
    {
        Base::Console().detachObserver(&logger);
    }

    ScopedObserver(const ScopedObserver&) = delete;
    ScopedObserver(ScopedObserver&&) = delete;
    ScopedObserver& operator=(const ScopedObserver&) = delete;
    ScopedObserver& operator=(ScopedObserver&&) = delete;

private:
    Base::ILogger& logger;
};

}  // namespace

TEST(Console, DirectModeDeliversToObserver)
{
    std::mutex mutex;
    std::vector<CapturedLog> logs;
    CapturingLogger logger(logs, mutex);
    ScopedObserver scoped(logger);

    Base::Console().setConnectionMode(Base::ConsoleSingleton::Direct);

    Base::Console().message("Hello {}", "world");

    ASSERT_EQ(1U, logs.size());
    EXPECT_EQ(Base::LogStyle::Message, logs[0].level);
    EXPECT_EQ(std::string("Hello world"), logs[0].msg);
}

TEST(Console, QueuedModeFallsBackToDirectWithoutHandler)
{
    std::mutex mutex;
    std::vector<CapturedLog> logs;
    CapturingLogger logger(logs, mutex);
    ScopedObserver scoped(logger);

    Base::Console().setPostEventHandler({});
    Base::Console().setConnectionMode(Base::ConsoleSingleton::Queued);

    Base::Console().warning("Warn {}", 7);

    Base::Console().setConnectionMode(Base::ConsoleSingleton::Direct);

    ASSERT_EQ(1U, logs.size());
    EXPECT_EQ(Base::LogStyle::Warning, logs[0].level);
    EXPECT_EQ(std::string("Warn 7"), logs[0].msg);
}

TEST(Console, QueuedModeCallsPostEventHandlerWhenSet)
{
    int called = 0;
    Base::Console().setPostEventHandler([&called](
                                            Base::ConsoleSingleton::FreeCAD_ConsoleMsgType type,
                                            Base::IntendedRecipient recipient,
                                            Base::ContentType content,
                                            const std::string& notifier,
                                            const std::string& msg
                                        ) {
        EXPECT_EQ(Base::ConsoleSingleton::MsgType_Log, type);
        EXPECT_EQ(Base::IntendedRecipient::All, recipient);
        EXPECT_EQ(Base::ContentType::Untranslated, content);
        EXPECT_EQ(std::string("N"), notifier);
        EXPECT_EQ(std::string("X"), msg);
        called++;
    });

    Base::Console().setConnectionMode(Base::ConsoleSingleton::Queued);
    Base::Console().log(std::string("N"), "{}", "X");
    Base::Console().setConnectionMode(Base::ConsoleSingleton::Direct);
    Base::Console().setPostEventHandler({});

    EXPECT_EQ(1, called);
}

TEST(Console, RefreshCallsHandlerWhenEnabled)
{
    int called = 0;
    Base::Console().setRefreshHandler([&called]() { called++; });

    Base::Console().enableRefresh(true);
    Base::Console().refresh();
    EXPECT_EQ(1, called);

    Base::Console().enableRefresh(false);
    Base::Console().refresh();
    EXPECT_EQ(1, called);

    Base::Console().setRefreshHandler({});
    Base::Console().enableRefresh(true);
}

namespace
{

class BlockingObserver final: public Base::ILogger
{
public:
    explicit BlockingObserver(const char* observerName = "BlockingObserver")
        : observerName(observerName)
    {}

    void sendLog(
        const std::string& notifiername,
        const std::string& msg,
        Base::LogStyle level,
        Base::IntendedRecipient recipient,
        Base::ContentType content
    ) override
    {
        (void)notifiername;
        (void)msg;
        (void)level;
        (void)recipient;
        (void)content;

        if (filterMsg && msg != *filterMsg) {
            return;
        }

        {
            std::lock_guard<std::mutex> lock(mutex);
            ++enteredCount;
        }
        cv.notify_all();

        {
            std::unique_lock<std::mutex> lock(mutex);
            cv.wait(lock, [this] { return allowExit; });
        }

        if (throwOnExit) {
            ++completedCount;
            throw std::runtime_error("observer failure");
        }

        ++completedCount;
    }

    const char* name() override
    {
        return observerName;
    }

    bool waitUntilEntered(int expected = 1, std::chrono::milliseconds timeout = 5000ms)
    {
        std::unique_lock<std::mutex> lock(mutex);
        return cv.wait_for(lock, timeout, [this, expected] { return enteredCount >= expected; });
    }

    void release()
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            allowExit = true;
        }
        cv.notify_all();
    }

    const char* observerName {nullptr};
    const std::string* filterMsg {nullptr};
    bool throwOnExit {false};
    std::atomic<int> completedCount {0};

private:
    std::mutex mutex;
    std::condition_variable cv;
    int enteredCount {0};
    bool allowExit {false};
};

class CallbackObserver final: public Base::ILogger
{
public:
    CallbackObserver(
        const char* observerName,
        std::function<void(CallbackObserver&, const std::string&)> callback
    )
        : observerName(observerName)
        , onLog(std::move(callback))
    {}

    void sendLog(
        const std::string& notifiername,
        const std::string& msg,
        Base::LogStyle level,
        Base::IntendedRecipient recipient,
        Base::ContentType content
    ) override
    {
        (void)notifiername;
        (void)level;
        (void)recipient;
        (void)content;

        ++calls;
        if (onLog) {
            onLog(*this, msg);
        }
    }

    const char* name() override
    {
        return observerName;
    }

    std::atomic<int> calls {0};

private:
    const char* observerName {nullptr};
    std::function<void(CallbackObserver&, const std::string&)> onLog;
};

class ChurnObserver final: public Base::ILogger
{
public:
    explicit ChurnObserver(const char* observerName)
        : observerName(observerName)
    {}

    ~ChurnObserver() override
    {
        alive.store(false, std::memory_order_release);
        payload.clear();
    }

    void sendLog(
        const std::string& notifiername,
        const std::string& msg,
        Base::LogStyle level,
        Base::IntendedRecipient recipient,
        Base::ContentType content
    ) override
    {
        (void)notifiername;
        (void)msg;
        (void)level;
        (void)recipient;
        (void)content;

        if (!alive.load(std::memory_order_acquire) || payload != "live-console-observer") {
            corrupted.fetch_add(1, std::memory_order_relaxed);
        }
        received.fetch_add(1, std::memory_order_relaxed);
    }

    const char* name() override
    {
        return observerName;
    }

    const char* observerName {nullptr};
    std::atomic<bool> alive {true};
    std::string payload {"live-console-observer"};
    std::atomic<int> received {0};
    static inline std::atomic<int> corrupted {0};
};

}  // namespace

TEST(Console, DetachWaitsForInFlightNotificationOnAnotherThread)
{
    Base::Console().setConnectionMode(Base::ConsoleSingleton::Direct);

    // 1. Both the primary detacher and a second concurrent detacher must wait until
    //    the in-flight sendLog() on the worker thread completes.
    {
        const std::string token = "console-detach-wait-token";
        BlockingObserver observer("BlockingWaitObserver");
        observer.filterMsg = &token;
        Base::Console().attachObserver(&observer);

        std::thread worker([&token] { Base::Console().message("{}", token); });
        ASSERT_TRUE(observer.waitUntilEntered());

        std::promise<int> detach1Result;
        auto detach1Future = detach1Result.get_future();
        std::thread detacher1([&] {
            Base::Console().detachObserver(&observer);
            detach1Result.set_value(observer.completedCount.load());
        });

        EXPECT_EQ(detach1Future.wait_for(80ms), std::future_status::timeout);

        std::promise<int> detach2Result;
        auto detach2Future = detach2Result.get_future();
        std::thread detacher2([&] {
            Base::Console().detachObserver(&observer);
            detach2Result.set_value(observer.completedCount.load());
        });

        EXPECT_EQ(detach2Future.wait_for(80ms), std::future_status::timeout);

        // Detaching an unrelated observer while another observer is draining must not block.
        {
            std::mutex otherMutex;
            std::vector<CapturedLog> otherLogs;
            CapturingLogger unrelated(otherLogs, otherMutex);
            Base::Console().attachObserver(&unrelated);
            Base::Console().detachObserver(&unrelated);
        }

        observer.release();

        ASSERT_EQ(detach1Future.wait_for(5s), std::future_status::ready);
        ASSERT_EQ(detach2Future.wait_for(5s), std::future_status::ready);
        EXPECT_EQ(detach1Future.get(), 1);
        EXPECT_EQ(detach2Future.get(), 1);

        worker.join();
        detacher1.join();
        detacher2.join();

        // Further notifications must not invoke the detached observer.
        Base::Console().message("{}", token);
        EXPECT_EQ(observer.completedCount.load(), 1);

        // Detaching an already-detached observer is a no-op.
        Base::Console().detachObserver(&observer);
    }

    // 2. If sendLog() throws an exception, detachObserver() must wait for unwinding
    //    and then return without hanging.
    {
        const std::string token = "console-detach-throw-token";
        BlockingObserver observer("BlockingThrowObserver");
        observer.filterMsg = &token;
        observer.throwOnExit = true;
        Base::Console().attachObserver(&observer);

        std::atomic<bool> caught {false};
        std::thread worker([&] {
            try {
                Base::Console().message("{}", token);
            }
            catch (const std::runtime_error&) {
                caught.store(true);
            }
        });

        ASSERT_TRUE(observer.waitUntilEntered());

        std::promise<int> detachResult;
        auto detachFuture = detachResult.get_future();
        std::thread detacher([&] {
            Base::Console().detachObserver(&observer);
            detachResult.set_value(observer.completedCount.load());
        });

        EXPECT_EQ(detachFuture.wait_for(80ms), std::future_status::timeout);

        observer.release();

        ASSERT_EQ(detachFuture.wait_for(5s), std::future_status::ready);
        EXPECT_EQ(detachFuture.get(), 1);

        worker.join();
        detacher.join();
        EXPECT_TRUE(caught.load());
    }
}

TEST(Console, Builder3DSaveToLogWaitsForDetach)
{
    Base::Console().setConnectionMode(Base::ConsoleSingleton::Direct);

    // No "StatusBar" observer attached: saveToLog() is a safe no-op.
    {
        Base::Builder3D builder;
        builder.beginSeparator();
        builder.endSeparator();
        builder.saveToLog();
    }

    BlockingObserver statusBar("StatusBar");
    Base::Console().attachObserver(&statusBar);

    std::thread worker([] {
        Base::Builder3D builder;
        builder.beginSeparator();
        builder.endSeparator();
        builder.saveToLog();
    });

    ASSERT_TRUE(statusBar.waitUntilEntered());

    std::promise<int> detachResult;
    auto detachFuture = detachResult.get_future();
    std::thread detacher([&] {
        Base::Console().detachObserver(&statusBar);
        detachResult.set_value(statusBar.completedCount.load());
    });

    EXPECT_EQ(detachFuture.wait_for(80ms), std::future_status::timeout);

    statusBar.release();

    ASSERT_EQ(detachFuture.wait_for(5s), std::future_status::ready);
    EXPECT_EQ(detachFuture.get(), 1);

    worker.join();
    detacher.join();
}

TEST(Console, ReentrantCallbackCanLogAttachAndSelfDetachWithoutDeadlock)
{
    Base::Console().setConnectionMode(Base::ConsoleSingleton::Direct);

    // 1. Inside its own callback, an observer can log, attach a new observer,
    //    detach a sibling observer (which must then be skipped by the outer loop),
    //    and detach itself without deadlocking.
    {
        std::mutex mutex;
        std::vector<CapturedLog> addedLogs;
        CapturingLogger addedObserver(addedLogs, mutex);
        bool addedAttached = false;
        std::atomic<bool> reentered {false};

        // Keep both observers in an array so &pair[0] < &pair[1] in address order.
        std::array<std::unique_ptr<CallbackObserver>, 2> pair;
        CallbackObserver* siblingPtr = nullptr;

        pair[1] = std::make_unique<CallbackObserver>(
            "SiblingObserver",
            [](CallbackObserver&, const std::string&) {}
        );
        siblingPtr = pair[1].get();

        pair[0] = std::make_unique<CallbackObserver>(
            "ReentrantObserver",
            [&](CallbackObserver& self, const std::string& msg) {
                if (msg == "outer-reentrant") {
                    Base::Console().message("inner-reentrant");
                    Base::Console().attachObserver(&addedObserver);
                    addedAttached = true;
                    Base::Console().detachObserver(siblingPtr);
                    Base::Console().detachObserver(&self);
                }
                else if (msg == "inner-reentrant") {
                    reentered.store(true);
                }
            }
        );

        // Ensure the callback observer is ordered first in std::set/std::map by pointer.
        if (pair[0].get() > pair[1].get()) {
            // Re-allocate pair[1] until its address is greater than pair[0], or swap roles.
            std::vector<std::unique_ptr<CallbackObserver>> hold;
            while (pair[0].get() > pair[1].get() && hold.size() < 64) {
                hold.push_back(std::move(pair[1]));
                pair[1] = std::make_unique<CallbackObserver>(
                    "SiblingObserver",
                    [](CallbackObserver&, const std::string&) {}
                );
            }
            siblingPtr = pair[1].get();
        }

        Base::Console().attachObserver(pair[0].get());
        Base::Console().attachObserver(pair[1].get());

        Base::Console().message("outer-reentrant");

        EXPECT_TRUE(reentered.load());
        EXPECT_TRUE(addedAttached);
        EXPECT_EQ(pair[0]->calls.load(), 2);
        // Sibling was detached during pair[0]'s callback before outer loop reached it.
        if (pair[0].get() < pair[1].get()) {
            EXPECT_EQ(pair[1]->calls.load(), 1);  // Only the inner-reentrant log before detach.
        }

        Base::Console().message("after-reentrant");
        Base::Console().detachObserver(&addedObserver);
        Base::Console().detachObserver(pair[1].get());
        Base::Console().detachObserver(pair[0].get());

        ASSERT_EQ(addedLogs.size(), 1U);
        EXPECT_EQ(addedLogs[0].msg, "after-reentrant");
    }

    // 2. Self-detach from inside sendLog() must still wait for ANOTHER thread that is
    //    concurrently inside the same observer's sendLog(), without deadlocking on itself.
    {
        std::mutex mutex;
        std::condition_variable cv;
        bool worker1Entered = false;
        bool allowWorker1Exit = false;
        std::atomic<int> worker1Done {0};
        std::promise<int> selfDetachResult;
        auto selfDetachFuture = selfDetachResult.get_future();

        CallbackObserver observer(
            "SelfDetachCrossThread",
            [&](CallbackObserver& self, const std::string& msg) {
                if (msg == "cross-worker-1") {
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        worker1Entered = true;
                    }
                    cv.notify_all();
                    std::unique_lock<std::mutex> lock(mutex);
                    cv.wait(lock, [&] { return allowWorker1Exit; });
                    worker1Done.store(1);
                }
                else if (msg == "cross-worker-2") {
                    Base::Console().detachObserver(&self);
                    selfDetachResult.set_value(worker1Done.load());
                }
            }
        );

        Base::Console().attachObserver(&observer);

        std::thread worker1([] { Base::Console().message("cross-worker-1"); });
        {
            std::unique_lock<std::mutex> lock(mutex);
            ASSERT_TRUE(cv.wait_for(lock, 5s, [&] { return worker1Entered; }));
        }

        std::thread worker2([] { Base::Console().message("cross-worker-2"); });

        EXPECT_EQ(selfDetachFuture.wait_for(80ms), std::future_status::timeout);

        {
            std::lock_guard<std::mutex> lock(mutex);
            allowWorker1Exit = true;
        }
        cv.notify_all();

        ASSERT_EQ(selfDetachFuture.wait_for(5s), std::future_status::ready);
        EXPECT_EQ(selfDetachFuture.get(), 1);

        worker1.join();
        worker2.join();
    }

    // 3. Two threads simultaneously inside a one-shot observer's sendLog() both calling
    //    detachObserver(this) must complete without deadlocking each other.
    {
        std::mutex mutex;
        std::condition_variable cv;
        int entered = 0;

        CallbackObserver oneShot(
            "OneShotObserver",
            [&](CallbackObserver& self, const std::string& msg) {
                if (msg != "one-shot-trigger") {
                    return;
                }
                {
                    std::unique_lock<std::mutex> lock(mutex);
                    ++entered;
                    cv.notify_all();
                    cv.wait_for(lock, 5s, [&] { return entered >= 2; });
                }
                Base::Console().detachObserver(&self);
            }
        );

        Base::Console().attachObserver(&oneShot);

        std::promise<void> done1;
        std::promise<void> done2;
        auto f1 = done1.get_future();
        auto f2 = done2.get_future();

        std::thread t1([&] {
            Base::Console().message("one-shot-trigger");
            done1.set_value();
        });
        std::thread t2([&] {
            Base::Console().message("one-shot-trigger");
            done2.set_value();
        });

        ASSERT_EQ(f1.wait_for(5s), std::future_status::ready);
        ASSERT_EQ(f2.wait_for(5s), std::future_status::ready);
        t1.join();
        t2.join();
    }
}

TEST(Console, ConcurrentAttachDetachLogAndStatusQueries)
{
    Base::Console().setConnectionMode(Base::ConsoleSingleton::Direct);
    ChurnObserver::corrupted.store(0);

    Py_Initialize();
    PyGILState_STATE gilState = PyGILState_Ensure();
    PyObject* previousGeneralError = Base::PyExc_FC_GeneralError;
    if (!Base::PyExc_FC_GeneralError) {
        Base::PyExc_FC_GeneralError = PyExc_RuntimeError;
    }

    static PyModuleDef testConsoleModuleDef = {
        PyModuleDef_HEAD_INIT,
        "_ConsoleTestModule",
        nullptr,
        -1,
        nullptr,
        nullptr,
        nullptr,
        nullptr,
        nullptr
    };
    PyObject* module = PyModule_Create(&testConsoleModuleDef);
    ASSERT_NE(module, nullptr);
    ASSERT_EQ(Base::ConsoleModulePy::addModuleMethods(module), 0);

    PyObject* fnGetObservers = PyObject_GetAttrString(module, "GetObservers");
    PyObject* fnGetStatus = PyObject_GetAttrString(module, "GetStatus");
    PyObject* fnSetStatus = PyObject_GetAttrString(module, "SetStatus");
    ASSERT_NE(fnGetObservers, nullptr);
    ASSERT_NE(fnGetStatus, nullptr);
    ASSERT_NE(fnSetStatus, nullptr);

    std::atomic<bool> stop {false};

    auto logWorker = [&stop](int id) {
        for (int i = 0; !stop.load(std::memory_order_relaxed) || i < 40; ++i) {
            Base::Console().message("worker {} msg {}", id, i);
            Base::Console().log("worker {} log {}", id, i);
            Base::Console().warning("worker {} wrn {}", id, i);
            if (i >= 400) {
                break;
            }
        }
    };

    std::thread logger1(logWorker, 1);
    std::thread logger2(logWorker, 2);

    std::thread churner([&] {
        for (int i = 0; i < 120; ++i) {
            const char* obsName = (i % 3 == 0) ? nullptr : "ChurnObserver";
            auto obs = std::make_unique<ChurnObserver>(obsName);
            obs->bLog = (i % 2 == 0);
            Base::Console().attachObserver(obs.get());

            if (obsName) {
                obs->bWrn = false;
                (void)Base::Console().get(obsName);
                (void)Base::Console().isMsgTypeEnabled(obsName, Base::ConsoleSingleton::MsgType_Wrn);
                (void)Base::Console().setEnabledMsgType(
                    obsName,
                    Base::ConsoleSingleton::MsgType_Wrn,
                    true
                );
            }

            Base::Console().detachObserver(obs.get());
            // Destroy immediately after detachObserver returns to catch UAF under TSan/ASan.
            obs.reset();
        }
        stop.store(true, std::memory_order_relaxed);
    });

    for (int i = 0; i < 120; ++i) {
        PyObject* observers = PyObject_CallNoArgs(fnGetObservers);
        ASSERT_NE(observers, nullptr);
        EXPECT_TRUE(PyList_Check(observers));
        Py_DECREF(observers);

        PyObject* status = PyObject_CallFunction(fnGetStatus, "ss", "ChurnObserver", "Log");
        ASSERT_NE(status, nullptr);
        Py_DECREF(status);

        PyObject* missingStatus = PyObject_CallFunction(fnGetStatus, "ss", "NoSuchObserver", "Log");
        ASSERT_EQ(missingStatus, Py_None);
        Py_DECREF(missingStatus);

        PyObject* setRes = PyObject_CallFunction(
            fnSetStatus,
            "ssO",
            "ChurnObserver",
            "Wrn",
            (i % 2 == 0) ? Py_True : Py_False
        );
        if (setRes) {
            Py_DECREF(setRes);
        }
        else {
            PyErr_Clear();
        }
    }

    churner.join();
    stop.store(true, std::memory_order_relaxed);
    logger1.join();
    logger2.join();

    EXPECT_EQ(ChurnObserver::corrupted.load(), 0);

    // Also exercise null-observer and null-name guards.
    Base::Console().attachObserver(nullptr);
    Base::Console().detachObserver(nullptr);
    EXPECT_EQ(Base::Console().get(nullptr), nullptr);
    EXPECT_EQ(Base::Console().setEnabledMsgType(nullptr, Base::ConsoleSingleton::MsgType_Err, false), 0U);
    EXPECT_FALSE(Base::Console().isMsgTypeEnabled(nullptr, Base::ConsoleSingleton::MsgType_Err));

    // Exercise SetStatus on an unknown observer explicitly.
    PyObject* setMissing = PyObject_CallFunction(fnSetStatus, "ssO", "NoSuchObserver", "Wrn", Py_True);
    EXPECT_EQ(setMissing, nullptr);
    PyErr_Clear();

    Py_DECREF(fnGetObservers);
    Py_DECREF(fnGetStatus);
    Py_DECREF(fnSetStatus);
    Py_DECREF(module);
    Base::PyExc_FC_GeneralError = previousGeneralError;
    if (PyErr_Occurred() != nullptr) {
        PyErr_Clear();
    }
    PyGILState_Release(gilState);
}

namespace Base
{
class ConsoleObserverFileTestAccess
{
public:
    static std::mutex& mutex(ConsoleObserverFile& observer) { return observer.writeMutex; }
    static std::ostream& stream(ConsoleObserverFile& observer) { return observer.cFileStream; }
};
}  // namespace Base

namespace
{

class FileObserverBuffer final: public std::streambuf
{
public:
    FileObserverBuffer(std::streambuf* original, std::mutex& mutex)
        : original(original)
        , mutex(mutex)
    {}
    std::streamsize xsputn(const char* data, std::streamsize size) override
    {
        record("put", std::string(data, size));
        return original->sputn(data, size);
    }
    int sync() override
    {
        record("flush", "");
        return original->pubsync();
    }
    std::string events;

private:
    void record(const std::string& event, const std::string& text)
    {
        const bool locked = std::async(std::launch::async, [this] {
            return mutex.try_lock() ? (mutex.unlock(), false) : true;
        }).get();
        events += event + (locked ? ":locked:" : ":unlocked:") + text + ";";
    }
    std::streambuf* original;
    std::mutex& mutex;
};

void sendFileObserverRecord(Base::ConsoleObserverFile& observer, const char* message)
{
    observer.sendLog("", message, Base::LogStyle::Message, Base::IntendedRecipient::All,
                     Base::ContentType::Untranslated);
}
std::string readFileBytes(const std::string& path)
{
    Base::ifstream file(Base::FileInfo(path), std::ios::in | std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

}  // namespace

TEST(Console, FileObserverSerializesRecords)
{
    tests::TempDirectory tempDir {"console_file_observer"};
    const std::string logPath = (tempDir.path() / "console.log").string();
    Base::ConsoleObserverFile observer(logPath.c_str());
    std::ostream& stream = Base::ConsoleObserverFileTestAccess::stream(observer);
    std::streambuf* original = stream.rdbuf();
    FileObserverBuffer proxy(original, Base::ConsoleObserverFileTestAccess::mutex(observer));
    stream.rdbuf(&proxy);
    sendFileObserverRecord(observer, "record-A\n");
    std::thread second([&] { sendFileObserverRecord(observer, "record-B\n"); });
    second.join();
    stream.rdbuf(original);
    ASSERT_EQ(
        proxy.events,
        "put:locked:Msg: ;put:locked:record-A\n;flush:locked:;"
        "put:locked:Msg: ;put:locked:record-B\n;flush:locked:;"
    );
    const std::string base = std::string("\xEF\xBB\xBF") + "Msg: record-A\nMsg: record-B\n";
    ASSERT_EQ(readFileBytes(logPath), base);

    std::promise<void> start;
    const auto gate = start.get_future().share();
    auto writer = [&](const char* message) {
        gate.wait();
        sendFileObserverRecord(observer, message);
    };
    std::thread first(writer, "concurrent-A\n");
    std::thread third(writer, "concurrent-B\n");
    start.set_value();
    first.join();
    third.join();
    const std::string actual = readFileBytes(logPath);
    EXPECT_TRUE(
        actual == base + "Msg: concurrent-A\nMsg: concurrent-B\n"
        || actual == base + "Msg: concurrent-B\nMsg: concurrent-A\n"
    );
}

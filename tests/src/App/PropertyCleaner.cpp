// SPDX-License-Identifier: LGPL-2.1-or-later

/****************************************************************************
 *   Copyright (c) 2026 FreeCAD contributors                               *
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
 *   License along with this library; see the file COPYING.LIB.  If not,    *
 *   write to the Free Software Foundation, Inc., 59 Temple Place,          *
 *   Suite 330, Boston, MA  02111-1307, USA                                 *
 *                                                                          *
 ****************************************************************************/

#include <gtest/gtest.h>

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

#include <App/Property.h>
#include <App/PropertyContainer.h>
#include <App/PropertyStandard.h>

namespace
{

class CleanerTestContainer final: public App::PropertyContainer
{
};

class ReusableBarrier
{
public:
    explicit ReusableBarrier(int count)
        : count(count)
    {}

    void wait()
    {
        std::unique_lock<std::mutex> lock(mutex);
        const int current = generation;
        if (++waiting == count) {
            waiting = 0;
            ++generation;
            condition.notify_all();
        }
        else {
            condition.wait(lock, [this, current] { return generation != current; });
        }
    }

private:
    const int count;
    int waiting {0};
    int generation {0};
    std::mutex mutex;
    std::condition_variable condition;
};

struct DestructionRecord
{
    std::atomic<int> constructed {0};
    std::atomic<int> destroyed {0};
    std::atomic<int> wrongThread {0};
    std::thread::id owner;
};

class TrackedCleanerProperty final: public App::PropertyInteger
{
public:
    explicit TrackedCleanerProperty(DestructionRecord& record)
        : record(record)
    {
        record.constructed.fetch_add(1, std::memory_order_relaxed);
    }

    ~TrackedCleanerProperty() override
    {
        if (std::this_thread::get_id() != record.owner) {
            record.wrongThread.fetch_add(1, std::memory_order_relaxed);
        }
        record.destroyed.fetch_add(1, std::memory_order_relaxed);
    }

private:
    DestructionRecord& record;
};

// Removes the notifying property itself and runs a nested setter inside the
// same callback. The nested guard must not drain the outer removal.
class NestedRemovalContainer final: public App::PropertyContainer
{
public:
    App::PropertyInteger* nested {nullptr};
    DestructionRecord* record {nullptr};
    std::atomic<int>* aliveDuringCallback {nullptr};

    void onChanged(const App::Property* property) override
    {
        App::Property::destroy(const_cast<App::Property*>(property));
        if (nested) {
            nested->setValue(1);
        }
        if (aliveDuringCallback) {
            const bool alive = record->destroyed.load(std::memory_order_relaxed) == 0;
            aliveDuringCallback->store(alive ? 1 : -1, std::memory_order_relaxed);
        }
    }
};

// Queues one sibling property and the notifying property itself while the
// setter callback is active. The first callback of every thread waits so all
// guards are active before any removal queue is drained.
class ConcurrentRemovalContainer final: public App::PropertyContainer
{
public:
    App::Property* victim {nullptr};
    DestructionRecord* record {nullptr};
    ReusableBarrier* firstCallbackBarrier {nullptr};
    std::atomic<int>* callbacks {nullptr};
    std::atomic<int>* earlyDestructions {nullptr};

    void onChanged(const App::Property* property) override
    {
        callbacks->fetch_add(1, std::memory_order_relaxed);
        const int destroyedBefore = record->destroyed.load(std::memory_order_relaxed);
        App::Property::destroy(victim);
        App::Property::destroy(const_cast<App::Property*>(property));
        if (record->destroyed.load(std::memory_order_relaxed) != destroyedBefore) {
            earlyDestructions->fetch_add(1, std::memory_order_relaxed);
        }
        if (firstCallbackBarrier) {
            auto* barrier = firstCallbackBarrier;
            firstCallbackBarrier = nullptr;
            barrier->wait();
        }
    }
};

}  // namespace

TEST(PropertyCleaner, SelfRemovalSurvivesNestedSetterDuringCallback)
{
    DestructionRecord record;
    record.owner = std::this_thread::get_id();

    App::PropertyInteger nested;
    std::atomic<int> aliveDuringCallback {-1};
    NestedRemovalContainer container;
    container.nested = &nested;
    container.record = &record;
    container.aliveDuringCallback = &aliveDuringCallback;

    auto* property = new TrackedCleanerProperty(record);
    property->setContainer(&container);
    property->setValue(3);

    EXPECT_EQ(aliveDuringCallback.load(), 1);
    EXPECT_EQ(record.destroyed.load(), 0);
    EXPECT_EQ(property->getValue(), 3);

    // The self-skip keeps the property queued until another guard on this
    // thread drains it.
    App::PropertyInteger later;
    later.touch();
    EXPECT_EQ(record.destroyed.load(), 1);
    EXPECT_EQ(record.wrongThread.load(), 0);
}

TEST(PropertyCleaner, QueuedDestructionFollowsTheOwningThread)
{
    DestructionRecord record;
    record.owner = std::this_thread::get_id();

    CleanerTestContainer container;
    std::atomic<int> aliveDuringCallback {-1};
    auto* property = new TrackedCleanerProperty(record);
    property->setContainer(&container);
    auto connection = property->signalChanged.connect([&](const App::Property&) {
        App::Property::destroy(property);
        const bool alive = record.destroyed.load(std::memory_order_relaxed) == 0;
        aliveDuringCallback.store(alive ? 1 : -1, std::memory_order_relaxed);
    });

    property->setValue(1);
    connection.disconnect();

    ASSERT_EQ(aliveDuringCallback.load(), 1);
    ASSERT_EQ(record.destroyed.load(), 0);

    // A guard on another thread must not drain a removal queued by this
    // thread.
    std::thread other([&] {
        App::PropertyInteger unrelated;
        unrelated.touch();
    });
    other.join();
    EXPECT_EQ(record.destroyed.load(), 0);
    EXPECT_EQ(record.wrongThread.load(), 0);

    // The next guard on the owning thread drains the queue.
    App::PropertyInteger owningThreadGuard;
    owningThreadGuard.touch();
    EXPECT_EQ(record.destroyed.load(), 1);
    EXPECT_EQ(record.wrongThread.load(), 0);
}

TEST(PropertyCleaner, ConcurrentDetachedRestorationDestroysOnOwningThread)
{
    constexpr int threadCount = 4;
    constexpr int iterations = 50;

    std::vector<DestructionRecord> records(threadCount);
    std::atomic<int> callbacks {0};
    std::atomic<int> earlyDestructions {0};
    ReusableBarrier firstCallbackBarrier(threadCount);
    std::atomic<bool> start {false};

    auto worker = [&](int index) {
        records[index].owner = std::this_thread::get_id();
        ConcurrentRemovalContainer container;
        container.record = &records[index];
        container.callbacks = &callbacks;
        container.earlyDestructions = &earlyDestructions;
        container.firstCallbackBarrier = &firstCallbackBarrier;

        while (!start.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }

        for (int iteration = 0; iteration < iterations; ++iteration) {
            auto* victim = new TrackedCleanerProperty(records[index]);
            auto* trigger = new TrackedCleanerProperty(records[index]);
            container.victim = victim;
            trigger->setContainer(&container);
            trigger->setValue(iteration);

            // The trigger survived its own callback. A guard for another
            // detached property drains it on this thread.
            App::PropertyInteger drain;
            drain.touch();
        }
    };

    std::vector<std::thread> workers;
    workers.reserve(threadCount);
    for (int index = 0; index < threadCount; ++index) {
        workers.emplace_back(worker, index);
    }
    start.store(true, std::memory_order_release);
    for (auto& workerThread : workers) {
        workerThread.join();
    }

    for (const auto& record : records) {
        EXPECT_EQ(record.constructed.load(), 2 * iterations);
        EXPECT_EQ(record.destroyed.load(), 2 * iterations);
        EXPECT_EQ(record.wrongThread.load(), 0);
    }
    EXPECT_EQ(callbacks.load(), threadCount * iterations);
    EXPECT_EQ(earlyDestructions.load(), 0);
}

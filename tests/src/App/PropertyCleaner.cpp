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
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>
#include <vector>

#include <App/Application.h>
#include <App/Document.h>
#include <App/FeatureTest.h>
#include <App/Property.h>
#include <App/PropertyContainer.h>
#include <App/PropertyLinks.h>
#include <App/PropertyStandard.h>
#include <Base/Reader.h>

#include <src/App/InitApplication.h>

namespace App::CleanerTest
{
class CountingProperty final: public App::PropertyInteger
{
    TYPESYSTEM_HEADER_WITH_OVERRIDE();
public:
    ~CountingProperty() override { ++destroyed; }
    static std::atomic<int> destroyed;
};
std::atomic<int> CountingProperty::destroyed {0};
}  // namespace App::CleanerTest

TYPESYSTEM_SOURCE(App::CleanerTest::CountingProperty, App::PropertyInteger)

namespace
{

class CleanerTestContainer final: public App::PropertyContainer
{
};

class XLinkListProbe final: public App::PropertyXLinkList
{
public:
    using App::PropertyXLinkSubList::detachChildLinks;

    bool childrenDetached() const
    {
        for (const auto& link : _Links) {
            if (link.getContainer()) {
                return false;
            }
        }
        return true;
    }
};

class XLinkContainerProbe final: public App::PropertyXLinkContainer
{
public:
    using App::PropertyXLinkContainer::detachChildLinks;

    App::Property* Copy() const override
    {
        return nullptr;
    }

    void Paste(const App::Property&) override
    {}

    void getLinksTo(
        std::vector<App::ObjectIdentifier>&,
        App::DocumentObject*,
        const char* = nullptr,
        bool = false
    ) const override
    {}

    bool adjustLink(const std::set<App::DocumentObject*>&) override
    {
        return false;
    }

    App::Property* CopyOnLinkReplace(
        const App::DocumentObject*,
        App::DocumentObject*,
        App::DocumentObject*
    ) const override
    {
        return nullptr;
    }

    void addLink(App::DocumentObject* object)
    {
        auto* link = createXLink();
        link->setValue(object);
        _XLinks[object->getFullName()].reset(link);
    }

    void addPlaceholderLink()
    {
        _XLinks["placeholder"].reset(createXLink());
    }

    void restoreLinks(const std::string& objectName)
    {
        const std::string xml = "<XLinks count=\"1\"><XLink name=\"" + objectName + "\"/></XLinks>";
        std::stringstream data(xml);
        Base::XMLReader reader("XLinks.xml", data);
        Restore(reader);
    }

    bool xlinksDetached() const
    {
        for (const auto& entry : _XLinks) {
            if (entry.second && entry.second->getContainer()) {
                return false;
            }
        }
        return true;
    }
};

class GuardedCallbackContainer final: public App::PropertyContainer
{
public:
    std::function<void()> callback;

    void onChanged(const App::Property*) override
    {
        if (callback) {
            callback();
        }
    }
};

// Releases worker threads from their start wait without polling. A missed
// deadline marks the gate expired and wakes every waiter so the test can join.
class StartGate
{
public:
    explicit StartGate(std::chrono::milliseconds timeout)
        : timeout(timeout)
    {}

    bool wait()
    {
        std::unique_lock<std::mutex> lock(mutex);
        if (!condition.wait_until(lock, std::chrono::steady_clock::now() + timeout, [this] {
                return opened || expired;
            })) {
            expired = true;
            condition.notify_all();
            return false;
        }
        return opened && !expired;
    }

    void open()
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            opened = true;
        }
        condition.notify_all();
    }

    bool timedOut() const
    {
        std::lock_guard<std::mutex> lock(mutex);
        return expired;
    }

private:
    const std::chrono::milliseconds timeout;
    mutable std::mutex mutex;
    std::condition_variable condition;
    bool opened {false};
    bool expired {false};
};

class ReusableBarrier
{
public:
    ReusableBarrier(int count, std::chrono::milliseconds timeout)
        : count(count)
        , timeout(timeout)
    {}

    // Returns false if the deadline expired before all participants arrived.
    // The failing waiter aborts the barrier and wakes the others so no thread
    // stays blocked and the test join cannot hang.
    bool wait()
    {
        std::unique_lock<std::mutex> lock(mutex);
        if (aborted) {
            return false;
        }
        const int current = generation;
        if (++waiting == count) {
            waiting = 0;
            ++generation;
            condition.notify_all();
            return true;
        }
        if (!condition.wait_until(lock, std::chrono::steady_clock::now() + timeout, [this, current] {
                return generation != current || aborted;
            })) {
            aborted = true;
            condition.notify_all();
            return false;
        }
        return !aborted;
    }

    bool timedOut() const
    {
        std::lock_guard<std::mutex> lock(mutex);
        return aborted;
    }

private:
    const int count;
    const std::chrono::milliseconds timeout;
    int waiting {0};
    int generation {0};
    mutable std::mutex mutex;
    std::condition_variable condition;
    bool aborted {false};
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
    std::atomic<int>* syncFailures {nullptr};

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
            if (!barrier->wait() && syncFailures) {
                syncFailures->fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
};

}  // namespace

TEST(PropertyCleaner, OrdinaryRemovalDefersRetirementUntilAnExistingCleanerScope)
{
    tests::initApplication();
    if (App::CleanerTest::CountingProperty::getClassTypeId().isBad()) {
        App::CleanerTest::CountingProperty::init();
    }
    App::CleanerTest::CountingProperty::destroyed.store(0);
    bool added = false;
    bool removed = false;
    int afterRemoval = -1;
    int afterDrain = -1;
    std::thread worker([&] {
        CleanerTestContainer container;
        added = container.addDynamicProperty(
                    "App::CleanerTest::CountingProperty", "Tracked") != nullptr;
        if (added) {
            removed = container.removeDynamicProperty("Tracked");
            afterRemoval = App::CleanerTest::CountingProperty::destroyed.load();
            App::PropertyInteger later;
            later.touch();
            afterDrain = App::CleanerTest::CountingProperty::destroyed.load();
        }
    });
    worker.join();
    EXPECT_TRUE(added);
    EXPECT_TRUE(removed);
    EXPECT_EQ(afterRemoval, 0);
    EXPECT_EQ(afterDrain, 1);
}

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
    constexpr auto syncTimeout = std::chrono::seconds(15);

    std::vector<DestructionRecord> records(threadCount);
    std::atomic<int> callbacks {0};
    std::atomic<int> earlyDestructions {0};
    std::atomic<int> syncFailures {0};
    StartGate startGate(syncTimeout);
    ReusableBarrier firstCallbackBarrier(threadCount, syncTimeout);

    auto worker = [&](int index) {
        records[index].owner = std::this_thread::get_id();
        ConcurrentRemovalContainer container;
        container.record = &records[index];
        container.callbacks = &callbacks;
        container.earlyDestructions = &earlyDestructions;
        container.syncFailures = &syncFailures;
        container.firstCallbackBarrier = &firstCallbackBarrier;

        if (!startGate.wait()) {
            syncFailures.fetch_add(1, std::memory_order_relaxed);
            return;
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
    startGate.open();
    for (auto& workerThread : workers) {
        workerThread.join();
    }

    EXPECT_FALSE(startGate.timedOut()) << "workers timed out waiting for the start signal";
    EXPECT_FALSE(firstCallbackBarrier.timedOut())
        << "workers timed out at the first-callback barrier";
    EXPECT_EQ(syncFailures.load(), 0) << "a synchronization deadline expired";

    for (const auto& record : records) {
        EXPECT_EQ(record.constructed.load(), 2 * iterations);
        EXPECT_EQ(record.destroyed.load(), 2 * iterations);
        EXPECT_EQ(record.wrongThread.load(), 0);
    }
    EXPECT_EQ(callbacks.load(), threadCount * iterations);
    EXPECT_EQ(earlyDestructions.load(), 0);
}

class PropertyCleanerXLinkTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
    }

    void SetUp() override
    {
        _docName = App::GetApplication().getUniqueDocumentName("cleaner-xlink");
        _doc = App::GetApplication().newDocument(_docName.c_str(), "testUser");
        ASSERT_NE(_doc, nullptr);
        _owner = _doc->addObject<App::FeatureTest>("Owner");
        _linked = _doc->addObject<App::FeatureTest>("Linked");
        ASSERT_NE(_owner, nullptr);
        ASSERT_NE(_linked, nullptr);
    }

    void TearDown() override
    {
        App::GetApplication().closeDocument(_docName.c_str());
    }

    // Queue a property for removal and free its container while a cleaner
    // guard is still active. The guard drains the queue after the container is
    // gone, which is the post-close teardown order from the regression.
    void retireAfterContainerDestruction(App::Property* property)
    {
        GuardedCallbackContainer callbackContainer;
        bool removed = false;
        callbackContainer.callback = [&] {
            removed = true;
            App::Property::destroy(property);
            _doc->removeObject(_owner->getNameInDocument());
            poisonFreedContainer();
        };

        App::PropertyInteger driver;
        driver.setContainer(&callbackContainer);
        driver.setValue(1);

        EXPECT_TRUE(removed);
        EXPECT_EQ(_doc->getObject("Owner"), nullptr);
    }

    void poisonFreedContainer()
    {
        for (int index = 0; index < 64; ++index) {
            auto block = std::make_unique<unsigned char[]>(sizeof(App::FeatureTest));
            std::memset(block.get(), 0xAB, sizeof(App::FeatureTest));
            _poison.push_back(std::move(block));
        }
    }

    std::string _docName;
    App::Document* _doc {};
    App::FeatureTest* _owner {};
    App::FeatureTest* _linked {};
    std::vector<std::unique_ptr<unsigned char[]>> _poison;
};

TEST_F(PropertyCleanerXLinkTest, postCloseDrainRetiresPropertyXLinkList)
{
    auto* property = new XLinkListProbe;
    property->setContainer(_owner);
    property->setValues({_linked});
    ASSERT_FALSE(property->childrenDetached());

    retireAfterContainerDestruction(property);

    // Reaching here means the queued list property was deleted only after the
    // owner was gone, and its child links did not dereference the freed
    // container in their destructors.
}

TEST_F(PropertyCleanerXLinkTest, postCloseDrainRetiresPropertyXLinkContainerLinks)
{
    auto* property = new XLinkContainerProbe;
    property->setContainer(_owner);
    property->addLink(_linked);
    ASSERT_FALSE(property->xlinksDetached());

    retireAfterContainerDestruction(property);
}

TEST_F(PropertyCleanerXLinkTest, postCloseDrainRetiresPropertyXLinkContainerRestores)
{
    auto* property = new XLinkContainerProbe;
    property->setContainer(_owner);
    property->restoreLinks("Linked");

    retireAfterContainerDestruction(property);
}

TEST_F(PropertyCleanerXLinkTest, detachedXLinkListChildLinksAreCleared)
{
    XLinkListProbe property;
    property.setContainer(_owner);
    property.append(nullptr);
    ASSERT_FALSE(property.childrenDetached());

    property.setContainer(nullptr);
    property.detachChildLinks();
    EXPECT_TRUE(property.childrenDetached());

    _doc->removeObject(_owner->getNameInDocument());
}

TEST_F(PropertyCleanerXLinkTest, detachedXLinkContainerLinksAreCleared)
{
    XLinkContainerProbe property;
    property.setContainer(_owner);
    property.addPlaceholderLink();
    ASSERT_FALSE(property.xlinksDetached());

    property.setContainer(nullptr);
    property.detachChildLinks();
    EXPECT_TRUE(property.xlinksDetached());

    _doc->removeObject(_owner->getNameInDocument());
}

TEST_F(PropertyCleanerXLinkTest, detachedXLinkContainerRestoresAreCleared)
{
    XLinkContainerProbe property;
    property.setContainer(_owner);
    property.restoreLinks("Linked");
    property.detachChildLinks();
    property.afterRestore();
    EXPECT_TRUE(property.xlinksDetached());

    property.breakLink(_linked, false);
    property.setContainer(nullptr);
    _doc->removeObject(_owner->getNameInDocument());
}

TEST_F(PropertyCleanerXLinkTest, liveContainerDestructionKeepsChildCleanup)
{
    auto* list = new XLinkListProbe;
    list->setContainer(_owner);
    list->setValues({_linked});
    delete list;

    auto* container = new XLinkContainerProbe;
    container->setContainer(_owner);
    container->addPlaceholderLink();
    delete container;
}

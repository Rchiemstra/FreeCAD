// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "App/Application.h"
#include "App/Document.h"
#include "App/DocumentObject.h"
#include "App/DocumentObjectGroup.h"
#include "App/DocumentObserver.h"
#include "App/ElementNamingUtils.h"
#include "App/FeatureTest.h"
#include "App/GeoFeature.h"
#include "App/PropertyLinks.h"
#include "src/App/InitApplication.h"

namespace PropertyLinksReferenceRegistry
{

class GeoFeature: public App::GeoFeature
{
    TYPESYSTEM_HEADER_WITH_OVERRIDE();

public:
    App::ElementNamePair getElementName(const char* name, App::GeoFeature::ElementNameType type) const override
    {
        (void)type;
        if (!name || !name[0]) {
            return {};
        }
        return {std::string(Data::ELEMENT_MAP_PREFIX) + name, name};
    }
};

}  // namespace PropertyLinksReferenceRegistry

TYPESYSTEM_SOURCE(PropertyLinksReferenceRegistry::GeoFeature, App::GeoFeature)

namespace
{

struct BlockingLabelReferenceState
{
    std::promise<void> entered;
    std::promise<void> release;
    std::promise<void> destructionStarted;
    std::promise<void> deletionFinished;
    std::atomic<bool> callbackReturned {false};
};

/// A registered link property that pauses inside the label-update callback so
/// the test can deterministically destroy it while the update is in flight.
class BlockingLabelReferenceProperty: public App::PropertyLinkSub
{
public:
    explicit BlockingLabelReferenceProperty(std::shared_ptr<BlockingLabelReferenceState> state)
        : state(std::move(state))
    {}

    ~BlockingLabelReferenceProperty() override
    {
        state->destructionStarted.set_value();
    }

    App::Property*
    CopyOnLabelChange(App::DocumentObject* obj, const std::string& ref, const char* newLabel)
        const override
    {
        (void)obj;
        (void)ref;
        (void)newLabel;
        auto* shared = state.get();
        shared->entered.set_value();
        shared->release.get_future().wait();
        shared->callbackReturned.store(true, std::memory_order_release);
        return nullptr;
    }

private:
    std::shared_ptr<BlockingLabelReferenceState> state;
};

class PropertyLinksReferenceRegistryTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
    }

    void SetUp() override
    {
        _docName = App::GetApplication().getUniqueDocumentName("property_links");
        _doc = App::GetApplication().newDocument(_docName.c_str(), "testUser");
        ASSERT_NE(_doc, nullptr);

        _group = _doc->addObject<App::DocumentObjectGroup>("ReferenceGroup");
        ASSERT_NE(_group, nullptr);
        _group->Label.setValue("Parent");

        _child = _doc->addObject<PropertyLinksReferenceRegistry::GeoFeature>("Child");
        ASSERT_NE(_child, nullptr);
        _child->Label.setValue("Child");
        _group->addObject(_child);

        _ownerA = _doc->addObject<App::FeatureTest>("OwnerA");
        _ownerB = _doc->addObject<App::FeatureTest>("OwnerB");
        _ownerC = _doc->addObject<App::FeatureTest>("OwnerC");
        ASSERT_NE(_ownerA, nullptr);
        ASSERT_NE(_ownerB, nullptr);
        ASSERT_NE(_ownerC, nullptr);

        _ownerA->LinkSub.setValue(_group, {"$Child.Face1"});
        _ownerB->LinkSub.setValue(_group, {"$Child.Face1"});
    }

    void TearDown() override
    {
        App::GetApplication().closeDocument(_docName.c_str());
    }

    void registerElement(App::PropertyLinkSub& property)
    {
        std::string sub = "Face1";
        App::PropertyLinkBase::ShadowSub shadow;
        shadow.newName = "Face1";
        property._registerElementReference(_child, sub, shadow);
    }

    std::string _docName;
    App::Document* _doc {nullptr};
    App::DocumentObjectGroup* _group {nullptr};
    App::DocumentObject* _child {nullptr};
    App::FeatureTest* _ownerA {nullptr};
    App::FeatureTest* _ownerB {nullptr};
    App::FeatureTest* _ownerC {nullptr};
};

TEST_F(PropertyLinksReferenceRegistryTest, GetElementReferencesReturnsSnapshotAcrossUnregistration)
{
    const auto& snapshot = App::PropertyLinkBase::getElementReferences(_child);
    ASSERT_EQ(snapshot.size(), 2U);
    ASSERT_TRUE(snapshot.contains(&_ownerA->LinkSub));
    ASSERT_TRUE(snapshot.contains(&_ownerB->LinkSub));

    std::promise<void> started;
    auto unregister = std::async(std::launch::async, [&] {
        started.get_future().wait();
        _ownerA->LinkSub.unregisterElementReference();
    });
    started.set_value();
    unregister.get();

    EXPECT_EQ(snapshot.size(), 2U);
    EXPECT_TRUE(snapshot.contains(&_ownerA->LinkSub));
    EXPECT_TRUE(snapshot.contains(&_ownerB->LinkSub));
}

TEST_F(PropertyLinksReferenceRegistryTest, UpdateLabelReferencesCopiesEveryRegisteredProperty)
{
    auto updates = App::PropertyLinkBase::updateLabelReferences(_child, "Renamed");
    ASSERT_EQ(updates.size(), 2U);
    for (const auto& entry : updates) {
        ASSERT_NE(entry.first, nullptr);
        auto* copy = dynamic_cast<App::PropertyLinkSub*>(entry.second.get());
        ASSERT_NE(copy, nullptr);
        ASSERT_EQ(copy->getSubValues().size(), 1U);
        EXPECT_EQ(copy->getSubValues().front(), "$Renamed.Face1");
    }

    EXPECT_TRUE(App::PropertyLinkBase::updateLabelReferences(_group, "Renamed").empty());
    EXPECT_TRUE(App::PropertyLinkBase::updateLabelReferences(nullptr, "Renamed").empty());

    _ownerA->LinkSub.registerLabelReferences({"Extra"}, false);
    EXPECT_EQ(App::PropertyLinkBase::updateLabelReferences(_child, "Renamed").size(), 2U);
    _ownerA->LinkSub.registerLabelReferences({"Child"}, true);
    EXPECT_EQ(App::PropertyLinkBase::updateLabelReferences(_child, "Renamed").size(), 2U);

    _ownerA->LinkSub.unregisterLabelReferences();
    EXPECT_EQ(App::PropertyLinkBase::updateLabelReferences(_child, "Renamed").size(), 1U);
    _ownerB->LinkSub.unregisterLabelReferences();
    EXPECT_TRUE(App::PropertyLinkBase::updateLabelReferences(_child, "Renamed").empty());
}

TEST_F(PropertyLinksReferenceRegistryTest, UpdateLabelReferencesSkipsUnusableRegistrations)
{
    App::PropertyLinkSub detached;
    detached.registerLabelReferences({"Child"});
    _ownerC->LinkSub.registerLabelReferences({"Child"});

    auto updates = App::PropertyLinkBase::updateLabelReferences(_child, "Renamed");
    ASSERT_EQ(updates.size(), 2U);
    for (const auto& entry : updates) {
        EXPECT_TRUE(entry.first == &_ownerA->LinkSub || entry.first == &_ownerB->LinkSub);
    }

    _ownerC->LinkSub.unregisterLabelReferences();
}

TEST_F(PropertyLinksReferenceRegistryTest, ElementReferenceUpdatesUseSnapshots)
{
    EXPECT_EQ(App::PropertyLinkBase::getElementReferences(_group).size(), 0U);

    App::PropertyLinkBase::updateElementReferences(_child);
    EXPECT_EQ(App::PropertyLinkBase::getElementReferences(_child).size(), 2U);

    App::PropertyLinkBase::updateElementReferences(_group);
    App::PropertyLinkBase::updateElementReferences(nullptr);
    EXPECT_EQ(App::PropertyLinkBase::getElementReferences(_child).size(), 2U);

    std::vector<App::DocumentT> documents {App::DocumentT(_doc), App::DocumentT("missing_document")};
    App::PropertyLinkBase::updateAllElementReferences(documents);
    EXPECT_EQ(App::PropertyLinkBase::getElementReferences(_child).size(), 2U);

    std::vector<App::DocumentT> missingOnly {App::DocumentT("missing_document")};
    App::PropertyLinkBase::updateAllElementReferences(missingOnly);
    App::PropertyLinkBase::updateAllElementReferences({});
}

TEST_F(PropertyLinksReferenceRegistryTest, RegisterElementReferenceWithoutShadowUpdatesIndex)
{
    App::PropertyLinkSub property;
    std::string sub = "Face1";
    App::PropertyLinkBase::ShadowSub shadow;
    property._registerElementReference(_child, sub, shadow);
    EXPECT_EQ(App::PropertyLinkBase::getElementReferences(_child).size(), 3U);

    property.unregisterElementReference();
    property.unregisterElementReference();
    EXPECT_EQ(App::PropertyLinkBase::getElementReferences(_child).size(), 2U);
}

TEST_F(PropertyLinksReferenceRegistryTest, ConcurrentIndexMutationKeepsSnapshotsSafe)
{
    constexpr int iterations = 500;
    std::promise<void> started;
    std::atomic<bool> missing {false};

    auto writer = std::async(std::launch::async, [&] {
        started.get_future().wait();
        for (int i = 0; i < iterations; ++i) {
            App::PropertyLinkSub property;
            property.registerLabelReferences({"Child"});
            registerElement(property);
            const auto snapshot = App::PropertyLinkBase::getElementReferences(_child);
            if (!snapshot.contains(&property)) {
                missing.store(true, std::memory_order_relaxed);
            }
        }
    });

    started.set_value();
    for (int i = 0; i < iterations; ++i) {
        App::PropertyLinkSub property;
        property.registerLabelReferences({"Child"});
        registerElement(property);
        const auto snapshot = App::PropertyLinkBase::getElementReferences(_child);
        if (!snapshot.contains(&property)) {
            missing.store(true, std::memory_order_relaxed);
        }
    }
    writer.get();

    EXPECT_FALSE(missing.load(std::memory_order_relaxed));
    EXPECT_EQ(App::PropertyLinkBase::getElementReferences(_child).size(), 2U);
    EXPECT_EQ(App::PropertyLinkBase::updateLabelReferences(_child, "Renamed").size(), 2U);
}

TEST_F(PropertyLinksReferenceRegistryTest, DestructionWaitsForInFlightLabelReferenceUpdate)
{
    auto state = std::make_shared<BlockingLabelReferenceState>();
    auto* property = new BlockingLabelReferenceProperty(state);
    property->setContainer(_ownerC);
    property->registerLabelReferences({_ownerC->Label.getStrValue()});

    auto entered = state->entered.get_future();
    auto destructionStarted = state->destructionStarted.get_future();
    auto deletionFinished = state->deletionFinished.get_future();

    std::thread updater([&] { App::PropertyLinkBase::updateLabelReferences(_ownerC, "Renamed"); });
    entered.wait();

    std::thread destroyer([&] {
        delete property;
        state->deletionFinished.set_value();
    });

    // The derived destructor runs first and records that destruction started.
    // The base destructor must then block in unregisterLabelReferences() on the
    // registry lock held by the update. If it does not, the address used by the
    // update is freed while the update is still in flight.
    destructionStarted.wait();
    EXPECT_EQ(deletionFinished.wait_for(std::chrono::seconds(2)), std::future_status::timeout);

    state->release.set_value();
    updater.join();
    EXPECT_EQ(deletionFinished.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    destroyer.join();

    EXPECT_TRUE(state->callbackReturned.load(std::memory_order_acquire));
}

}  // namespace

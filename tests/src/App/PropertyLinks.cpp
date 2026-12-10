// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#include <Base/Exception.h>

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

namespace PropertyLinksReferenceRegistry
{

class PoisonedGeoFeature: public App::GeoFeature
{
public:
    PoisonedGeoFeature()
    {
        constructionObserved().store(true, std::memory_order_release);
    }

    ~PoisonedGeoFeature() override
    {
        destructionObserved().store(true, std::memory_order_release);
    }

    static void* operator new(std::size_t size);
    static void operator delete(void* pointer) noexcept;
    static std::atomic<bool>& constructionObserved()
    {
        static std::atomic<bool> observed {false};
        return observed;
    }
    static std::atomic<bool>& destructionObserved()
    {
        static std::atomic<bool> observed {false};
        return observed;
    }
    static std::atomic<bool>& storageReleased()
    {
        static std::atomic<bool> released {false};
        return released;
    }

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

namespace PropertyLinksReferenceRegistry
{

constexpr std::size_t poisonedMappingSize = 1U << 20;

void* PoisonedGeoFeature::operator new(std::size_t size)
{
    if (size > poisonedMappingSize) {
        throw std::bad_alloc();
    }
    void* memory = ::mmap(
        nullptr,
        poisonedMappingSize,
        PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS,
        -1,
        0
    );
    if (memory == MAP_FAILED) {
        throw std::bad_alloc();
    }
    return memory;
}

void PoisonedGeoFeature::operator delete(void* pointer) noexcept
{
    if (pointer) {
        storageReleased().store(true, std::memory_order_release);
        ::munmap(pointer, poisonedMappingSize);
    }
}

}  // namespace PropertyLinksReferenceRegistry

namespace
{

/// Keeps a second document alive for the duration of one test.
class ForeignDocument
{
public:
    explicit ForeignDocument(const char* prefix)
        : name(App::GetApplication().getUniqueDocumentName(prefix))
        , document(App::GetApplication().newDocument(name.c_str(), "testUser"))
    {}
    ~ForeignDocument()
    {
        if (document) {
            App::GetApplication().closeDocument(name.c_str());
        }
    }
    ForeignDocument(const ForeignDocument&) = delete;
    ForeignDocument& operator=(const ForeignDocument&) = delete;

    std::string name;
    App::Document* document {nullptr};
};

struct BlockingLabelState
{
    std::promise<void> entered;
    std::promise<void> release;
};

/// Blocks inside the label update callback until the test releases it.
class BlockingLabelProperty: public App::PropertyLinkSub
{
public:
    explicit BlockingLabelProperty(std::shared_ptr<BlockingLabelState> state)
        : state(std::move(state))
    {}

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
        return nullptr;
    }

private:
    std::shared_ptr<BlockingLabelState> state;
};

struct DelayedVictimState
{
    std::promise<void> destructionStarted;
    std::promise<void> deletionFinished;
    std::atomic<bool> membersTornDown {false};
};

/// Unregisters at the start of its destructor, before its members are torn
/// down, and records when the unregister has returned.
class DelayedVictimProperty: public App::PropertyLinkSub
{
public:
    explicit DelayedVictimProperty(std::shared_ptr<DelayedVictimState> state)
        : state(std::move(state))
    {}

    ~DelayedVictimProperty() override
    {
        state->destructionStarted.set_value();
        unregisterLabelReferences();
        unregisterElementReference();
        state->membersTornDown.store(true, std::memory_order_release);
    }

private:
    std::shared_ptr<DelayedVictimState> state;
};

/// Records whether a label update ever calls into this property.
class TouchRecordingProperty: public App::PropertyLinkSub
{
public:
    explicit TouchRecordingProperty(std::atomic<bool>& touched)
        : touched(touched)
    {}

    App::Property*
    CopyOnLabelChange(App::DocumentObject* obj, const std::string& ref, const char* newLabel)
        const override
    {
        (void)obj;
        (void)ref;
        (void)newLabel;
        touched.store(true, std::memory_order_release);
        return nullptr;
    }

private:
    std::atomic<bool>& touched;
};

/// Records whether an element update calls into this property.
class ElementUpdateRecordingProperty: public App::PropertyLinkSub
{
public:
    explicit ElementUpdateRecordingProperty(std::atomic<bool>& called)
        : called(called)
    {}

    void updateElementReference(App::DocumentObject* feature, bool reverse, bool notify) override
    {
        (void)feature;
        (void)reverse;
        (void)notify;
        called.store(true, std::memory_order_release);
    }

private:
    std::atomic<bool>& called;
};

enum class LabelRole
{
    Reentrant,
    Victim,
};

struct SharedLabelState
{
    std::atomic<bool> reentrantReturned {false};
    std::atomic<bool> victimCalled {false};
};

/// Shared, mmap-backed label property. The reentrant role destroys a sibling
/// and empties the bucket from inside CopyOnLabelChange; the victim role
/// records being called. Both roles keep mmap/munmap backing so a deleted
/// victim's storage is unmapped immediately.
class SharedLabelProperty: public App::PropertyLinkSub
{
public:
    SharedLabelProperty(std::shared_ptr<SharedLabelState> state, LabelRole role)
        : state(std::move(state))
        , role(role)
    {}

    void setRole(LabelRole value)
    {
        role = value;
    }

    void setVictim(SharedLabelProperty* property)
    {
        victim = property;
    }

    App::Property*
    CopyOnLabelChange(App::DocumentObject* obj, const std::string& ref, const char* newLabel)
        const override
    {
        (void)obj;
        (void)ref;
        (void)newLabel;
        auto* shared = state.get();
        if (role == LabelRole::Reentrant) {
            auto* property = victim;
            victim = nullptr;
            delete property;
            const_cast<SharedLabelProperty*>(this)->unregisterLabelReferences();
            shared->reentrantReturned.store(true, std::memory_order_release);
        }
        else {
            shared->victimCalled.store(true, std::memory_order_release);
        }
        return nullptr;
    }

    static void* operator new(std::size_t size)
    {
        constexpr std::size_t mappingSize = 1U << 20;
        if (size > mappingSize) {
            throw std::bad_alloc();
        }
        void* memory = ::mmap(
            nullptr,
            mappingSize,
            PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS,
            -1,
            0
        );
        if (memory == MAP_FAILED) {
            throw std::bad_alloc();
        }
        return memory;
    }

    static void operator delete(void* pointer) noexcept
    {
        if (pointer) {
            ::munmap(pointer, 1U << 20);
        }
    }

private:
    std::shared_ptr<SharedLabelState> state;
    LabelRole role;
    mutable SharedLabelProperty* victim {nullptr};
};

enum class ElementRole
{
    Assailant,
    Victim,
};

/// Shared element property. The assailant unregisters its configured victims
/// (and optionally itself); the victim records that it was called.
class SharedElementProperty: public App::PropertyLinkSub
{
public:
    SharedElementProperty(ElementRole role, std::atomic<bool>* called)
        : role(role)
        , called(called)
    {}

    void setRole(ElementRole value)
    {
        role = value;
    }

    void setVictims(std::vector<App::PropertyLinkBase*> properties)
    {
        victims = std::move(properties);
    }

    void setUnregisterSelf(bool value)
    {
        self = value;
    }

    void updateElementReference(App::DocumentObject* feature, bool reverse, bool notify) override
    {
        (void)feature;
        (void)reverse;
        (void)notify;
        if (role == ElementRole::Assailant) {
            for (auto* property : victims) {
                property->unregisterElementReference();
            }
            if (self) {
                unregisterElementReference();
            }
        }
        else if (called) {
            called->store(true, std::memory_order_release);
        }
    }

private:
    ElementRole role;
    std::atomic<bool>* called {nullptr};
    std::vector<App::PropertyLinkBase*> victims;
    bool self {false};
};

template<typename T>
inline void orderByAddress(std::unique_ptr<T>& first, std::unique_ptr<T>& second)
{
    if (std::less<App::PropertyLinkBase*>()(second.get(), first.get())) {
        std::swap(first, second);
    }
}

/// Throws from updateElementReference to exercise both catch paths.
class ThrowingElementProperty: public App::PropertyLinkSub
{
public:
    explicit ThrowingElementProperty(bool base)
        : base(base)
    {}

    void updateElementReference(App::DocumentObject* feature, bool reverse, bool notify) override
    {
        (void)feature;
        (void)reverse;
        (void)notify;
        if (base) {
            throw Base::RuntimeError("base element update failure");
        }
        throw std::runtime_error("std element update failure");
    }

private:
    bool base;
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

TEST_F(PropertyLinksReferenceRegistryTest, ForeignElementTargetIsNotReadOutsideNewDocuments)
{
    auto& constructionObserved = PropertyLinksReferenceRegistry::PoisonedGeoFeature::constructionObserved();
    constructionObserved.store(false, std::memory_order_release);
    auto& destructionObserved = PropertyLinksReferenceRegistry::PoisonedGeoFeature::destructionObserved();
    destructionObserved.store(false, std::memory_order_release);
    auto& storageReleased = PropertyLinksReferenceRegistry::PoisonedGeoFeature::storageReleased();
    storageReleased.store(false, std::memory_order_release);

    ForeignDocument foreign("property_links_foreign_target");
    ASSERT_NE(foreign.document, nullptr);
    auto* target = new PropertyLinksReferenceRegistry::PoisonedGeoFeature();
    foreign.document->addObject(target, "PoisonedTarget");
    auto* foreignOwner = foreign.document->addObject<App::FeatureTest>("ForeignOwner");
    ASSERT_TRUE(constructionObserved.load(std::memory_order_acquire));
    ASSERT_NE(foreignOwner, nullptr);

    std::atomic<bool> updateCalled {false};
    auto* property = new ElementUpdateRecordingProperty(updateCalled);
    property->setContainer(foreignOwner);
    std::string sub = "Face1";
    App::PropertyLinkBase::ShadowSub shadow;
    shadow.newName = "Face1";
    property->_registerElementReference(target, sub, shadow);
    ASSERT_EQ(App::PropertyLinkBase::getElementReferences(target).size(), 1U);

    // Destroy the foreign target and unmap its storage. The registry still
    // holds the key, but the update below must decide relevance from the
    // stored document identity without reading the dead object.
    foreign.document->removeObject("PoisonedTarget");
    foreign.document->clearUndos();
    EXPECT_EQ(foreign.document->getObject("PoisonedTarget"), nullptr);
    if (!destructionObserved.load(std::memory_order_acquire)) {
        delete target;
    }
    ASSERT_TRUE(destructionObserved.load(std::memory_order_acquire));
    ASSERT_TRUE(storageReleased.load(std::memory_order_acquire));

    // Neither the target document nor the owner document is in either update
    // set, so the registry must skip the entry from the opaque identities.
    const std::vector<App::DocumentT> noNewDocuments;
    App::PropertyLinkBase::updateAllElementReferences(noNewDocuments);
    EXPECT_FALSE(updateCalled.load(std::memory_order_acquire));

    const std::vector<App::DocumentT> unrelatedNewDocuments {App::DocumentT(_doc)};
    App::PropertyLinkBase::updateAllElementReferences(unrelatedNewDocuments);
    EXPECT_FALSE(updateCalled.load(std::memory_order_acquire));

    property->unregisterElementReference();
    delete property;
}

TEST_F(PropertyLinksReferenceRegistryTest, LabelUpdateSkipsForeignNonExternalSameLabel)
{
    ForeignDocument foreign("property_links_foreign_label");
    ASSERT_NE(foreign.document, nullptr);
    auto* foreignObject = foreign.document->addObject<App::FeatureTest>("ForeignChild");
    ASSERT_NE(foreignObject, nullptr);
    foreignObject->Label.setValue("Child");  // same label text as _child

    std::atomic<bool> touched {false};
    auto* property = new TouchRecordingProperty(touched);
    property->setContainer(foreignObject);
    property->registerLabelReferences({"Child"});

    const auto updates = App::PropertyLinkBase::updateLabelReferences(_child, "Renamed");
    (void)updates;
    EXPECT_FALSE(touched.load(std::memory_order_acquire));

    property->unregisterLabelReferences();
    delete property;
}

TEST_F(PropertyLinksReferenceRegistryTest, DestructionBlocksBeforeDerivedMembersAreTornDown)
{
    auto blockerState = std::make_shared<BlockingLabelState>();
    auto* blocker = new BlockingLabelProperty(blockerState);
    blocker->setContainer(_ownerC);
    blocker->registerLabelReferences({_ownerC->Label.getStrValue()});

    auto victimState = std::make_shared<DelayedVictimState>();
    auto* victim = new DelayedVictimProperty(victimState);
    victim->setContainer(_ownerB);
    victim->registerLabelReferences({_ownerB->Label.getStrValue()});

    auto entered = blockerState->entered.get_future();
    auto destructionStarted = victimState->destructionStarted.get_future();
    auto deletionFinished = victimState->deletionFinished.get_future();

    std::thread updater([&] { App::PropertyLinkBase::updateLabelReferences(_ownerC, "Renamed"); });
    entered.wait();

    std::thread destroyer([&] {
        delete victim;
        victimState->deletionFinished.set_value();
    });

    destructionStarted.wait();
    // The victim is registered in another bucket. Its destructor must block in
    // unregistering before it may tear down its own members.
    EXPECT_FALSE(victimState->membersTornDown.load(std::memory_order_acquire));
    EXPECT_EQ(deletionFinished.wait_for(std::chrono::seconds(2)), std::future_status::timeout);

    blockerState->release.set_value();
    updater.join();
    EXPECT_EQ(deletionFinished.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    destroyer.join();
    EXPECT_TRUE(victimState->membersTornDown.load(std::memory_order_acquire));

    delete blocker;
}

TEST_F(PropertyLinksReferenceRegistryTest, ReentrantLabelUnregistrationDoesNotInvalidateUpdate)
{
    auto state = std::make_shared<SharedLabelState>();
    std::unique_ptr<SharedLabelProperty> first(
        new SharedLabelProperty(state, LabelRole::Reentrant));
    std::unique_ptr<SharedLabelProperty> second(
        new SharedLabelProperty(state, LabelRole::Victim));
    orderByAddress(first, second);
    first->setRole(LabelRole::Reentrant);
    second->setRole(LabelRole::Victim);
    auto* reentrant = first.get();
    auto* victim = second.get();
    ASSERT_TRUE(std::less<App::PropertyLinkBase*>()(reentrant, victim));

    reentrant->setContainer(_ownerC);
    reentrant->setVictim(victim);
    reentrant->registerLabelReferences({_ownerC->Label.getStrValue()});
    victim->setContainer(_ownerB);
    victim->registerLabelReferences({_ownerC->Label.getStrValue()});
    second.release();  // ownership moves to the callback, which deletes it

    const auto updates = App::PropertyLinkBase::updateLabelReferences(_ownerC, "Renamed");
    EXPECT_TRUE(state->reentrantReturned.load(std::memory_order_acquire));
    EXPECT_FALSE(state->victimCalled.load(std::memory_order_acquire));
    EXPECT_TRUE(updates.empty());

    first.reset();
}

TEST_F(PropertyLinksReferenceRegistryTest, SetAllowExternalUpdatesStoredRegistration)
{
    App::PropertyLinkSub empty;
    empty.setAllowExternal(true);  // no registrations yet: early return

    std::atomic<bool> touched {false};
    auto* property = new TouchRecordingProperty(touched);
    property->registerLabelReferences({"Child"});
    property->setAllowExternal(true);
    App::PropertyLinkBase::updateLabelReferences(_child, "Renamed");
    EXPECT_FALSE(touched.load(std::memory_order_acquire));

    property->setAllowExternal(false);
    App::PropertyLinkBase::updateLabelReferences(_child, "Renamed");
    EXPECT_FALSE(touched.load(std::memory_order_acquire));

    property->unregisterLabelReferences();
    delete property;
}

TEST_F(PropertyLinksReferenceRegistryTest, ElementUpdateRechecksUnregisteredSibling)
{
    std::atomic<bool> called {false};
    std::unique_ptr<SharedElementProperty> first(
        new SharedElementProperty(ElementRole::Assailant, &called));
    std::unique_ptr<SharedElementProperty> second(
        new SharedElementProperty(ElementRole::Victim, &called));
    orderByAddress(first, second);
    first->setRole(ElementRole::Assailant);
    second->setRole(ElementRole::Victim);
    auto* assailant = first.get();
    auto* victim = second.get();
    ASSERT_TRUE(std::less<App::PropertyLinkBase*>()(assailant, victim));

    assailant->setContainer(_ownerA);
    victim->setContainer(_ownerB);
    assailant->setVictims({victim});
    registerElement(*assailant);
    registerElement(*victim);

    App::PropertyLinkBase::updateElementReferences(_child);

    EXPECT_FALSE(called.load(std::memory_order_acquire));
    first.reset();
    second.reset();
}

TEST_F(PropertyLinksReferenceRegistryTest, AllElementUpdateRechecksErasedBucket)
{
    std::unique_ptr<SharedElementProperty> first(
        new SharedElementProperty(ElementRole::Assailant, nullptr));
    std::unique_ptr<SharedElementProperty> second(
        new SharedElementProperty(ElementRole::Victim, nullptr));
    orderByAddress(first, second);
    first->setRole(ElementRole::Assailant);
    second->setRole(ElementRole::Victim);
    auto* assailant = first.get();
    auto* tail = second.get();
    ASSERT_TRUE(std::less<App::PropertyLinkBase*>()(assailant, tail));

    assailant->setContainer(_ownerA);
    tail->setContainer(_ownerB);
    assailant->setVictims({tail, &_ownerA->LinkSub, &_ownerB->LinkSub});
    assailant->setUnregisterSelf(true);
    registerElement(*assailant);
    registerElement(*tail);

    const std::vector<App::DocumentT> documents {App::DocumentT(_doc)};
    App::PropertyLinkBase::updateAllElementReferences(documents);

    first.reset();
    second.reset();
}

TEST_F(PropertyLinksReferenceRegistryTest, ElementUpdateCatchesCallbackExceptions)
{
    ThrowingElementProperty baseFailure(true);
    ThrowingElementProperty stdFailure(false);
    baseFailure.setContainer(_ownerA);
    stdFailure.setContainer(_ownerB);
    registerElement(baseFailure);
    registerElement(stdFailure);

    App::PropertyLinkBase::updateElementReferences(_child);

    baseFailure.unregisterElementReference();
    stdFailure.unregisterElementReference();
}

TEST_F(PropertyLinksReferenceRegistryTest, AllElementUpdateProcessesOwnerInNewDocument)
{
    ForeignDocument foreign("property_links_live_target");
    ASSERT_NE(foreign.document, nullptr);
    auto* target = new PropertyLinksReferenceRegistry::PoisonedGeoFeature();
    foreign.document->addObject(target, "LiveTarget");

    std::atomic<bool> called {false};
    auto* property = new ElementUpdateRecordingProperty(called);
    property->setContainer(_ownerA);
    std::string sub = "Face1";
    App::PropertyLinkBase::ShadowSub shadow;
    shadow.newName = "Face1";
    property->_registerElementReference(target, sub, shadow);

    const std::vector<App::DocumentT> documents {App::DocumentT(_doc)};
    App::PropertyLinkBase::updateAllElementReferences(documents);
    EXPECT_TRUE(called.load(std::memory_order_acquire));

    property->unregisterElementReference();
    delete property;
}

TEST_F(PropertyLinksReferenceRegistryTest, AllElementUpdateSkipsContainerlessRegistration)
{
    App::PropertyLinkSub detached;
    std::string sub = "Face1";
    App::PropertyLinkBase::ShadowSub shadow;
    shadow.newName = "Face1";
    detached._registerElementReference(_child, sub, shadow);

    const std::vector<App::DocumentT> documents {App::DocumentT(_doc)};
    App::PropertyLinkBase::updateAllElementReferences(documents);

    detached.unregisterElementReference();
}

}  // namespace

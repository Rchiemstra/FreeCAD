// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <future>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#include <Base/ConsoleObserver.h>
#include <Base/Exception.h>
#include <Base/Interpreter.h>
#include <Base/Reader.h>
#include <Base/Tools.h>
#include "App/DocumentObserverPython.h"

#include "App/Application.h"
#include "App/Document.h"
#include "App/DocumentExecutionLane.h"
#include "App/DocumentCollaborationService.h"
#include "App/DocumentObject.h"
#include "App/DocumentObjectGroup.h"
#include "App/DocumentObserver.h"
#include "App/ElementNamingUtils.h"
#include "App/FeatureTest.h"
#include "App/GeoFeature.h"
#include "App/MergeDocuments.h"
#include "App/PropertyContainer.h"
#include "App/PropertyLinks.h"
#include "App/PropertyStandard.h"
#include "App/private/RecomputeBacklinkTarget.h"
#include "src/App/InitApplication.h"
#include "App/private/PropertyLinkSetterScope.h"

namespace App::PropertyLinksReferenceRegistry
{

class GeoFeature: public App::GeoFeature
{
    PROPERTY_HEADER_WITH_OVERRIDE(App::PropertyLinksReferenceRegistry::GeoFeature);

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

}  // namespace App::PropertyLinksReferenceRegistry

PROPERTY_SOURCE(App::PropertyLinksReferenceRegistry::GeoFeature, App::GeoFeature)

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

namespace Base
{
// Gives the App tests the same narrow before-restore hook as the Base tests.
class PyGILStateReleaseTestAccess
{
public:
    static void setBeforeRestoreHook(void (*hook)())
    {
        PyGILStateRelease::setBeforeRestoreHook(hook);
    }
};
}  // namespace Base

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

class XLinkContainerProbe final: public App::PropertyXLinkContainer
{
public:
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

    void addExternalLink(App::DocumentObject* target)
    {
        updateDeps(std::map<App::DocumentObject*, bool> {{target, false}});
    }
};

class CleanerCallbackContainer final: public App::PropertyContainer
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

struct BlockingLabelState
{
    std::promise<void> entered;
    std::promise<void> release;
};

class ReRegisteringLabelProperty: public App::PropertyLinkSub
{
public:
    explicit ReRegisteringLabelProperty(std::shared_ptr<BlockingLabelState> state)
        : state(std::move(state))
    {}
    ~ReRegisteringLabelProperty() override
    {
        unregisterLabelReferences();
        unregisterElementReference();
    }
    App::Property* CopyOnLabelChange(App::DocumentObject* object, const std::string&, const char*) const override
    {
        auto* self = const_cast<ReRegisteringLabelProperty*>(this);
        self->unregisterLabelReferences();
        self->registerLabelReferences({object->Label.getStrValue()});
        auto held = state;
        held->entered.set_value();
        held->release.get_future().wait();
        return nullptr;
    }
private:
    std::shared_ptr<BlockingLabelState> state;
};

/// Coordinates the wait-completion/GIL-restore interleaving regression.
///
/// A label callback is kept active on one thread, a waiter unregisters the
/// label registration (the element registration stays live), and at the
/// waiter's PyGILStateRelease before-restore point a contender starts an
/// element callback on the same property. If the waiter still owns the
/// callback gate mutex at that point, the contender cannot enter.
struct CallbackGateGilRestoreState
{
    std::promise<void> labelEnteredPromise;
    std::promise<void> labelReleasePromise;
    std::promise<void> startContenderPromise;
    std::promise<void> contenderEnteredPromise;
    std::promise<void> contenderFinishedPromise;
    std::promise<void> waiterFinishedPromise;
    std::promise<void> labelUpdaterFinishedPromise;
    std::promise<void> waiterAcquiredGilPromise;

    std::future<void> labelEntered = labelEnteredPromise.get_future();
    std::future<void> labelRelease = labelReleasePromise.get_future();
    std::shared_future<void> startContender = startContenderPromise.get_future().share();
    std::future<void> contenderEntered = contenderEnteredPromise.get_future();
    std::future<void> contenderFinished = contenderFinishedPromise.get_future();
    std::future<void> waiterFinished = waiterFinishedPromise.get_future();
    std::future<void> labelUpdaterFinished = labelUpdaterFinishedPromise.get_future();
    std::future<void> waiterAcquiredGil = waiterAcquiredGilPromise.get_future();

    std::atomic<bool> labelEnteredSet {false};
    std::atomic<bool> startSignalled {false};
    std::atomic<bool> contenderEnteredSet {false};
    std::atomic<bool> atRestorePoint {false};
    std::atomic<bool> contenderEnteredBeforeRestore {false};
    std::atomic<bool> contenderSawGil {false};
    std::atomic<bool> hookTimedOut {false};
    std::atomic<bool> labelWaitTimedOut {false};
    std::atomic<bool> contenderWaitTimedOut {false};

    void signalLabelEntered()
    {
        if (!labelEnteredSet.exchange(true, std::memory_order_acq_rel)) {
            labelEnteredPromise.set_value();
        }
    }

    void signalContenderEntered()
    {
        if (!contenderEnteredSet.exchange(true, std::memory_order_acq_rel)) {
            contenderEnteredPromise.set_value();
        }
    }
};

std::atomic<CallbackGateGilRestoreState*> callbackGateGilRestoreState {nullptr};

/// Runs inside the waiter's PyGILStateRelease destructor, immediately before
/// PyEval_RestoreThread. Starts the remaining-registration callback and waits
/// with a deadline for it to take the callback gate mutex.
void onBeforeCallbackGateGilRestore()
{
    auto* state = callbackGateGilRestoreState.load(std::memory_order_acquire);
    if (!state) {
        return;
    }
    state->atRestorePoint.store(true, std::memory_order_release);
    if (!state->startSignalled.exchange(true, std::memory_order_acq_rel)) {
        state->startContenderPromise.set_value();
    }
    if (state->contenderEntered.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
        state->hookTimedOut.store(true, std::memory_order_release);
        return;
    }
    state->contenderEnteredBeforeRestore.store(true, std::memory_order_release);
}

/// Label callback blocks until released; element callback takes the GIL.
class CallbackGateGilRestoreProperty: public App::PropertyLinkSub
{
public:
    explicit CallbackGateGilRestoreProperty(CallbackGateGilRestoreState& state)
        : _state(state)
    {}

    App::Property* CopyOnLabelChange(
        App::DocumentObject* obj,
        const std::string& ref,
        const char* newLabel
    ) const override
    {
        (void)obj;
        (void)ref;
        (void)newLabel;
        _state.signalLabelEntered();
        if (_state.labelRelease.wait_for(std::chrono::seconds(10)) != std::future_status::ready) {
            _state.labelWaitTimedOut.store(true, std::memory_order_release);
        }
        return nullptr;
    }

    void updateElementReference(App::DocumentObject* feature, bool reverse, bool notify) override
    {
        (void)feature;
        (void)reverse;
        (void)notify;
        PyGILState_STATE gil = PyGILState_Ensure();
        _state.contenderSawGil.store(PyGILState_Check(), std::memory_order_release);
        _state.signalContenderEntered();
        PyGILState_Release(gil);
    }

private:
    CallbackGateGilRestoreState& _state;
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
    Blocker,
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

    void setBlockerState(std::shared_ptr<BlockingLabelState> state)
    {
        blockerState = std::move(state);
    }

    App::Property*
    CopyOnLabelChange(App::DocumentObject* obj, const std::string& ref, const char* newLabel)
        const override
    {
        (void)obj;
        (void)ref;
        (void)newLabel;
        auto* shared = state.get();
        if (role == LabelRole::Blocker) {
            auto* blocking = blockerState.get();
            blocking->entered.set_value();
            blocking->release.get_future().wait();
        }
        else if (role == LabelRole::Reentrant) {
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
    std::shared_ptr<BlockingLabelState> blockerState;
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
        App::PropertyLinksReferenceRegistry::GeoFeature::init();
    }

    void SetUp() override
    {
        _docName = App::GetApplication().getUniqueDocumentName("property_links");
        _doc = App::GetApplication().newDocument(_docName.c_str(), "testUser");
        ASSERT_NE(_doc, nullptr);

        _group = _doc->addObject<App::DocumentObjectGroup>("ReferenceGroup");
        ASSERT_NE(_group, nullptr);
        _group->Label.setValue("Parent");

        _child = _doc->addObject<App::PropertyLinksReferenceRegistry::GeoFeature>("Child");
        ASSERT_NE(_child, nullptr);
        ASSERT_EQ(_child->getTypeId(), App::PropertyLinksReferenceRegistry::GeoFeature::getClassTypeId());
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

TEST_F(PropertyLinksReferenceRegistryTest, IsSameComparesDistinctLinks)
{
    auto& first = _ownerA->Link;
    auto& second = _ownerB->Link;
    first.setValue(_group);
    second.setValue(_group);

    EXPECT_TRUE(first.isSame(first));
    EXPECT_TRUE(first.isSame(second));
    EXPECT_TRUE(second.isSame(first));

    second.setValue(_child);
    EXPECT_FALSE(first.isSame(second));

    second.setValue(_group);
    second.setScope(App::LinkScope::Global);
    EXPECT_FALSE(first.isSame(second));
}

TEST_F(PropertyLinksReferenceRegistryTest, IsSameRejectsNonLinkProperty)
{
    _ownerA->Link.setValue(_group);
    EXPECT_FALSE(_ownerA->Link.isSame(_ownerA->Integer));
}

TEST_F(PropertyLinksReferenceRegistryTest, ValidatesAttachmentMetadata)
{
    using App::Internal::RecomputeBacklinkTarget;
    using App::Internal::RecomputeObjectAttachment;
    using App::Internal::isReadableXLinkAttachmentLocked;
    using App::Internal::resolveRecomputeAttachmentLocked;

    auto token = std::make_shared<RecomputeBacklinkTarget>();
    token->ownerDocument = _doc;
    token->object = _ownerA;
    token->attached = true;
    token->attachmentId = 42;

    RecomputeObjectAttachment attachment {token, {}, _doc, token->attachmentId};
    std::lock_guard lock(App::Internal::recomputeBacklinkMutex());
    EXPECT_EQ(resolveRecomputeAttachmentLocked(attachment, *_doc, _ownerA), token);
    EXPECT_FALSE(resolveRecomputeAttachmentLocked(attachment, *_doc, _ownerB));
    EXPECT_TRUE(isReadableXLinkAttachmentLocked(token.get()));
    EXPECT_FALSE(isReadableXLinkAttachmentLocked(nullptr));

    auto missing = attachment;
    missing.target.reset();
    EXPECT_FALSE(resolveRecomputeAttachmentLocked(missing, *_doc, _ownerA));

    auto previous = attachment;
    --previous.incarnation;
    EXPECT_FALSE(resolveRecomputeAttachmentLocked(previous, *_doc, _ownerA));

    token->ownerDocument = nullptr;
    EXPECT_FALSE(resolveRecomputeAttachmentLocked(attachment, *_doc, _ownerA));
    token->ownerDocument = _doc;

    token->attached = false;
    EXPECT_FALSE(resolveRecomputeAttachmentLocked(attachment, *_doc, _ownerA));

    token->attached = true;
    token->xlinkRetiring = true;
    EXPECT_EQ(resolveRecomputeAttachmentLocked(attachment, *_doc, _ownerA), token);
    EXPECT_FALSE(isReadableXLinkAttachmentLocked(token.get()));
}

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
    ASSERT_EQ(_ownerA->LinkSub.getSubValues(), (std::vector<std::string> {"$Child.;Face1"}));
    ASSERT_EQ(_ownerB->LinkSub.getSubValues(), (std::vector<std::string> {"$Child.;Face1"}));
    auto updates = App::PropertyLinkBase::updateLabelReferences(_child, "Renamed");
    ASSERT_EQ(updates.size(), 2U);
    for (const auto& entry : updates) {
        ASSERT_NE(entry.first, nullptr);
        auto* copy = dynamic_cast<App::PropertyLinkSub*>(entry.second.get());
        ASSERT_NE(copy, nullptr);
        ASSERT_EQ(copy->getSubValues().size(), 1U);
        EXPECT_EQ(copy->getSubValues().front(), "$Renamed.;Face1");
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

TEST_F(PropertyLinksReferenceRegistryTest, UpdateAllWithOwnerNewSkipsClosedForeignTarget)
{
    ForeignDocument foreign("link_closed_target");
    ASSERT_NE(foreign.document, nullptr);
    auto* target = new PropertyLinksReferenceRegistry::PoisonedGeoFeature();
    foreign.document->addObject(target, "ClosedTarget");

    std::atomic<bool> called {false};
    ElementUpdateRecordingProperty property(called);
    property.setContainer(_ownerA);
    std::string sub = "Face1";
    App::PropertyLinkBase::ShadowSub shadow;
    shadow.newName = "Face1";
    property._registerElementReference(target, sub, shadow);

    App::GetApplication().closeDocument(foreign.name.c_str());
    foreign.document = nullptr;

    // The owner is in the new-document set, but the target document is closed.
    // The expired target gate must skip the entry without dereferencing it.
    const std::vector<App::DocumentT> documents {App::DocumentT(_doc)};
    App::PropertyLinkBase::updateAllElementReferences(documents);

    EXPECT_FALSE(called.load(std::memory_order_acquire));
    property.unregisterElementReference();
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

TEST_F(PropertyLinksReferenceRegistryTest, UpdatesSkipExpiredOwnerGateWithoutDereferencing)
{
    ForeignDocument foreign("link_expired_owner");
    ASSERT_NE(foreign.document, nullptr);
    auto* foreignOwner = foreign.document->addObject<App::FeatureTest>("ForeignOwner");
    ASSERT_NE(foreignOwner, nullptr);

    std::atomic<bool> labelTouched {false};
    TouchRecordingProperty labelProperty(labelTouched);
    labelProperty.setAllowExternal(true);
    labelProperty.setContainer(foreignOwner);
    labelProperty.registerLabelReferences({_child->Label.getStrValue()});

    std::atomic<bool> elementCalled {false};
    ElementUpdateRecordingProperty elementProperty(elementCalled);
    elementProperty.setContainer(foreignOwner);
    std::string sub = "Face1";
    App::PropertyLinkBase::ShadowSub shadow;
    shadow.newName = "Face1";
    elementProperty._registerElementReference(_child, sub, shadow);

    App::GetApplication().closeDocument(foreign.name.c_str());
    foreign.document = nullptr;

    // The owner document is gone, so its lifetime gate is expired. All three
    // update paths must skip the registrations without touching the stored
    // (now dangling) owner pointer.
    (void)App::PropertyLinkBase::updateLabelReferences(_child, "Renamed");
    EXPECT_FALSE(labelTouched.load(std::memory_order_acquire));

    App::PropertyLinkBase::updateElementReferences(_child);
    EXPECT_FALSE(elementCalled.load(std::memory_order_acquire));

    const std::vector<App::DocumentT> documents {App::DocumentT(_doc)};
    App::PropertyLinkBase::updateAllElementReferences(documents);
    EXPECT_FALSE(elementCalled.load(std::memory_order_acquire));

    labelProperty.unregisterLabelReferences();
    elementProperty.unregisterElementReference();
}

TEST_F(PropertyLinksReferenceRegistryTest, ActivePropertyDestructionWaitsForItsCallback)
{
    auto state = std::make_shared<SharedLabelState>();
    auto blockerState = std::make_shared<BlockingLabelState>();
    std::unique_ptr<SharedLabelProperty> property(
        new SharedLabelProperty(state, LabelRole::Blocker));
    property->setRole(LabelRole::Blocker);
    property->setBlockerState(blockerState);
    auto* target = property.release();
    target->setContainer(_ownerC);
    target->registerLabelReferences({_ownerC->Label.getStrValue()});

    auto entered = blockerState->entered.get_future();
    std::promise<void> deletionFinished;
    auto deletion = deletionFinished.get_future();

    std::thread updater([&] { App::PropertyLinkBase::updateLabelReferences(_ownerC, "Renamed"); });
    entered.wait();

    std::thread destroyer([&] {
        PyGILState_STATE gilState = PyGILState_Ensure();
        delete target;
        PyGILState_Release(gilState);
        deletionFinished.set_value();
    });

    // The destructor must wait for the active callback, and it must release
    // the GIL while waiting so the callback can complete.
    EXPECT_EQ(deletion.wait_for(std::chrono::seconds(2)), std::future_status::timeout);

    blockerState->release.set_value();
    updater.join();
    EXPECT_EQ(deletion.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    destroyer.join();
}

TEST_F(PropertyLinksReferenceRegistryTest, ReRegistrationKeepsActiveCallbackGate)
{
    auto state = std::make_shared<BlockingLabelState>();
    auto* property = new ReRegisteringLabelProperty(state);
    property->setContainer(_ownerC);
    property->registerLabelReferences({_ownerC->Label.getStrValue()});
    auto entered = state->entered.get_future();
    std::promise<void> destructionStarted;
    auto started = destructionStarted.get_future();
    std::promise<void> deleted;
    auto deletion = deleted.get_future();
    std::thread updater([&] { App::PropertyLinkBase::updateLabelReferences(_ownerC, "Renamed"); });
    entered.wait();
    std::thread destroyer([&] {
        destructionStarted.set_value();
        delete property;
        deleted.set_value();
    });
    started.wait();
    EXPECT_EQ(deletion.wait_for(std::chrono::seconds(2)), std::future_status::timeout);
    state->release.set_value();
    updater.join();
    EXPECT_EQ(deletion.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    destroyer.join();
}

TEST_F(PropertyLinksReferenceRegistryTest, WaitCompletionReleasesCallbackGateBeforeGilRestore)
{
    // The GTest thread may start out holding the GIL. Release it so the
    // GIL-acquisition barrier below observes the waiter's own release inside
    // waitForOtherCallbacks, not this thread's ownership.
    struct MainGilRelease
    {
        PyThreadState* saved {nullptr};
        MainGilRelease()
        {
            if (PyGILState_Check()) {
                saved = PyEval_SaveThread();
            }
        }
        ~MainGilRelease()
        {
            if (saved) {
                PyEval_RestoreThread(saved);
            }
        }
        MainGilRelease(const MainGilRelease&) = delete;
        MainGilRelease& operator=(const MainGilRelease&) = delete;
    } mainGilRelease;

    CallbackGateGilRestoreState state;
    std::unique_ptr<CallbackGateGilRestoreProperty> property(
        new CallbackGateGilRestoreProperty(state));
    property->setContainer(_ownerC);
    property->registerLabelReferences({_ownerC->Label.getStrValue()});
    registerElement(*property);

    struct HookScope
    {
        HookScope()
        {
            Base::PyGILStateReleaseTestAccess::setBeforeRestoreHook(
                &onBeforeCallbackGateGilRestore);
        }
        ~HookScope()
        {
            Base::PyGILStateReleaseTestAccess::setBeforeRestoreHook(nullptr);
            callbackGateGilRestoreState.store(nullptr, std::memory_order_release);
        }
    } hookScope;
    callbackGateGilRestoreState.store(&state, std::memory_order_release);

    std::thread labelUpdater([&] {
        App::PropertyLinkBase::updateLabelReferences(_ownerC, "Renamed");
        state.labelUpdaterFinishedPromise.set_value();
    });
    std::thread waiter;
    std::thread contender;

    struct ThreadScope
    {
        std::thread& labelUpdater;
        std::thread& waiter;
        std::thread& contender;
        CallbackGateGilRestoreState& state;
        ~ThreadScope()
        {
            try {
                state.labelReleasePromise.set_value();
            }
            catch (const std::future_error&) {
            }
            try {
                state.startContenderPromise.set_value();
            }
            catch (const std::future_error&) {
            }
            auto joinWhenReady = [](std::thread& thread, std::future<void>& finished) {
                if (!thread.joinable()) {
                    return;
                }
                if (finished.wait_for(std::chrono::seconds(10)) == std::future_status::ready) {
                    thread.join();
                }
                else {
                    thread.detach();
                }
            };
            joinWhenReady(labelUpdater, state.labelUpdaterFinished);
            joinWhenReady(waiter, state.waiterFinished);
            joinWhenReady(contender, state.contenderFinished);
        }
    } threadScope {labelUpdater, waiter, contender, state};

    ASSERT_EQ(
        state.labelEntered.wait_for(std::chrono::seconds(10)),
        std::future_status::ready
    ) << "the label callback never became active";

    // The waiter unregisters the label registration while the label callback
    // is active. The element registration keeps the callback gate alive, so
    // the waiter releases the GIL and waits for the label callback to finish.
    {
        // Hold the GIL until the waiter thread is blocked on it, then hand it
        // over. This makes the acquisition below a real handshake instead of
        // a race with thread startup.
        PyGILState_STATE mainGil = PyGILState_Ensure();
        waiter = std::thread([&] {
            PyGILState_STATE gil = PyGILState_Ensure();
            state.waiterAcquiredGilPromise.set_value();
            property->unregisterLabelReferences();
            PyGILState_Release(gil);
            state.waiterFinishedPromise.set_value();
        });
        PyGILState_Release(mainGil);
    }

    EXPECT_EQ(
        state.waiterAcquiredGil.wait_for(std::chrono::seconds(10)),
        std::future_status::ready
    ) << "the waiter never acquired the GIL";

    // Acquiring the GIL now proves the waiter released it inside
    // waitForOtherCallbacks after observing the active label callback.
    {
        PyGILState_STATE gil = PyGILState_Ensure();
        PyGILState_Release(gil);
    }

    // The remaining element registration can start a callback at the waiter's
    // before-restore point. In the fixed code it takes the callback gate
    // before the waiter restores the GIL; in the buggy code the waiter still
    // owns the gate mutex and the contender cannot enter.
    contender = std::thread([&] {
        if (state.startContender.wait_for(std::chrono::seconds(15)) != std::future_status::ready) {
            state.contenderWaitTimedOut.store(true, std::memory_order_release);
            state.contenderFinishedPromise.set_value();
            return;
        }
        App::PropertyLinkBase::updateElementReferences(_child);
        state.contenderFinishedPromise.set_value();
    });

    state.labelReleasePromise.set_value();

    EXPECT_EQ(
        state.waiterFinished.wait_for(std::chrono::seconds(20)),
        std::future_status::ready
    ) << "the waiter did not finish; a callback gate/GIL lock-order hang";
    EXPECT_EQ(
        state.contenderFinished.wait_for(std::chrono::seconds(10)),
        std::future_status::ready
    ) << "the remaining-registration callback did not finish";
    EXPECT_EQ(
        state.labelUpdaterFinished.wait_for(std::chrono::seconds(10)),
        std::future_status::ready
    ) << "the label callback did not finish";

    EXPECT_TRUE(state.atRestorePoint.load(std::memory_order_acquire))
        << "the GIL restore hook never ran";
    EXPECT_FALSE(state.hookTimedOut.load(std::memory_order_acquire))
        << "the callback gate mutex was still held at the GIL restore point";
    EXPECT_TRUE(state.contenderEnteredBeforeRestore.load(std::memory_order_acquire))
        << "the remaining element callback could not enter before the GIL restore";
    EXPECT_TRUE(state.contenderSawGil.load(std::memory_order_acquire))
        << "the remaining element callback did not own the GIL when it ran";
    EXPECT_FALSE(state.labelWaitTimedOut.load(std::memory_order_acquire));
    EXPECT_FALSE(state.contenderWaitTimedOut.load(std::memory_order_acquire));
}

TEST_F(PropertyLinksReferenceRegistryTest, SiblingDestructionDuringUpdateIsNonBlockingAndSafe)
{
    auto state = std::make_shared<SharedLabelState>();
    auto blockerState = std::make_shared<BlockingLabelState>();
    std::unique_ptr<SharedLabelProperty> first(
        new SharedLabelProperty(state, LabelRole::Blocker));
    std::unique_ptr<SharedLabelProperty> second(
        new SharedLabelProperty(state, LabelRole::Victim));
    orderByAddress(first, second);
    first->setRole(LabelRole::Blocker);
    second->setRole(LabelRole::Victim);
    first->setBlockerState(blockerState);
    auto* blocker = first.get();
    auto* victim = second.release();
    ASSERT_TRUE(std::less<App::PropertyLinkBase*>()(blocker, victim));

    blocker->setContainer(_ownerC);
    victim->setContainer(_ownerB);
    blocker->registerLabelReferences({_ownerC->Label.getStrValue()});
    victim->registerLabelReferences({_ownerC->Label.getStrValue()});

    auto entered = blockerState->entered.get_future();
    std::promise<void> deletionFinished;
    auto deletion = deletionFinished.get_future();

    std::thread updater([&] { App::PropertyLinkBase::updateLabelReferences(_ownerC, "Renamed"); });
    entered.wait();

    std::thread destroyer([&] {
        delete victim;
        deletionFinished.set_value();
    });

    // The update no longer holds the registry lock across the callback, so
    // direct destruction must complete instead of blocking on that lock.
    EXPECT_EQ(deletion.wait_for(std::chrono::seconds(2)), std::future_status::ready);

    blockerState->release.set_value();
    updater.join();
    destroyer.join();

    // The live-bucket re-check must skip the destroyed victim.
    EXPECT_FALSE(state->victimCalled.load(std::memory_order_acquire));
    first.reset();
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

bool waitPythonEvent(PyObject* event, double seconds)
{
    Base::PyGILStateLocker gil;
    PyObject* result = PyObject_CallMethod(event, "wait", "d", seconds);
    if (!result) {
        PyErr_Clear();
        return false;
    }
    const bool ready = PyObject_IsTrue(result) == 1;
    Py_DECREF(result);
    return ready;
}

void setPythonEvent(PyObject* event)
{
    Base::PyGILStateLocker gil;
    PyObject* result = PyObject_CallMethod(event, "set", nullptr);
    Py_XDECREF(result);
}

long pythonIntAttribute(PyObject* object, const char* name)
{
    Base::PyGILStateLocker gil;
    PyObject* value = PyObject_GetAttrString(object, name);
    if (!value) {
        PyErr_Clear();
        return -1;
    }
    const long result = PyLong_AsLong(value);
    Py_DECREF(value);
    return result;
}

class ChangingGeoFeature: public App::GeoFeature
{
public:
    App::ElementNamePair getElementName(const char* name, App::GeoFeature::ElementNameType type) const override
    {
        (void)type;
        if (!name || !name[0]) {
            return {};
        }
        const auto index = _counter.fetch_add(1, std::memory_order_relaxed);
        const std::string suffix = std::to_string(index);
        return {std::string(Data::ELEMENT_MAP_PREFIX) + name + suffix, name + suffix};
    }

private:
    mutable std::atomic<unsigned> _counter {0};
};

class PropertyLinksPythonLockOrderTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
    }

    void SetUp() override
    {
        _docName = App::GetApplication().getUniqueDocumentName("link_lock_order");
        _doc = App::GetApplication().newDocument(_docName.c_str(), "testUser");
        ASSERT_NE(_doc, nullptr);
        _target = new ChangingGeoFeature();
        _doc->addObject(_target, "ChangingTarget");
        _owner = _doc->addObject<App::FeatureTest>("ObservedOwner");
        ASSERT_NE(_owner, nullptr);
        _owner->Label.setValue("ObservedOwner");
        _property = dynamic_cast<App::PropertyLinkSub*>(
            _owner->addDynamicProperty("App::PropertyLinkSub", "ObservedLink")
        );
        ASSERT_NE(_property, nullptr);
        _property->setValue(_target, {"Face1"});
        std::string sub = "Face1";
        App::PropertyLinkBase::ShadowSub shadow;
        shadow.newName = "Face1";
        _property->_registerElementReference(_target, sub, shadow);
    }

    void TearDown() override
    {
        App::GetApplication().closeDocument(_docName.c_str());
    }

    std::string _docName;
    App::Document* _doc {nullptr};
    App::DocumentObject* _target {nullptr};
    App::FeatureTest* _owner {nullptr};
    App::PropertyLinkSub* _property {nullptr};
};

TEST_F(PropertyLinksPythonLockOrderTest, PythonObserverRenameDoesNotDeadlockWithGil)
{
    Py::Object observer;
    Py::Object entered;
    Py::Object release;
    try {
        Base::Interpreter().runString(R"PY(
import threading

class _LinkLockOrderObserver:
    def __init__(self):
        self.entered = threading.Event()
        self.release = threading.Event()
        self.calls = 0

    def slotChangedObject(self, obj, prop):
        if prop != "ObservedLink":
            return
        self.calls += 1
        self.entered.set()
        self.release.wait()
)PY");
        observer = Base::Interpreter().runStringObject("_LinkLockOrderObserver()");
        ASSERT_FALSE(observer.isNone());
        Base::PyGILStateLocker gil;
        entered = observer.getAttr("entered");
        release = observer.getAttr("release");
        App::DocumentObserverPython::addObserver(observer);
    }
    catch (const Base::Exception& error) {
        FAIL() << "observer setup: " << error.what();
    }
    catch (const std::exception& error) {
        FAIL() << "observer setup std: " << error.what();
    }
    catch (...) {
        FAIL() << "observer setup unknown exception";
    }

    std::thread updater([&] { App::PropertyLinkBase::updateElementReferences(_target); });
    if (!waitPythonEvent(entered.ptr(), 10.0)) {
        ADD_FAILURE() << "Python observer never entered the changed-object callback";
        std::abort();
    }

    std::promise<void> mutationFinished;
    std::atomic<bool> mutationFailed {false};
    std::thread mutator([&] {
        PyGILState_STATE state = PyGILState_Ensure();
        try {
            _owner->Label.setValue("Renamed");
            auto* extra = _owner->addDynamicProperty("App::PropertyLinkSub", "ExtraLink");
            if (!extra) {
                mutationFailed.store(true, std::memory_order_release);
            }
            else if (!_owner->removeDynamicProperty("ExtraLink")) {
                mutationFailed.store(true, std::memory_order_release);
            }
        }
        catch (const Base::Exception&) {
            mutationFailed.store(true, std::memory_order_release);
        }
        PyGILState_Release(state);
        mutationFinished.set_value();
    });

    // A watchdog makes a lock-order hang an explicit failure instead of a
    // silent test-run timeout.
    std::mutex watchdogMutex;
    std::condition_variable watchdogCv;
    bool mutatorFinished = false;
    std::thread watchdog([&] {
        std::unique_lock lock(watchdogMutex);
        if (!watchdogCv.wait_for(lock, std::chrono::seconds(10), [&] {
                return mutatorFinished;
            })) {
            std::cerr << "FATAL: linkReferenceMutex/GIL lock-order watchdog timeout\n";
            std::abort();
        }
    });

    const auto mutationStatus = mutationFinished.get_future().wait_for(std::chrono::seconds(10));
    if (mutationStatus != std::future_status::ready) {
        std::cerr << "FATAL: linkReferenceMutex/GIL lock-order watchdog timeout\n";
        std::abort();
    }
    {
        std::lock_guard lock(watchdogMutex);
        mutatorFinished = true;
    }
    watchdogCv.notify_all();
    mutator.join();
    watchdog.join();
    setPythonEvent(release.ptr());
    updater.join();

    EXPECT_FALSE(mutationFailed.load(std::memory_order_acquire));
    EXPECT_GT(pythonIntAttribute(observer.ptr(), "calls"), 0);

    {
        Base::PyGILStateLocker gil;
        App::DocumentObserverPython::removeObserver(observer);
    }
    _owner->removeDynamicProperty("ObservedLink");
    {
        Base::PyGILStateLocker gil;
        observer = Py::Object();
        entered = Py::Object();
        release = Py::Object();
    }
}

}  // namespace

TEST_F(PropertyLinksReferenceRegistryTest, OutListsFilterExternalLinksAcrossReopen)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    ForeignDocument foreign("xlink_outlist_source");
    ASSERT_NE(foreign.document, nullptr);
    _doc->FileName.setValue(directory.filePath(QStringLiteral("owner.FCStd")).toStdString());
    const auto sourcePath = directory.filePath(QStringLiteral("source.FCStd")).toStdString();
    App::DocumentObject* external = foreign.document->addObject<App::FeatureTest>("External");
    ASSERT_NE(external, nullptr);
    ASSERT_TRUE(foreign.document->saveAs(sourcePath.c_str()));
    auto* localLink = dynamic_cast<App::PropertyLink*>(
        _ownerC->addDynamicProperty("App::PropertyLink", "LocalInput"));
    auto* externalLink = dynamic_cast<App::PropertyXLink*>(
        _ownerC->addDynamicProperty("App::PropertyXLink", "ExternalInput"));
    ASSERT_NE(localLink, nullptr);
    ASSERT_NE(externalLink, nullptr);
    localLink->setValue(_ownerB);
    externalLink->setValue(external);

    const auto check = [&](App::DocumentObject* expectedExternal) {
        const std::vector<App::DocumentObject*> expectedLocal {_ownerB};
        auto expectedAll = expectedLocal;
        if (expectedExternal) {
            expectedAll.push_back(expectedExternal);
        }
        const auto all = _ownerC->getOutList(0);
        const auto local = _ownerC->getOutList(App::DocumentObject::OutListNoXLinked);
        EXPECT_TRUE(std::ranges::is_permutation(all, expectedAll));
        EXPECT_EQ(local, expectedLocal);
        const auto allEdges = _ownerC->getOutListProp(0);
        const auto localEdges = _ownerC->getOutListProp(App::DocumentObject::OutListNoXLinked);
        EXPECT_TRUE(std::ranges::is_permutation(allEdges, expectedAll, {}, &App::DepEdge::toObj));
        ASSERT_EQ(localEdges.size(), 1U);
        EXPECT_EQ(localEdges.front().toObj, _ownerB);

        auto* prefix = expectedExternal ? expectedExternal : _ownerA;
        std::vector<App::DocumentObject*> appended {prefix};
        _ownerC->getOutList(App::DocumentObject::OutListNoXLinked, appended);
        EXPECT_EQ(appended, (std::vector<App::DocumentObject*> {prefix, _ownerB}));
        std::vector<App::DepEdge> appendedEdges {{_ownerA, "Existing", prefix, ""}};
        _ownerC->getOutListProp(App::DocumentObject::OutListNoXLinked, appendedEdges);
        ASSERT_EQ(appendedEdges.size(), 2U);
        EXPECT_EQ(appendedEdges.front().toObj, prefix);
        EXPECT_EQ(appendedEdges.back().toObj, _ownerB);
    };
    check(external);
    ASSERT_TRUE(App::GetApplication().closeDocument(foreign.name.c_str()));
    foreign.document = nullptr;
    check(nullptr);
    foreign.document = App::GetApplication().openDocument(sourcePath.c_str());
    ASSERT_NE(foreign.document, nullptr);
    foreign.name = foreign.document->getName();
    external = foreign.document->getObject("External");
    ASSERT_NE(external, nullptr);
    EXPECT_EQ(externalLink->getValue(), external);
    check(external);
}

TEST_F(PropertyLinksReferenceRegistryTest, ExternalLinkCopyPasteReplacementAndDetach)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    auto& app = App::GetApplication();
    ForeignDocument foreign("xlink_source");
    auto* source = foreign.document;
    ASSERT_NE(source, nullptr);

    const auto sourcePath = directory.filePath(QStringLiteral("source.FCStd")).toStdString();
    _doc->FileName.setValue(directory.filePath(QStringLiteral("owner.FCStd")).toStdString());
    auto* first = source->addObject<App::FeatureTest>("First");
    auto* second = source->addObject<App::FeatureTest>("Second");
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    ASSERT_TRUE(source->saveAs(sourcePath.c_str()));
    auto* link = dynamic_cast<App::PropertyXLink*>(
        _ownerA->addDynamicProperty("App::PropertyXLink", "External"));
    auto* pasted = dynamic_cast<App::PropertyXLink*>(
        _ownerB->addDynamicProperty("App::PropertyXLink", "ExternalCopy"));
    auto* compound = dynamic_cast<App::PropertyXLinkSubList*>(
        _ownerB->addDynamicProperty("App::PropertyXLinkSubList", "ExternalList"));
    ASSERT_NE(link, nullptr);
    ASSERT_NE(pasted, nullptr);
    ASSERT_NE(compound, nullptr);
    compound->setValues(std::vector<App::DocumentObject*> {first, second});

    bool retainedDuringNotification = false;
    {
        fastsignals::scoped_connection observer = _ownerA->signalBeforeChange.connect(
            [&](const App::DocumentObject&, const App::Property& property) {
                if (&property == link) {
                    retainedDuringNotification =
                        source->collaborationService().closeAdmissionActive();
                }
            });
        link->setValue(first, std::vector<std::string>{"Face1"});
    }
    EXPECT_TRUE(retainedDuringNotification);
    EXPECT_FALSE(source->collaborationService().closeAdmissionActive());
    EXPECT_EQ(link->getValue(), first);
    std::vector<App::DocumentObject*> links;
    link->getLinks(links);
    ASSERT_EQ(links.size(), 1U);
    EXPECT_EQ(links.front(), first);

    std::unique_ptr<App::Property> copy(link->Copy());
    pasted->Paste(*copy);
    EXPECT_EQ(pasted->getValue(), first);
    EXPECT_STREQ(pasted->getSubName(), "Face1");
    links.clear();
    pasted->getLinks(links);
    ASSERT_EQ(links.size(), 1U);
    EXPECT_EQ(links.front(), first);

    link->setValue(second);
    EXPECT_EQ(link->getValue(), second);
    links.clear();
    link->getLinks(links);
    ASSERT_EQ(links.size(), 1U);
    EXPECT_EQ(links.front(), second);
    EXPECT_EQ(pasted->getValue(), first);

    link->setValue(nullptr);
    links.clear();
    link->getLinks(links);
    EXPECT_TRUE(links.empty());
    EXPECT_EQ(pasted->getValue(), first);

    ASSERT_TRUE(app.closeDocument(foreign.name.c_str()));
    foreign.document = nullptr;
    links.clear();
    pasted->getLinks(links);
    EXPECT_TRUE(links.empty());
    EXPECT_EQ(pasted->getValue(), nullptr);
    compound->getLinks(links);
    EXPECT_TRUE(links.empty());

    foreign.document = app.openDocument(sourcePath.c_str());
    ASSERT_NE(foreign.document, nullptr);
    foreign.name = foreign.document->getName();
    auto* reopenedFirst = foreign.document->getObject("First");
    auto* reopenedSecond = foreign.document->getObject("Second");
    ASSERT_NE(reopenedFirst, nullptr);
    ASSERT_NE(reopenedSecond, nullptr);
    EXPECT_EQ(pasted->getValue(), reopenedFirst);
    EXPECT_STREQ(pasted->getSubName(), "Face1");
    compound->getLinks(links);
    EXPECT_EQ(links, (std::vector<App::DocumentObject*> {reopenedFirst, reopenedSecond}));
}

TEST_F(PropertyLinksReferenceRegistryTest, MissingExternalObjectKeepsBindingForReplacement)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    ForeignDocument foreign("xlink_missing_target");
    ASSERT_NE(foreign.document, nullptr);
    auto* target = foreign.document->addObject<App::FeatureTest>("Target");
    ASSERT_NE(target, nullptr);
    const auto sourcePath = directory.filePath(QStringLiteral("source.FCStd")).toStdString();
    ASSERT_TRUE(foreign.document->saveAs(sourcePath.c_str()));
    _doc->FileName.setValue(directory.filePath(QStringLiteral("owner.FCStd")).toStdString());

    auto* link = dynamic_cast<App::PropertyXLink*>(
        _ownerA->addDynamicProperty("App::PropertyXLink", "External"));
    ASSERT_NE(link, nullptr);
    link->setValue(target);
    link->setValue(std::string(sourcePath), std::string("MissingTarget"), {"Face1"});

    EXPECT_EQ(link->getValue(), nullptr);
    EXPECT_EQ(link->getDocument(), foreign.document);
    EXPECT_STREQ(link->getObjectName(), "MissingTarget");
    EXPECT_STREQ(link->getSubName(), "Face1");
    std::vector<App::DocumentObject*> links;
    link->getLinks(links);
    EXPECT_TRUE(links.empty());

    link->setValue(std::string(sourcePath), std::string("Target"), {"Face1"});
    EXPECT_EQ(link->getValue(), target);
    EXPECT_STREQ(link->getSubName(), "Face1");
    link->getLinks(links);
    EXPECT_EQ(links, std::vector<App::DocumentObject*> {target});
}

TEST_F(PropertyLinksReferenceRegistryTest, ExternalLinksFollowSourceSaveAsAndReopen)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    QFile logFile(directory.filePath(QStringLiteral("links.log")));
    Base::ConsoleObserverFile log(logFile.fileName().toStdString().c_str());
    auto& console = Base::Console();
    auto& linkLogLevel = *console.getLogLevel("PropertyLinks");
    const auto previousLogLevel = linkLogLevel;
    linkLogLevel = FC_LOGLEVEL_LOG;
    console.attachObserver(&log);
    const Base::ScopeGuard restoreLogging([&] {
        console.detachObserver(&log);
        linkLogLevel = previousLogLevel;
    });

    auto& app = App::GetApplication();
    ForeignDocument foreign("xlink_save_as");
    ASSERT_NE(foreign.document, nullptr);
    auto* target = foreign.document->addObject<App::FeatureTest>("Target");
    ASSERT_NE(target, nullptr);
    const auto originalPath = directory.filePath(QStringLiteral("original.FCStd")).toStdString();
    const auto renamedPath = directory.filePath(QStringLiteral("renamed.FCStd")).toStdString();
    _doc->FileName.setValue(directory.filePath(QStringLiteral("owner.FCStd")).toStdString());
    ASSERT_TRUE(foreign.document->saveAs(originalPath.c_str()));

    auto* link = dynamic_cast<App::PropertyXLink*>(
        _ownerA->addDynamicProperty("App::PropertyXLink", "External"));
    auto* copy = dynamic_cast<App::PropertyXLink*>(
        _ownerB->addDynamicProperty("App::PropertyXLink", "ExternalCopy"));
    ASSERT_NE(link, nullptr);
    ASSERT_NE(copy, nullptr);
    link->setValue(target, std::vector<std::string>{"Face1"});
    std::unique_ptr<App::Property> snapshot(link->Copy());
    copy->Paste(*snapshot);

    ASSERT_TRUE(foreign.document->saveAs(renamedPath.c_str()));
    EXPECT_EQ(link->getValue(), target);
    EXPECT_EQ(copy->getValue(), target);
    EXPECT_STREQ(link->getSubName(), "Face1");
    EXPECT_STREQ(copy->getSubName(), "Face1");
    ASSERT_TRUE(app.closeDocument(foreign.name.c_str()));
    foreign.document = nullptr;
    EXPECT_EQ(link->getValue(), nullptr);
    EXPECT_EQ(copy->getValue(), nullptr);

    foreign.document = app.openDocument(renamedPath.c_str());
    ASSERT_NE(foreign.document, nullptr);
    foreign.name = foreign.document->getName();
    auto* reopened = foreign.document->getObject("Target");
    ASSERT_NE(reopened, nullptr);
    EXPECT_EQ(link->getValue(), reopened);
    EXPECT_EQ(copy->getValue(), reopened);
    EXPECT_STREQ(link->getSubName(), "Face1");
    EXPECT_STREQ(copy->getSubName(), "Face1");

    link->setValue(nullptr);
    copy->setValue(nullptr);
    EXPECT_FALSE(reopened->getInListEx(false).contains(_ownerA));
    EXPECT_FALSE(reopened->getInListEx(false).contains(_ownerB));

    link->setValue(std::string(renamedPath), std::string("Target"), {"Face2"});
    EXPECT_EQ(link->getValue(), reopened);
    EXPECT_EQ(link->getDocument(), foreign.document);
    EXPECT_STREQ(link->getSubName(), "Face2");
    EXPECT_TRUE(reopened->getInListEx(false).contains(_ownerA));
    link->setValue(nullptr);
    ASSERT_TRUE(logFile.open(QIODevice::ReadOnly));
    const auto diagnostics = logFile.readAll();
    EXPECT_TRUE(diagnostics.contains(QByteArray::fromStdString("attaching " + foreign.name)));
    EXPECT_TRUE(diagnostics.contains("original.FCStd"));
    EXPECT_TRUE(diagnostics.contains("renamed.FCStd"));
    EXPECT_TRUE(diagnostics.contains("path changed"));
    EXPECT_TRUE(diagnostics.contains("deinit "));
}

TEST_F(PropertyLinksReferenceRegistryTest, ReopeningUnchangedSourceKeepsOwnerClean)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());

    auto& app = App::GetApplication();
    ForeignDocument source("xlink_reopen_source");
    ForeignDocument owner("xlink_reopen_owner");
    ASSERT_NE(source.document, nullptr);
    ASSERT_NE(owner.document, nullptr);

    auto* target = source.document->addObject<App::FeatureTest>("Target");
    ASSERT_NE(target, nullptr);
    source.document->recompute();
    const auto sourcePath = directory.filePath(QStringLiteral("Source.FCStd")).toStdString();
    ASSERT_TRUE(source.document->saveAs(sourcePath.c_str()));

    auto* reader = owner.document->addObject("App::FeaturePython", "Reader");
    ASSERT_NE(reader, nullptr);
    auto* reference = dynamic_cast<App::PropertyXLink*>(
        reader->addDynamicProperty("App::PropertyXLink", "Reference"));
    ASSERT_NE(reference, nullptr);
    const auto ownerPath = directory.filePath(QStringLiteral("Owner.FCStd")).toStdString();
    ASSERT_TRUE(owner.document->saveAs(ownerPath.c_str()));

    reference->setValue(target);
    owner.document->recompute();
    EXPECT_EQ(reference->getValue(), target);
    EXPECT_TRUE(target->getInListEx(false).contains(reader));
    ASSERT_FALSE(reader->isTouched());
    ASSERT_TRUE(owner.document->save());

    ASSERT_TRUE(app.closeDocument(source.name.c_str()));
    source.document = nullptr;
    EXPECT_EQ(reference->getValue(), nullptr);
    owner.document->recompute();
    ASSERT_FALSE(reader->isTouched());

    source.document = app.openDocument(sourcePath.c_str());
    ASSERT_NE(source.document, nullptr);
    source.name = source.document->getName();
    auto* reopened = source.document->getObject("Target");
    ASSERT_NE(reopened, nullptr);
    ASSERT_EQ(reference->getValue(), reopened);
    EXPECT_EQ(reference->getValue()->getDocument(), source.document);
    EXPECT_TRUE(reopened->getInListEx(false).contains(reader));
    EXPECT_FALSE(reader->isTouched());
}

TEST_F(PropertyLinksReferenceRegistryTest, ConflictingExternalPathPreservesTheCurrentLink)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    ForeignDocument contender("Z_ExternalPath");
    ForeignDocument preferred("A_ExternalPath");
    ASSERT_NE(contender.document, nullptr);
    ASSERT_NE(preferred.document, nullptr);
    auto* preferredTarget = preferred.document->addObject<App::FeatureTest>("Target");
    auto* contenderTarget = contender.document->addObject<App::FeatureTest>("Target");
    ASSERT_NE(preferredTarget, nullptr);
    ASSERT_NE(contenderTarget, nullptr);
    const auto sourcePath = directory.filePath(QStringLiteral("source.FCStd")).toStdString();
    preferred.document->FileName.setValue(sourcePath);
    contender.document->FileName.setValue(sourcePath);
    _doc->FileName.setValue(directory.filePath(QStringLiteral("owner.FCStd")).toStdString());

    auto* link = dynamic_cast<App::PropertyXLink*>(
        _ownerA->addDynamicProperty("App::PropertyXLink", "External"));
    ASSERT_NE(link, nullptr);
    link->setValue(std::string(sourcePath), std::string("Target"), {"Face1"});
    ASSERT_EQ(link->getValue(), preferredTarget);

    EXPECT_THROW(link->setValue(contenderTarget, "Face2"), Base::RuntimeError);
    EXPECT_EQ(link->getValue(), preferredTarget);
    EXPECT_EQ(link->getDocument(), preferred.document);
    EXPECT_STREQ(link->getSubName(), "Face1");

    link->setValue(preferredTarget, "Face3");
    EXPECT_EQ(link->getValue(), preferredTarget);
    EXPECT_STREQ(link->getSubName(), "Face3");
}

TEST_F(PropertyLinksReferenceRegistryTest, MultipleUnavailableExternalLinksReattachOnOpen)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    auto& app = App::GetApplication();
    ForeignDocument foreign("xlink_unavailable_source");
    ASSERT_NE(foreign.document, nullptr);
    ASSERT_NE(foreign.document->addObject<App::FeatureTest>("First"), nullptr);
    ASSERT_NE(foreign.document->addObject<App::FeatureTest>("Second"), nullptr);
    const auto sourcePath = directory.filePath(QStringLiteral("source.FCStd")).toStdString();
    ASSERT_TRUE(foreign.document->saveAs(sourcePath.c_str()));
    _doc->FileName.setValue(directory.filePath(QStringLiteral("owner.FCStd")).toStdString());
    ASSERT_TRUE(app.closeDocument(foreign.name.c_str()));
    foreign.document = nullptr;

    auto* first = dynamic_cast<App::PropertyXLink*>(
        _ownerA->addDynamicProperty("App::PropertyXLink", "FirstExternal"));
    auto* second = dynamic_cast<App::PropertyXLink*>(
        _ownerB->addDynamicProperty("App::PropertyXLink", "SecondExternal"));
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    first->setValue(std::string(sourcePath), std::string("First"), {"Face1"});
    second->setValue(std::string(sourcePath), std::string("Second"), {"Face2"});
    EXPECT_EQ(first->getValue(), nullptr);
    EXPECT_EQ(second->getValue(), nullptr);
    EXPECT_STREQ(first->getObjectName(), "First");
    EXPECT_STREQ(second->getObjectName(), "Second");

    foreign.document = app.openDocument(sourcePath.c_str());
    ASSERT_NE(foreign.document, nullptr);
    foreign.name = foreign.document->getName();
    auto* reopenedFirst = foreign.document->getObject("First");
    auto* reopenedSecond = foreign.document->getObject("Second");
    ASSERT_NE(reopenedFirst, nullptr);
    ASSERT_NE(reopenedSecond, nullptr);
    EXPECT_EQ(first->getValue(), reopenedFirst);
    EXPECT_EQ(second->getValue(), reopenedSecond);
    EXPECT_STREQ(first->getSubName(), "Face1");
    EXPECT_STREQ(second->getSubName(), "Face2");
}

TEST_F(PropertyLinksReferenceRegistryTest, LocalXLinkReplacementAndHiddenEnumeration)
{
    auto* first = _doc->addObject<App::FeatureTest>("LocalFirst");
    auto* second = _doc->addObject<App::FeatureTest>("LocalSecond");
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    auto* link = dynamic_cast<App::PropertyXLink*>(
        _ownerA->addDynamicProperty("App::PropertyXLink", "LocalLink"));
    ASSERT_NE(link, nullptr);

    bool retainedDuringNotification = false;
    {
        fastsignals::scoped_connection observer = _ownerA->signalBeforeChange.connect(
            [&](const App::DocumentObject&, const App::Property& property) {
                if (&property == link) {
                    retainedDuringNotification =
                        _doc->collaborationService().closeAdmissionActive();
                }
            });
        link->setValue(first, "Face1");
    }
    EXPECT_TRUE(retainedDuringNotification);
    EXPECT_FALSE(_doc->collaborationService().closeAdmissionActive());
    link->setValue(first, "Face1");
    EXPECT_EQ(link->getValue(), first);
    EXPECT_STREQ(link->getSubName(), "Face1");
    link->setValue(second, "Face2");
    EXPECT_EQ(link->getValue(), second);
    EXPECT_STREQ(link->getSubName(), "Face2");

    App::FeatureTest unattached;
    EXPECT_THROW(link->setValue(&unattached), Base::ValueError);
    EXPECT_EQ(link->getValue(), second);

    ForeignDocument unsaved("xlink_unsaved");
    auto* foreign = unsaved.document->addObject<App::FeatureTest>("Target");
    ASSERT_NE(foreign, nullptr);
    EXPECT_THROW(link->setValue(foreign), Base::RuntimeError);
    EXPECT_EQ(link->getValue(), second);
    EXPECT_STREQ(link->getSubName(), "Face2");

    link->setValue(nullptr);
    EXPECT_EQ(link->getValue(), nullptr);
    link->setValue(first);
    EXPECT_EQ(link->getValue(), first);

    auto* hidden = dynamic_cast<App::PropertyXLink*>(
        _ownerB->addDynamicProperty("App::PropertyXLink", "HiddenLink"));
    ASSERT_NE(hidden, nullptr);
    hidden->setScope(App::LinkScope::Hidden);
    hidden->setValue(second);
    std::vector<App::DocumentObject*> links;
    hidden->getLinks(links);
    EXPECT_TRUE(links.empty());
    hidden->getLinks(links, true);
    EXPECT_EQ(links, std::vector<App::DocumentObject*> {second});
}

TEST_F(PropertyLinksReferenceRegistryTest, ReassigningOneExternalLinkPreservesTheOtherBacklink)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    ForeignDocument source("shared_external_target");
    auto* external = source.document->addObject<App::FeatureTest>("ExternalTarget");
    ASSERT_NE(external, nullptr);
    const auto sourcePath = directory.filePath(QStringLiteral("source.FCStd")).toStdString();
    ASSERT_TRUE(source.document->saveAs(sourcePath.c_str()));
    _doc->FileName.setValue(directory.filePath(QStringLiteral("owner.FCStd")).toStdString());

    auto* first = dynamic_cast<App::PropertyXLink*>(
        _ownerA->addDynamicProperty("App::PropertyXLink", "FirstExternal"));
    auto* second = dynamic_cast<App::PropertyXLink*>(
        _ownerA->addDynamicProperty("App::PropertyXLink", "SecondExternal"));
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    first->setValue(external);
    second->setValue(external);
    EXPECT_EQ(std::ranges::count(external->getInList(), _ownerA), 2);

    first->setValue(_ownerB);
    EXPECT_EQ(first->getValue(), _ownerB);
    EXPECT_EQ(second->getValue(), external);
    EXPECT_TRUE(_ownerB->getInListEx(false).contains(_ownerA));
    EXPECT_EQ(std::ranges::count(external->getInList(), _ownerA), 1);
    EXPECT_EQ(external->getInListProp(),
              (std::vector<App::DepEdge> {{_ownerA, "SecondExternal", external, ""}}));

    second->setValue(std::string(), std::string("MissingTarget"), {});
    EXPECT_EQ(second->getValue(), nullptr);
    EXPECT_STREQ(second->getObjectName(), "MissingTarget");
    EXPECT_TRUE(external->getInList().empty());
    EXPECT_TRUE(external->getInListProp().empty());
}

TEST_F(PropertyLinksReferenceRegistryTest, RetiringExternalTargetKeepsPartialLinkIdentity)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    ForeignDocument source("partial_link_retirement");
    ASSERT_NE(source.document, nullptr);
    auto* removed = source.document->addObject<App::FeatureTest>("RemovedTarget");
    auto* surviving = source.document->addObject<App::FeatureTest>("SurvivingTarget");
    ASSERT_NE(removed, nullptr);
    ASSERT_NE(surviving, nullptr);
    const auto sourcePath = directory.filePath(QStringLiteral("source.FCStd")).toStdString();
    ASSERT_TRUE(source.document->saveAs(sourcePath.c_str()));
    _doc->FileName.setValue(directory.filePath(QStringLiteral("owner.FCStd")).toStdString());

    auto* partial = dynamic_cast<App::PropertyXLink*>(
        _ownerA->addDynamicProperty("App::PropertyXLink", "PartialLink"));
    auto* other = dynamic_cast<App::PropertyXLink*>(
        _ownerA->addDynamicProperty("App::PropertyXLink", "OtherLink"));
    ASSERT_NE(partial, nullptr);
    ASSERT_NE(other, nullptr);
    partial->setAllowPartial(true);
    partial->setValue(removed, "Face1");
    other->setValue(surviving, "Face2");

    bool observedDetach = false;
    fastsignals::scoped_connection observer = _ownerA->signalChanged.connect(
        [&](const App::DocumentObject&, const App::Property& property) {
            if (&property == partial && !partial->getValue()) {
                observedDetach = true;
                const auto* retiring = source.document->getObject("RemovedTarget");
                ASSERT_NE(retiring, nullptr);
                EXPECT_TRUE(retiring->getInList().empty());
                EXPECT_TRUE(retiring->getInListProp().empty());
            }
        });
    source.document->removeObject("RemovedTarget");
    EXPECT_TRUE(observedDetach);

    EXPECT_EQ(partial->getValue(), nullptr);
    EXPECT_STREQ(partial->getObjectName(), "RemovedTarget");
    EXPECT_STREQ(partial->getSubName(), "Face1");
    EXPECT_EQ(other->getValue(), surviving);
    EXPECT_STREQ(other->getSubName(), "Face2");
    EXPECT_EQ(surviving->getInListProp(),
              (std::vector<App::DepEdge> {{_ownerA, "OtherLink", surviving, ""}}));
}

TEST_F(PropertyLinksReferenceRegistryTest, FilenameSetterResolvesAndClearsLocalNames)
{
    auto* target = _doc->addObject<App::FeatureTest>("LocalTarget");
    ASSERT_NE(target, nullptr);
    auto* link = dynamic_cast<App::PropertyXLink*>(
        _ownerA->addDynamicProperty("App::PropertyXLink", "LocalByName"));
    ASSERT_NE(link, nullptr);

    link->setValue(std::string(), std::string("LocalTarget"), {"Face1"});
    EXPECT_EQ(link->getValue(), target);
    EXPECT_STREQ(link->getSubName(), "Face1");
    link->setValue(std::string(), std::string("MissingLocal"), {"Face2"});
    EXPECT_EQ(link->getValue(), nullptr);
    EXPECT_STREQ(link->getObjectName(), "MissingLocal");
    EXPECT_EQ(link->checkRestore(), 2);
    link->setValue(std::string(), std::string("LocalTarget"), {"Face3"});
    EXPECT_EQ(link->getValue(), target);
    EXPECT_STREQ(link->getSubName(), "Face3");

    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto path = directory.filePath(QStringLiteral("owner.FCStd")).toStdString();
    ASSERT_TRUE(_doc->saveAs(path.c_str()));
    link->setValue(std::string(path), std::string("LocalTarget"), {"Face4"});
    EXPECT_EQ(link->getValue(), target);
    EXPECT_EQ(link->getDocument(), nullptr);
    EXPECT_STREQ(link->getSubName(), "Face4");

    link->setValue(std::string(), std::string(), {});
    EXPECT_EQ(link->getValue(), nullptr);
    EXPECT_EQ(link->checkRestore(), 0);
}

TEST_F(PropertyLinksReferenceRegistryTest, SavedLocalFilenameResolvesAfterTargetCreation)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto path = directory.filePath(QStringLiteral("owner.FCStd")).toStdString();
    ASSERT_TRUE(_doc->saveAs(path.c_str()));
    auto* link = dynamic_cast<App::PropertyXLink*>(
        _ownerA->addDynamicProperty("App::PropertyXLink", "LocalByFilename"));
    ASSERT_NE(link, nullptr);

    link->setValue(std::string(path), std::string("LaterTarget"), {"Face1"});
    EXPECT_EQ(link->getValue(), nullptr);
    EXPECT_STREQ(link->getObjectName(), "LaterTarget");
    auto* target = _doc->addObject<App::FeatureTest>("LaterTarget");
    ASSERT_NE(target, nullptr);
    link->setValue(std::string(path), std::string("LaterTarget"), {"Face1"});
    EXPECT_EQ(link->getValue(), target);
    EXPECT_STREQ(link->getSubName(), "Face1");
    EXPECT_TRUE(target->getInListEx(false).contains(_ownerA));
}

TEST_F(PropertyLinksReferenceRegistryTest, PartialExternalLinkLoadsWhenPartialIsDisabled)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    auto& app = App::GetApplication();
    ForeignDocument foreign("xlink_partial_source");
    ASSERT_NE(foreign.document, nullptr);
    ASSERT_NE(foreign.document->addObject<App::FeatureTest>("Target"), nullptr);
    const auto sourcePath = directory.filePath(QStringLiteral("source.FCStd")).toStdString();
    ASSERT_TRUE(foreign.document->saveAs(sourcePath.c_str()));
    _doc->FileName.setValue(directory.filePath(QStringLiteral("owner.FCStd")).toStdString());
    ASSERT_TRUE(app.closeDocument(foreign.name.c_str()));
    foreign.document = nullptr;

    auto* link = dynamic_cast<App::PropertyXLink*>(
        _ownerA->addDynamicProperty("App::PropertyXLink", "PartialExternal"));
    ASSERT_NE(link, nullptr);
    link->setAllowPartial(true);
    link->setValue(std::string(sourcePath), std::string("Target"), {"Face1"});
    EXPECT_EQ(link->getValue(), nullptr);
    EXPECT_EQ(link->checkRestore(), 0);
    link->setAllowPartial(false);
    foreign.document = link->getDocument();
    ASSERT_NE(foreign.document, nullptr);
    foreign.name = foreign.document->getName();
    EXPECT_EQ(link->getValue(), foreign.document->getObject("Target"));
    EXPECT_STREQ(link->getSubName(), "Face1");
}

TEST_F(PropertyLinksReferenceRegistryTest, LinkListValidatesAllTargetsBeforeChangingTheList)
{
    auto* existing = _doc->addObject<App::FeatureTest>("ExistingTarget");
    auto* replacement = _doc->addObject<App::FeatureTest>("ReplacementTarget");
    ASSERT_NE(existing, nullptr);
    ASSERT_NE(replacement, nullptr);
    ForeignDocument source("unsaved_list_source");
    auto* external = source.document->addObject<App::FeatureTest>("ExternalTarget");
    ASSERT_NE(external, nullptr);

    auto* links = dynamic_cast<App::PropertyXLinkList*>(
        _ownerA->addDynamicProperty("App::PropertyXLinkList", "ValidatedLinks"));
    ASSERT_NE(links, nullptr);
    links->setValues(std::vector<App::DocumentObject*> {existing});

    App::FeatureTest unattached;
    EXPECT_THROW(links->setValues(std::vector<App::DocumentObject*> {replacement, &unattached}),
                 Base::ValueError);
    EXPECT_THROW(links->setValues(std::vector<App::DocumentObject*> {replacement, _ownerA}),
                 Base::ValueError);
    EXPECT_THROW(links->appendPair(replacement, external), Base::RuntimeError);
    EXPECT_EQ(links->getSize(), 1);
    std::vector<App::DocumentObject*> resolved;
    links->getLinks(resolved);
    EXPECT_EQ(resolved, std::vector<App::DocumentObject*> {existing});
    EXPECT_TRUE(existing->getInListEx(false).contains(_ownerA));
    EXPECT_FALSE(replacement->getInListEx(false).contains(_ownerA));
    EXPECT_FALSE(external->getInListEx(false).contains(_ownerA));

    links->appendPair(replacement, nullptr);
    EXPECT_EQ(links->getSize(), 3);
    resolved.clear();
    links->getLinks(resolved);
    EXPECT_EQ(resolved, (std::vector<App::DocumentObject*> {existing, replacement}));
}

TEST_F(PropertyLinksReferenceRegistryTest, CompoundExternalLinksEnumerateSubnamesAcrossReopen)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    auto& app = App::GetApplication();
    ForeignDocument foreign("xlink_subnames_source");
    App::DocumentObject* first = foreign.document->addObject<App::FeatureTest>("First");
    App::DocumentObject* second = foreign.document->addObject<App::FeatureTest>("Second");
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    const auto sourcePath = directory.filePath(QStringLiteral("source.FCStd")).toStdString();
    ASSERT_TRUE(foreign.document->saveAs(sourcePath.c_str()));
    _doc->FileName.setValue(directory.filePath(QStringLiteral("owner.FCStd")).toStdString());
    auto* links = dynamic_cast<App::PropertyXLinkSubList*>(
        _ownerA->addDynamicProperty("App::PropertyXLinkSubList", "ExternalSubnames"));
    ASSERT_NE(links, nullptr);
    links->setValues(std::map<App::DocumentObject*, std::vector<std::string>> {
        {first, {"Face1", "Face2"}}, {second, {}}});

    auto check = [&](App::DocumentObject* expectedFirst, App::DocumentObject* expectedSecond) {
        std::vector<App::DocumentObject*> objects;
        std::vector<std::string> subnames;
        links->getLinks(objects, false, &subnames, true);
        ASSERT_EQ(objects.size(), subnames.size());
        std::vector<std::pair<App::DocumentObject*, std::string>> pairs;
        for (std::size_t i = 0; i < objects.size(); ++i) {
            pairs.emplace_back(objects[i], subnames[i]);
        }
        const std::vector<std::pair<App::DocumentObject*, std::string>> expected {
            {expectedFirst, "Face1"}, {expectedFirst, "Face2"}, {expectedSecond, ""}};
        EXPECT_TRUE(std::ranges::is_permutation(pairs, expected));
    };
    check(first, second);
    ASSERT_TRUE(app.closeDocument(foreign.name.c_str()));
    foreign.document = nullptr;
    std::vector<App::DocumentObject*> objects;
    std::vector<std::string> subnames;
    links->getLinks(objects, false, &subnames, true);
    EXPECT_TRUE(objects.empty());
    EXPECT_TRUE(subnames.empty());
    foreign.document = app.openDocument(sourcePath.c_str());
    ASSERT_NE(foreign.document, nullptr);
    foreign.name = foreign.document->getName();
    first = foreign.document->getObject("First");
    second = foreign.document->getObject("Second");
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    check(first, second);
}

TEST_F(PropertyLinksReferenceRegistryTest, ExternalAssignmentRequiresSavedDocuments)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    ForeignDocument source("xlink_unsaved_source");
    ASSERT_NE(source.document, nullptr);
    auto* external = source.document->addObject<App::FeatureTest>("External");
    ASSERT_NE(external, nullptr);
    auto* link = dynamic_cast<App::PropertyXLink*>(
        _ownerA->addDynamicProperty("App::PropertyXLink", "CheckedExternalLink"));
    ASSERT_NE(link, nullptr);
    link->setValue(_ownerB, "Face1");

    const auto expectOriginal = [&] {
        EXPECT_EQ(link->getValue(), _ownerB);
        EXPECT_STREQ(link->getSubName(), "Face1");
        EXPECT_TRUE(_ownerB->getInListEx(false).contains(_ownerA));
        EXPECT_FALSE(external->getInListEx(false).contains(_ownerA));
    };
    EXPECT_THROW(link->setValue(external, "Face2"), Base::RuntimeError);
    expectOriginal();

    const auto sourcePath = directory.filePath(QStringLiteral("source.FCStd")).toStdString();
    ASSERT_TRUE(source.document->saveAs(sourcePath.c_str()));
    EXPECT_THROW(link->setValue(std::string(sourcePath), std::string("External"), {"Face2"}),
                 Base::RuntimeError);
    expectOriginal();

    const auto ownerPath = directory.filePath(QStringLiteral("owner.FCStd")).toStdString();
    ASSERT_TRUE(_doc->saveAs(ownerPath.c_str()));
    link->setValue(std::string(sourcePath), std::string("External"), {"Face2"});
    EXPECT_EQ(link->getValue(), external);
    EXPECT_EQ(link->getDocument(), source.document);
    EXPECT_STREQ(link->getSubName(), "Face2");
    EXPECT_FALSE(_ownerB->getInListEx(false).contains(_ownerA));
    EXPECT_TRUE(external->getInListEx(false).contains(_ownerA));
}

TEST_F(PropertyLinksReferenceRegistryTest, ResolveOpenExternalDocumentByFilename)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    ForeignDocument foreign("xlink_filename_source");
    auto* target = foreign.document->addObject<App::FeatureTest>("Target");
    ASSERT_NE(target, nullptr);
    const auto sourcePath = directory.filePath(QStringLiteral("source.FCStd")).toStdString();
    ASSERT_TRUE(foreign.document->saveAs(sourcePath.c_str()));
    ASSERT_TRUE(QDir(directory.path()).mkdir(QStringLiteral("nested")));
    const std::string sourceAlias = "nested/../source.FCStd";
    const auto ownerPath = directory.filePath(QStringLiteral("owner.FCStd")).toStdString();
    ASSERT_TRUE(_doc->saveAs(ownerPath.c_str()));
    auto* link = dynamic_cast<App::PropertyXLink*>(
        _ownerA->addDynamicProperty("App::PropertyXLink", "ExternalByFilename"));
    ASSERT_NE(link, nullptr);

    bool retainedDuringNotification = false;
    {
        fastsignals::scoped_connection observer = _ownerA->signalBeforeChange.connect(
            [&](const App::DocumentObject&, const App::Property& property) {
                if (&property == link) {
                    retainedDuringNotification =
                        foreign.document->collaborationService().closeAdmissionActive();
                }
            });
        link->setValue(std::string(sourceAlias), std::string("Target"), {"Face1"});
    }
    EXPECT_TRUE(retainedDuringNotification);
    EXPECT_FALSE(foreign.document->collaborationService().closeAdmissionActive());
    EXPECT_EQ(link->getValue(), target);
    EXPECT_EQ(link->getDocument(), foreign.document);
    EXPECT_STREQ(link->getSubName(), "Face1");
    EXPECT_TRUE(target->getInListEx(false).contains(_ownerA));
    link->setValue(std::string(sourcePath), std::string("Target"), {"Face2"});
    EXPECT_EQ(link->getValue(), target);
    EXPECT_STREQ(link->getSubName(), "Face2");
    link->setValue(std::string(sourceAlias), std::string("Target"), {"Face2"});
    EXPECT_EQ(link->getValue(), target);
    EXPECT_STREQ(link->getSubName(), "Face2");
}

TEST_F(PropertyLinksReferenceRegistryTest, UnboundExternalLinksResolveAfterSourceGetsFilename)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    ForeignDocument source("xlink_late_filename_source");
    auto* firstTarget = source.document->addObject<App::FeatureTest>("First");
    auto* secondTarget = source.document->addObject<App::FeatureTest>("Second");
    ASSERT_NE(firstTarget, nullptr);
    ASSERT_NE(secondTarget, nullptr);
    const auto sourcePath = directory.filePath(QStringLiteral("source.FCStd")).toStdString();
    _doc->FileName.setValue(directory.filePath(QStringLiteral("owner.FCStd")).toStdString());
    auto* first = dynamic_cast<App::PropertyXLink*>(
        _ownerA->addDynamicProperty("App::PropertyXLink", "FirstExternal"));
    auto* second = dynamic_cast<App::PropertyXLink*>(
        _ownerB->addDynamicProperty("App::PropertyXLink", "SecondExternal"));
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);

    first->setValue(std::string(sourcePath), std::string("First"), {"Face1"});
    EXPECT_EQ(first->getValue(), nullptr);
    EXPECT_STREQ(first->getObjectName(), "First");
    source.document->FileName.setValue(sourcePath);
    second->setValue(std::string(sourcePath), std::string("Second"), {"Face2"});
    EXPECT_EQ(first->getValue(), firstTarget);
    EXPECT_EQ(second->getValue(), secondTarget);
    EXPECT_STREQ(first->getSubName(), "Face1");
    EXPECT_STREQ(second->getSubName(), "Face2");
    EXPECT_TRUE(firstTarget->getInListEx(false).contains(_ownerA));
    EXPECT_TRUE(secondTarget->getInListEx(false).contains(_ownerB));
}

TEST_F(PropertyLinksReferenceRegistryTest, ExportOwnerWithoutLocalTargetRetainsExternalReference)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    auto* target = _doc->addObject<App::FeatureTest>("ExportTarget");
    ASSERT_NE(target, nullptr);
    auto* link = dynamic_cast<App::PropertyXLink*>(
        _ownerA->addDynamicProperty("App::PropertyXLink", "ExportLink"));
    ASSERT_NE(link, nullptr);
    link->setValue(target, "Face1");
    const auto sourcePath = directory.filePath(QStringLiteral("source.FCStd")).toStdString();
    ASSERT_TRUE(_doc->saveAs(sourcePath.c_str()));

    std::stringstream archive(std::ios::in | std::ios::out | std::ios::binary);
    {
        App::MergeDocuments exporter(_doc);
        _doc->exportObjects({_ownerA}, archive);
    }
    ASSERT_TRUE(QDir().mkpath(directory.filePath(QStringLiteral("destination"))));
    ForeignDocument destination("xlink_export_destination");
    ASSERT_NE(destination.document, nullptr);
    destination.document->FileName.setValue(
        directory.filePath(QStringLiteral("destination/destination.FCStd")).toStdString());
    archive.seekg(0);
    App::MergeDocuments importer(destination.document);
    const auto imported = importer.importObjects(archive);
    ASSERT_EQ(imported.size(), 1U);
    auto* importedLink = dynamic_cast<App::PropertyXLink*>(
        imported.front()->getPropertyByName("ExportLink"));
    ASSERT_NE(importedLink, nullptr);
    EXPECT_EQ(importedLink->getValue(), target);
    EXPECT_EQ(importedLink->getDocument(), _doc);
    EXPECT_STREQ(importedLink->getSubName(), "Face1");
    EXPECT_TRUE(target->getInListEx(false).contains(imported.front()));
}

TEST_F(PropertyLinksReferenceRegistryTest, ExportOwnerAndTargetRemapsLinkToImportedObject)
{
    auto* target = _doc->addObject<App::FeatureTest>("ExportTarget");
    ASSERT_NE(target, nullptr);
    auto* link = dynamic_cast<App::PropertyXLink*>(
        _ownerA->addDynamicProperty("App::PropertyXLink", "ExportLink"));
    ASSERT_NE(link, nullptr);
    link->setValue(target, "Face1");

    std::stringstream archive(std::ios::in | std::ios::out | std::ios::binary);
    {
        App::MergeDocuments exporter(_doc);
        _doc->exportObjects({_ownerA, target}, archive);
    }
    ForeignDocument destination("xlink_contained_export_destination");
    ASSERT_NE(destination.document, nullptr);
    auto* existing = destination.document->addObject<App::FeatureTest>("ExportTarget");
    ASSERT_NE(existing, nullptr);
    archive.seekg(0);
    App::MergeDocuments importer(destination.document);
    const auto imported = importer.importObjects(archive);
    ASSERT_EQ(imported.size(), 2U);
    App::DocumentObject* importedOwner = nullptr;
    App::DocumentObject* importedTarget = nullptr;
    for (auto* object : imported) {
        if (object->getPropertyByName("ExportLink")) {
            importedOwner = object;
        }
        else {
            importedTarget = object;
        }
    }
    ASSERT_NE(importedOwner, nullptr);
    ASSERT_NE(importedTarget, nullptr);
    ASSERT_NE(importedTarget, existing);
    EXPECT_EQ(destination.document->getObject("ExportTarget"), existing);
    EXPECT_STRNE(importedTarget->getNameInDocument(), "ExportTarget");
    auto* importedLink = dynamic_cast<App::PropertyXLink*>(
        importedOwner->getPropertyByName("ExportLink"));
    ASSERT_NE(importedLink, nullptr);
    EXPECT_EQ(importedLink->getValue(), importedTarget);
    EXPECT_EQ(importedLink->getDocument(), nullptr);
    EXPECT_STREQ(importedLink->getSubName(), "Face1");
    EXPECT_TRUE(importedTarget->getInListEx(false).contains(importedOwner));
    EXPECT_FALSE(existing->getInListEx(false).contains(importedOwner));
    EXPECT_FALSE(target->getInListEx(false).contains(importedOwner));
}

TEST_F(PropertyLinksReferenceRegistryTest, ClosingOneOwnerPreservesOtherLinksThroughSourceSaveAs)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    auto& app = App::GetApplication();
    ForeignDocument source("xlink_shared_save_source");
    ForeignDocument otherOwner("xlink_shared_save_owner");
    ASSERT_NE(source.document, nullptr);
    ASSERT_NE(otherOwner.document, nullptr);
    App::DocumentObject* firstTarget = source.document->addObject<App::FeatureTest>("First");
    App::DocumentObject* secondTarget = source.document->addObject<App::FeatureTest>("Second");
    auto* otherObject = otherOwner.document->addObject<App::FeatureTest>("OtherOwner");
    ASSERT_NE(firstTarget, nullptr);
    ASSERT_NE(secondTarget, nullptr);
    ASSERT_NE(otherObject, nullptr);
    const auto sourcePath = directory.filePath(QStringLiteral("source.FCStd")).toStdString();
    const auto movedPath = directory.filePath(QStringLiteral("moved.FCStd")).toStdString();
    ASSERT_TRUE(source.document->saveAs(sourcePath.c_str()));
    _doc->FileName.setValue(directory.filePath(QStringLiteral("owner.FCStd")).toStdString());
    otherOwner.document->FileName.setValue(
        directory.filePath(QStringLiteral("other-owner.FCStd")).toStdString());
    auto* links = dynamic_cast<App::PropertyXLinkSubList*>(
        _ownerA->addDynamicProperty("App::PropertyXLinkSubList", "ExternalList"));
    auto* otherLink = dynamic_cast<App::PropertyXLink*>(
        otherObject->addDynamicProperty("App::PropertyXLink", "External"));
    ASSERT_NE(links, nullptr);
    ASSERT_NE(otherLink, nullptr);
    links->setValues(std::map<App::DocumentObject*, std::vector<std::string>> {
        {firstTarget, {"Face1"}}, {secondTarget, {"Face2"}}});
    otherLink->setValue(firstTarget, "Face3");

    ASSERT_TRUE(source.document->saveAs(movedPath.c_str()));
    EXPECT_EQ(otherLink->getValue(), firstTarget);
    ASSERT_TRUE(app.closeDocument(otherOwner.name.c_str()));
    otherOwner.document = nullptr;
    std::vector<App::DocumentObject*> resolved;
    links->getLinks(resolved);
    const std::vector<App::DocumentObject*> expected {firstTarget, secondTarget};
    EXPECT_TRUE(std::ranges::is_permutation(resolved, expected));
    EXPECT_TRUE(firstTarget->getInListEx(false).contains(_ownerA));
    EXPECT_TRUE(secondTarget->getInListEx(false).contains(_ownerA));

    ASSERT_TRUE(app.closeDocument(source.name.c_str()));
    source.document = nullptr;
    resolved.clear();
    links->getLinks(resolved);
    EXPECT_TRUE(resolved.empty());
    source.document = app.openDocument(movedPath.c_str());
    ASSERT_NE(source.document, nullptr);
    source.name = source.document->getName();
    firstTarget = source.document->getObject("First");
    secondTarget = source.document->getObject("Second");
    ASSERT_NE(firstTarget, nullptr);
    ASSERT_NE(secondTarget, nullptr);
    resolved.clear();
    std::vector<std::string> subnames;
    links->getLinks(resolved, false, &subnames, true);
    ASSERT_EQ(resolved.size(), subnames.size());
    std::vector<std::pair<App::DocumentObject*, std::string>> pairs;
    for (std::size_t i = 0; i < resolved.size(); ++i) {
        pairs.emplace_back(resolved[i], subnames[i]);
    }
    const std::vector<std::pair<App::DocumentObject*, std::string>> expectedPairs {
        {firstTarget, "Face1"}, {secondTarget, "Face2"}};
    EXPECT_TRUE(std::ranges::is_permutation(pairs, expectedPairs));
}

TEST_F(PropertyLinksReferenceRegistryTest, SavingNewSourceResolvesPendingExternalLink)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    ForeignDocument source("xlink_pending_save_source");
    auto* target = source.document->addObject<App::FeatureTest>("Target");
    ASSERT_NE(target, nullptr);
    const auto sourcePath = directory.filePath(QStringLiteral("source.FCStd")).toStdString();
    _doc->FileName.setValue(directory.filePath(QStringLiteral("owner.FCStd")).toStdString());
    auto* link = dynamic_cast<App::PropertyXLink*>(
        _ownerA->addDynamicProperty("App::PropertyXLink", "PendingSource"));
    ASSERT_NE(link, nullptr);
    link->setValue(std::string(sourcePath), std::string("Target"), {"Face1"});
    EXPECT_EQ(link->getValue(), nullptr);
    EXPECT_STREQ(link->getObjectName(), "Target");

    ASSERT_TRUE(source.document->saveAs(sourcePath.c_str()));
    EXPECT_EQ(link->getValue(), target);
    EXPECT_EQ(link->getDocument(), source.document);
    EXPECT_STREQ(link->getSubName(), "Face1");
    EXPECT_TRUE(target->getInListEx(false).contains(_ownerA));
}

TEST_F(PropertyLinksReferenceRegistryTest, PartialSourceReloadRetainsExternalLink)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    auto& app = App::GetApplication();
    ForeignDocument source("xlink_partial_reload_source");
    ForeignDocument owner("xlink_partial_reload_owner");
    ASSERT_NE(source.document, nullptr);
    ASSERT_NE(owner.document, nullptr);
    auto* target = source.document->addObject<App::FeatureTest>("Target");
    ASSERT_NE(target, nullptr);
    ASSERT_NE(source.document->addObject<App::FeatureTest>("Unrelated"), nullptr);
    auto* object = owner.document->addObject<App::FeatureTest>("Owner");
    ASSERT_NE(object, nullptr);
    const auto sourcePath = directory.filePath(QStringLiteral("source.FCStd")).toStdString();
    const auto ownerPath = directory.filePath(QStringLiteral("owner.FCStd")).toStdString();
    ASSERT_TRUE(source.document->saveAs(sourcePath.c_str()));
    ASSERT_TRUE(owner.document->saveAs(ownerPath.c_str()));
    auto* link = dynamic_cast<App::PropertyXLink*>(
        object->addDynamicProperty("App::PropertyXLink", "External"));
    ASSERT_NE(link, nullptr);
    link->setValue(target, "Face1");
    ASSERT_TRUE(owner.document->save());
    ASSERT_TRUE(app.closeDocument(owner.name.c_str()));
    owner.document = nullptr;
    ASSERT_TRUE(app.closeDocument(source.name.c_str()));
    source.document = nullptr;

    owner.document = app.openDocument(ownerPath.c_str());
    ASSERT_NE(owner.document, nullptr);
    owner.name = owner.document->getName();
    auto* reopenedOwner = owner.document->getObject("Owner");
    ASSERT_NE(reopenedOwner, nullptr);
    link = dynamic_cast<App::PropertyXLink*>(reopenedOwner->getPropertyByName("External"));
    ASSERT_NE(link, nullptr);
    auto* partialTarget = link->getValue();
    ASSERT_NE(partialTarget, nullptr);
    source.document = partialTarget->getDocument();
    ASSERT_NE(source.document, nullptr);
    source.name = source.document->getName();
    ASSERT_TRUE(source.document->testStatus(App::Document::PartialDoc));
    EXPECT_STREQ(link->getSubName(), "Face1");
    link->setValue(nullptr);
    EXPECT_EQ(link->getValue(), nullptr);

    // Bind an existing object that was omitted by the partial load.
    ASSERT_EQ(source.document->getObject("Unrelated"), nullptr);
    auto* pendingLink = dynamic_cast<App::PropertyXLink*>(
        reopenedOwner->addDynamicProperty("App::PropertyXLink", "PendingExternal"));
    ASSERT_NE(pendingLink, nullptr);
    pendingLink->setValue(std::string(sourcePath), std::string("Unrelated"), {"Face3"});
    EXPECT_EQ(pendingLink->getValue(), nullptr);
    EXPECT_STREQ(pendingLink->getObjectName(), "Unrelated");

    link->setValue(std::string(sourcePath), std::string("Target"), {"Face2"});
    EXPECT_EQ(link->getValue(), partialTarget);
    EXPECT_STREQ(link->getSubName(), "Face2");

    auto* fullSource = app.openDocument(sourcePath.c_str());
    ASSERT_NE(fullSource, nullptr);
    source.document = fullSource;
    source.name = source.document->getName();
    EXPECT_FALSE(source.document->testStatus(App::Document::PartialDoc));
    ASSERT_NE(source.document->getObject("Target"), nullptr);
    ASSERT_EQ(link->getValue(), source.document->getObject("Target"));
    EXPECT_STREQ(link->getSubName(), "Face2");
    EXPECT_TRUE(link->getValue()->getInListEx(false).contains(reopenedOwner));
    ASSERT_NE(source.document->getObject("Unrelated"), nullptr);
    ASSERT_EQ(pendingLink->getValue(), source.document->getObject("Unrelated"));
    EXPECT_STREQ(pendingLink->getSubName(), "Face3");
    EXPECT_TRUE(pendingLink->getValue()->getInListEx(false).contains(reopenedOwner));
}

TEST_F(PropertyLinksReferenceRegistryTest, MissingTargetOnSourceOpenCanBeRebound)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    auto& app = App::GetApplication();
    ForeignDocument source("xlink_open_missing_source");
    ASSERT_NE(source.document, nullptr);
    ASSERT_NE(source.document->addObject<App::FeatureTest>("Existing"), nullptr);
    const auto sourcePath = directory.filePath(QStringLiteral("source.FCStd")).toStdString();
    ASSERT_TRUE(source.document->saveAs(sourcePath.c_str()));
    _doc->FileName.setValue(directory.filePath(QStringLiteral("owner.FCStd")).toStdString());
    ASSERT_TRUE(app.closeDocument(source.name.c_str()));
    source.document = nullptr;

    auto* link = dynamic_cast<App::PropertyXLink*>(
        _ownerA->addDynamicProperty("App::PropertyXLink", "External"));
    ASSERT_NE(link, nullptr);
    link->setValue(std::string(sourcePath), std::string("NewTarget"), {"Face1"});
    EXPECT_EQ(link->getValue(), nullptr);
    source.document = app.openDocument(sourcePath.c_str());
    ASSERT_NE(source.document, nullptr);
    source.name = source.document->getName();
    EXPECT_EQ(link->getValue(), nullptr);
    EXPECT_EQ(link->getDocument(), source.document);
    std::string message;
    EXPECT_EQ(link->checkRestore(&message), 2);
    EXPECT_NE(message.find("NewTarget"), std::string::npos);

    auto* target = source.document->addObject<App::FeatureTest>("NewTarget");
    ASSERT_NE(target, nullptr);
    link->setValue(std::string(sourcePath), std::string("NewTarget"), {"Face1"});
    EXPECT_EQ(link->getValue(), target);
    EXPECT_STREQ(link->getSubName(), "Face1");
    EXPECT_EQ(link->checkRestore(), 0);
    EXPECT_TRUE(target->getInListEx(false).contains(_ownerA));
}

TEST_F(PropertyLinksReferenceRegistryTest, ReopeningOwnerRestoresTwoLinksToSameSource)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    auto& app = App::GetApplication();
    ForeignDocument source("xlink_two_restored_source");
    ForeignDocument owner("xlink_two_restored_owner");
    ASSERT_NE(source.document, nullptr);
    ASSERT_NE(owner.document, nullptr);
    auto* firstTarget = source.document->addObject<App::FeatureTest>("First");
    auto* secondTarget = source.document->addObject<App::FeatureTest>("Second");
    auto* object = owner.document->addObject<App::FeatureTest>("Owner");
    ASSERT_TRUE(firstTarget && secondTarget && object);
    const auto sourcePath = directory.filePath(QStringLiteral("source.FCStd")).toStdString();
    const auto ownerPath = directory.filePath(QStringLiteral("owner.FCStd")).toStdString();
    ASSERT_TRUE(source.document->saveAs(sourcePath.c_str()));
    ASSERT_TRUE(owner.document->saveAs(ownerPath.c_str()));
    auto* first = dynamic_cast<App::PropertyXLink*>(
        object->addDynamicProperty("App::PropertyXLink", "FirstExternal"));
    auto* second = dynamic_cast<App::PropertyXLink*>(
        object->addDynamicProperty("App::PropertyXLink", "SecondExternal"));
    ASSERT_TRUE(first && second);
    first->setValue(firstTarget, "Face1");
    second->setValue(secondTarget, "Face2");
    ASSERT_TRUE(owner.document->save());
    ASSERT_TRUE(app.closeDocument(owner.name.c_str()));
    owner.document = nullptr;
    ASSERT_TRUE(app.closeDocument(source.name.c_str()));
    source.document = nullptr;

    owner.document = app.openDocument(ownerPath.c_str());
    ASSERT_NE(owner.document, nullptr);
    owner.name = owner.document->getName();
    auto* reopenedOwner = owner.document->getObject("Owner");
    ASSERT_NE(reopenedOwner, nullptr);
    first = dynamic_cast<App::PropertyXLink*>(reopenedOwner->getPropertyByName("FirstExternal"));
    second = dynamic_cast<App::PropertyXLink*>(reopenedOwner->getPropertyByName("SecondExternal"));
    ASSERT_TRUE(first && second);
    ASSERT_NE(first->getValue(), nullptr);
    ASSERT_NE(second->getValue(), nullptr);
    source.document = first->getValue()->getDocument();
    ASSERT_NE(source.document, nullptr);
    source.name = source.document->getName();
    EXPECT_EQ(source.document->getFileNameSnapshot(), sourcePath);
    EXPECT_EQ(first->getValue(), source.document->getObject("First"));
    EXPECT_EQ(second->getValue(), source.document->getObject("Second"));
    EXPECT_STREQ(first->getSubName(), "Face1");
    EXPECT_STREQ(second->getSubName(), "Face2");
    EXPECT_TRUE(first->getValue()->getInListEx(false).contains(reopenedOwner));
    EXPECT_TRUE(second->getValue()->getInListEx(false).contains(reopenedOwner));
}

TEST_F(PropertyLinksReferenceRegistryTest, ReassignSameExternalLinkAfterOwnerMoves)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    ASSERT_TRUE(QDir().mkpath(directory.filePath(QStringLiteral("first"))));
    ASSERT_TRUE(QDir().mkpath(directory.filePath(QStringLiteral("second"))));
    auto& app = App::GetApplication();
    ForeignDocument source("xlink_rebase_source");
    ForeignDocument owner("xlink_rebase_owner");
    ASSERT_NE(source.document, nullptr);
    ASSERT_NE(owner.document, nullptr);
    auto* target = source.document->addObject<App::FeatureTest>("Target");
    auto* object = owner.document->addObject<App::FeatureTest>("Owner");
    ASSERT_TRUE(target && object);
    const auto sourcePath = directory.filePath(QStringLiteral("first/source.FCStd")).toStdString();
    const auto originalPath = directory.filePath(QStringLiteral("first/owner.FCStd")).toStdString();
    const auto movedPath = directory.filePath(QStringLiteral("second/owner.FCStd")).toStdString();
    ASSERT_TRUE(source.document->saveAs(sourcePath.c_str()));
    ASSERT_TRUE(owner.document->saveAs(originalPath.c_str()));
    auto* link = dynamic_cast<App::PropertyXLink*>(
        object->addDynamicProperty("App::PropertyXLink", "External"));
    ASSERT_NE(link, nullptr);
    link->setValue(std::string(sourcePath), std::string("Target"), {"Face1"});
    ASSERT_EQ(link->getValue(), target);
    ASSERT_TRUE(owner.document->saveAs(movedPath.c_str()));
    link->setValue(std::string(sourcePath), std::string("Target"), {"Face1"});
    EXPECT_EQ(link->getValue(), target);
    EXPECT_STREQ(link->getSubName(), "Face1");
    ASSERT_TRUE(owner.document->save());
    ASSERT_TRUE(app.closeDocument(owner.name.c_str()));
    owner.document = nullptr;
    ASSERT_TRUE(app.closeDocument(source.name.c_str()));
    source.document = nullptr;

    owner.document = app.openDocument(movedPath.c_str());
    ASSERT_NE(owner.document, nullptr);
    owner.name = owner.document->getName();
    auto* reopenedOwner = owner.document->getObject("Owner");
    ASSERT_NE(reopenedOwner, nullptr);
    link = dynamic_cast<App::PropertyXLink*>(reopenedOwner->getPropertyByName("External"));
    ASSERT_NE(link, nullptr);
    auto* reopenedTarget = link->getValue();
    ASSERT_NE(reopenedTarget, nullptr);
    source.document = reopenedTarget->getDocument();
    ASSERT_NE(source.document, nullptr);
    source.name = source.document->getName();
    EXPECT_EQ(source.document->getFileNameSnapshot(), sourcePath);
    EXPECT_EQ(reopenedTarget, source.document->getObject("Target"));
    EXPECT_STREQ(link->getSubName(), "Face1");
    EXPECT_TRUE(reopenedTarget->getInListEx(false).contains(reopenedOwner));
}

TEST_F(PropertyLinksReferenceRegistryTest, transactionReplayPreservesOrdinaryLinkMultiplicity)
{
    auto* target = _doc->addObject<App::FeatureTest>("ReplayTarget");
    auto* other = _doc->addObject<App::FeatureTest>("ReplayOther");
    auto* owner = _doc->addObject<App::FeatureTest>("ReplayOwner");
    auto* survivor = _doc->addObject<App::FeatureTest>("ReplaySurvivor");
    ASSERT_NE(target, nullptr);
    ASSERT_NE(other, nullptr);
    ASSERT_NE(owner, nullptr);
    ASSERT_NE(survivor, nullptr);
    auto* list = dynamic_cast<App::PropertyLinkList*>(
        owner->addDynamicProperty("App::PropertyLinkList", "ReplayLinks"));
    auto* single = dynamic_cast<App::PropertyLink*>(
        owner->addDynamicProperty("App::PropertyLink", "ReplaySingle"));
    auto* kept = dynamic_cast<App::PropertyLink*>(
        survivor->addDynamicProperty("App::PropertyLink", "Kept"));
    ASSERT_NE(list, nullptr);
    ASSERT_NE(single, nullptr);
    ASSERT_NE(kept, nullptr);
    list->setValues({target, other, target});
    single->setValue(target);
    kept->setValue(target);
    const std::vector<App::DocumentObject*> expectedTargets {target, other, target};
    EXPECT_EQ(owner->getOutListOfProperty(list), expectedTargets);
    const std::vector<App::DocumentObject*> initialBacklinks {owner, owner, owner, survivor};
    const std::vector<App::DepEdge> initialEdges {
        {owner, "ReplayLinks", target, ""}, {owner, "ReplayLinks", target, ""},
        {owner, "ReplaySingle", target, ""}, {survivor, "Kept", target, ""}};
    EXPECT_EQ(target->getInList(), initialBacklinks);
    EXPECT_EQ(target->getInListProp(), initialEdges);

    const std::vector<App::DocumentObject*> keptBacklinks {survivor};
    const std::vector<App::DepEdge> keptEdges {{survivor, "Kept", target, ""}};
    const std::vector<App::DocumentObject*> replayedBacklinks {survivor, owner, owner, owner};
    const std::vector<App::DepEdge> replayedEdges {
        {survivor, "Kept", target, ""}, {owner, "ReplayLinks", target, ""},
        {owner, "ReplayLinks", target, ""}, {owner, "ReplaySingle", target, ""}};
    _doc->clearUndos();
    ASSERT_NE(_doc->openTransaction("Remove link owner"), 0);
    _doc->removeObject("ReplayOwner");
    _doc->commitTransaction();
    EXPECT_EQ(target->getInList(), keptBacklinks);
    EXPECT_EQ(target->getInListProp(), keptEdges);
    ASSERT_TRUE(_doc->undo());
    ASSERT_EQ(_doc->getObject("ReplayOwner"), owner);
    EXPECT_EQ(owner->getOutListOfProperty(list), expectedTargets);
    EXPECT_EQ(target->getInList(), replayedBacklinks);
    const auto firstReplayEdges = target->getInListProp();
    ASSERT_EQ(firstReplayEdges.size(), replayedEdges.size());
    EXPECT_EQ(firstReplayEdges.front(), keptEdges.front());
    EXPECT_TRUE(std::is_permutation(firstReplayEdges.begin(), firstReplayEdges.end(),
                                    replayedEdges.begin(), replayedEdges.end()));
    ASSERT_TRUE(_doc->redo());
    EXPECT_EQ(target->getInList(), keptBacklinks);
    EXPECT_EQ(target->getInListProp(), keptEdges);
    ASSERT_TRUE(_doc->undo());
    EXPECT_EQ(target->getInList(), replayedBacklinks);
    EXPECT_EQ(target->getInListProp(), firstReplayEdges);
}

TEST_F(PropertyLinksReferenceRegistryTest, DirectLinkSetterAllowsUnrelatedCallbackMutations)
{
    auto* owner = _doc->addObject<App::FeatureTest>("CallbackOwner");
    auto* target = _doc->addObject<App::FeatureTest>("CallbackTarget");
    auto* unrelated = _doc->addObject<App::FeatureTest>("CallbackUnrelated");
    auto* removable = _doc->addObject<App::FeatureTest>("CallbackRemovable");
    ASSERT_NE(owner, nullptr);
    ASSERT_NE(target, nullptr);
    ASSERT_NE(unrelated, nullptr);
    ASSERT_NE(removable, nullptr);
    auto* outer = dynamic_cast<App::PropertyLink*>(
        owner->addDynamicProperty("App::PropertyLink", "Outer"));
    auto* inner = dynamic_cast<App::PropertyLink*>(
        owner->addDynamicProperty("App::PropertyLink", "Inner"));
    ASSERT_NE(outer, nullptr);
    ASSERT_NE(inner, nullptr);
    ASSERT_NE(unrelated->addDynamicProperty("App::PropertyLink", "Disposable"), nullptr);

    int calls = 0;
    auto connection = owner->signalBeforeChange.connect(
        [&](const App::DocumentObject&, const App::Property& property) {
            if (&property != outer) {
                return;
            }
            ++calls;
            inner->setValue(target);
            unrelated->Label.setValue("Changed in callback");
            EXPECT_TRUE(unrelated->removeDynamicProperty("Disposable"));
            _doc->removeObject("CallbackRemovable");
        });
    outer->setValue(target);
    connection.disconnect();
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(outer->getValue(), target);
    EXPECT_EQ(inner->getValue(), target);
    EXPECT_STREQ(unrelated->Label.getValue(), "Changed in callback");
    EXPECT_EQ(_doc->getObject("CallbackRemovable"), nullptr);
    const std::vector<App::DocumentObject*> backlinks {owner, owner};
    EXPECT_EQ(target->getInList(), backlinks);
}

TEST_F(PropertyLinksReferenceRegistryTest, CompoundSetterRetainsRootAdmissionAcrossChildNotifications)
{
    auto* owner = _doc->addObject<App::FeatureTest>("CompoundOwner");
    auto* target = _doc->addObject<App::FeatureTest>("CompoundTarget");
    auto* other = _doc->addObject<App::FeatureTest>("CompoundOther");
    ASSERT_NE(owner, nullptr);
    ASSERT_NE(target, nullptr);
    ASSERT_NE(other, nullptr);
    auto* outer = dynamic_cast<App::PropertyXLinkSubList*>(
        owner->addDynamicProperty("App::PropertyXLinkSubList", "Compound"));
    auto* inner = dynamic_cast<App::PropertyLink*>(
        owner->addDynamicProperty("App::PropertyLink", "Nested"));
    ASSERT_NE(outer, nullptr);
    ASSERT_NE(inner, nullptr);

    int calls = 0;
    auto connection = owner->signalBeforeChange.connect(
        [&](const App::DocumentObject&, const App::Property& property) {
            if (&property != outer) {
                return;
            }
            ++calls;
            EXPECT_TRUE(App::Internal::PropertyLinkSetterScope::contains(outer));
            EXPECT_TRUE(App::Internal::PropertyLinkSetterScope::owns(owner));
            inner->setValue(other);
            EXPECT_TRUE(App::Internal::PropertyLinkSetterScope::contains(outer));
        });
    outer->setValues(std::map<App::DocumentObject*, std::vector<std::string>> {
        {target, {"Face1"}}});
    connection.disconnect();
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(inner->getValue(), other);
    EXPECT_EQ(outer->getValues(), std::vector<App::DocumentObject*> {target});
    EXPECT_EQ(outer->getSubValues(target), std::vector<std::string> {"Face1"});
    EXPECT_FALSE(App::Internal::PropertyLinkSetterScope::contains(outer));
    EXPECT_FALSE(App::Internal::PropertyLinkSetterScope::owns(owner));

    std::unique_ptr<App::Property> copy(outer->Copy());
    outer->setValues(std::map<App::DocumentObject*, std::vector<std::string>> {});
    outer->Paste(*copy);
    EXPECT_EQ(outer->getValues(), std::vector<App::DocumentObject*> {target});
    EXPECT_EQ(outer->getSubValues(target), std::vector<std::string> {"Face1"});
}

TEST_F(PropertyLinksReferenceRegistryTest, CompoundLinkEditUndoRedoPreservesOtherBacklinks)
{
    auto* owner = _doc->addObject<App::FeatureTest>("CompoundReplayOwner");
    auto* survivor = _doc->addObject<App::FeatureTest>("CompoundReplaySurvivor");
    auto* target = _doc->addObject<App::FeatureTest>("CompoundReplayTarget");
    ASSERT_NE(owner, nullptr);
    ASSERT_NE(survivor, nullptr);
    ASSERT_NE(target, nullptr);
    auto* links = dynamic_cast<App::PropertyXLinkSubList*>(
        owner->addDynamicProperty("App::PropertyXLinkSubList", "CompoundReplay"));
    auto* kept = dynamic_cast<App::PropertyLink*>(
        survivor->addDynamicProperty("App::PropertyLink", "KeptReplay"));
    ASSERT_NE(links, nullptr);
    ASSERT_NE(kept, nullptr);
    kept->setValue(target);
    links->setValues(std::map<App::DocumentObject*, std::vector<std::string>> {
        {target, {"Face1", "Face2"}}});
    const auto initialInList = target->getInList();
    const auto initialProperties = target->getInListProp();
    ASSERT_EQ(initialInList.size(), 2);
    ASSERT_EQ(initialProperties.size(), 2);
    _doc->clearUndos();
    ASSERT_NE(_doc->openTransaction("Clear compound link"), 0);
    links->setValues(std::map<App::DocumentObject*, std::vector<std::string>> {});
    _doc->commitTransaction();
    EXPECT_EQ(target->getInList(), (std::vector<App::DocumentObject*> {survivor}));
    ASSERT_TRUE(_doc->undo());
    EXPECT_EQ(links->getValues(), (std::vector<App::DocumentObject*> {target}));
    EXPECT_EQ(links->getSubValues(target), (std::vector<std::string> {"Face1", "Face2"}));
    EXPECT_EQ(target->getInList(), initialInList);
    EXPECT_EQ(target->getInListProp(), initialProperties);
    ASSERT_TRUE(_doc->redo());
    EXPECT_TRUE(links->getValues().empty());
    EXPECT_EQ(target->getInList(), (std::vector<App::DocumentObject*> {survivor}));
    ASSERT_EQ(target->getInListProp().size(), 1);
    EXPECT_EQ(target->getInListProp().front(), initialProperties.front());
}

TEST_F(PropertyLinksReferenceRegistryTest, BacklinkTagsPreserveInterleavedOwnerOrder)
{
    auto* target = _doc->addObject<App::FeatureTest>("TaggedTarget");
    ASSERT_NE(target, nullptr);
    App::PropertyLink firstProperty;
    App::PropertyLink laterProperty;
    target->_addBackLinkPair(_ownerA, firstProperty, "Link");
    target->_addBackLink(_ownerB);
    target->_addBackLinkProp("Link", _ownerB);
    target->_addBackLinkPair(_ownerA, laterProperty, "Link");
    target->_addBackLink(_ownerA);
    target->_addBackLinkProp("Link", _ownerA);

    const auto expectOrder = [&](const std::vector<App::DocumentObject*>& expected) {
        EXPECT_EQ(target->getInList(), expected);
        std::vector<App::DocumentObject*> propertyOwners;
        for (const auto& edge : target->getInListProp()) {
            propertyOwners.push_back(edge.fromObj);
        }
        EXPECT_EQ(propertyOwners, expected);
    };
    expectOrder({_ownerA, _ownerB, _ownerA, _ownerA});

    target->_removeBackLink(_ownerA);
    target->_removeBackLinkProp("Link", _ownerA);
    expectOrder({_ownerA, _ownerB, _ownerA});

    EXPECT_TRUE(App::DocumentObject::_retireBackLinkPair(laterProperty));
    EXPECT_FALSE(App::DocumentObject::_retireBackLinkPair(laterProperty));
    expectOrder({_ownerA, _ownerB});

    EXPECT_TRUE(App::DocumentObject::_retireBackLinkPair(firstProperty));
    expectOrder({_ownerB});
    target->_removeBackLink(_ownerB);
    target->_removeBackLinkProp("Link", _ownerB);
    expectOrder({});
}

TEST_F(PropertyLinksReferenceRegistryTest, RemovingACompoundPropertyPreservesEarlierBacklinks)
{
    auto* target = _doc->addObject<App::FeatureTest>("CompoundRetirementTarget");
    ASSERT_NE(target, nullptr);
    auto* first = dynamic_cast<App::PropertyLink*>(
        _ownerA->addDynamicProperty("App::PropertyLink", "FirstTarget"));
    auto* other = dynamic_cast<App::PropertyLink*>(
        _ownerB->addDynamicProperty("App::PropertyLink", "OtherTarget"));
    auto* compound = dynamic_cast<App::PropertyXLinkList*>(
        _ownerA->addDynamicProperty("App::PropertyXLinkList", "LaterTargets"));
    ASSERT_NE(first, nullptr);
    ASSERT_NE(other, nullptr);
    ASSERT_NE(compound, nullptr);
    first->setValue(target);
    other->setValue(target);
    compound->append(target);
    compound->append(target);
    EXPECT_EQ(target->getInList(), (std::vector<App::DocumentObject*> {
                                      _ownerA, _ownerB, _ownerA, _ownerA}));

    const std::vector<App::DocumentObject*> survivors {_ownerA, _ownerB};
    const std::vector<App::DepEdge> survivorEdges {
        {_ownerA, "FirstTarget", target, ""}, {_ownerB, "OtherTarget", target, ""}};
    _doc->clearUndos();
    ASSERT_NE(_doc->openTransaction("Remove compound links"), 0);
    ASSERT_TRUE(_ownerA->removeDynamicProperty("LaterTargets"));
    _doc->commitTransaction();
    _ownerC->Integer.setValue(42);
    EXPECT_EQ(target->getInList(), survivors);
    EXPECT_EQ(target->getInListProp(), survivorEdges);

    ASSERT_TRUE(_doc->undo());
    auto* restored = dynamic_cast<App::PropertyXLinkList*>(_ownerA->getPropertyByName("LaterTargets"));
    ASSERT_NE(restored, nullptr);
    EXPECT_EQ(restored->getValues(), (std::vector<App::DocumentObject*> {target, target}));
    EXPECT_EQ(target->getInList(), (std::vector<App::DocumentObject*> {
                                      _ownerA, _ownerB, _ownerA, _ownerA}));
    ASSERT_TRUE(_doc->redo());
    EXPECT_EQ(_ownerA->getDynamicPropertyByName("LaterTargets"), nullptr);
    ASSERT_NE(_doc->executionLane(), nullptr);
    // Redo queues the property on the document lane's cleaner.
    _doc->executionLane()->dispatchToOwner([&] { _ownerC->Integer.setValue(43); });
    EXPECT_EQ(target->getInList(), survivors);
    EXPECT_EQ(target->getInListProp(), survivorEdges);
}

TEST_F(PropertyLinksReferenceRegistryTest, UndoRestoresCompoundChildrenWithSeparateBacklinks)
{
    auto* owner = _doc->addObject<App::FeatureTest>("CompoundOwnerReplay");
    auto* survivor = _doc->addObject<App::FeatureTest>("CompoundOwnerSurvivor");
    auto* target = _doc->addObject<App::FeatureTest>("CompoundOwnerTarget");
    ASSERT_NE(owner, nullptr);
    ASSERT_NE(survivor, nullptr);
    ASSERT_NE(target, nullptr);
    auto* links = dynamic_cast<App::PropertyXLinkList*>(
        owner->addDynamicProperty("App::PropertyXLinkList", "ReplayChildren"));
    auto* kept = dynamic_cast<App::PropertyLink*>(
        survivor->addDynamicProperty("App::PropertyLink", "Kept"));
    ASSERT_NE(links, nullptr);
    ASSERT_NE(kept, nullptr);
    kept->setValue(target);
    links->append(target);
    links->append(target);

    const auto expectBacklinks = [&](const std::vector<App::DocumentObject*>& expected) {
        EXPECT_EQ(target->getInList(), expected);
        std::vector<App::DocumentObject*> propertyOwners;
        for (const auto& edge : target->getInListProp()) {
            propertyOwners.push_back(edge.fromObj);
        }
        EXPECT_EQ(propertyOwners, expected);
    };
    expectBacklinks({survivor, owner, owner});
    _doc->clearUndos();
    ASSERT_NE(_doc->openTransaction("Remove compound owner"), 0);
    _doc->removeObject("CompoundOwnerReplay");
    _doc->commitTransaction();
    expectBacklinks({survivor});
    ASSERT_TRUE(_doc->undo());
    ASSERT_EQ(_doc->getObject("CompoundOwnerReplay"), owner);
    expectBacklinks({survivor, owner, owner});
    ASSERT_TRUE(_doc->redo());
    expectBacklinks({survivor});
    ASSERT_TRUE(_doc->undo());
    ASSERT_EQ(_doc->getObject("CompoundOwnerReplay"), owner);
    auto* restored = dynamic_cast<App::PropertyXLinkList*>(owner->getPropertyByName("ReplayChildren"));
    ASSERT_NE(restored, nullptr);
    restored->removeIndices(0, 1);
    expectBacklinks({survivor, owner});
}

TEST_F(PropertyLinksReferenceRegistryTest, ChangingACompoundTargetRetiresOnlyItsOldBacklink)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    ForeignDocument source("first_compound_target");
    ForeignDocument replacement("second_compound_target");
    ASSERT_NE(source.document, nullptr);
    ASSERT_NE(replacement.document, nullptr);
    auto* first = source.document->addObject<App::FeatureTest>("FirstTarget");
    auto* second = replacement.document->addObject<App::FeatureTest>("SecondTarget");
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    const auto firstPath = directory.filePath(QStringLiteral("first.FCStd")).toStdString();
    const auto secondPath = directory.filePath(QStringLiteral("second.FCStd")).toStdString();
    ASSERT_TRUE(source.document->saveAs(firstPath.c_str()));
    ASSERT_TRUE(replacement.document->saveAs(secondPath.c_str()));
    _doc->FileName.setValue(directory.filePath(QStringLiteral("owner.FCStd")).toStdString());

    auto* links = dynamic_cast<App::PropertyXLinkList*>(
        _ownerA->addDynamicProperty("App::PropertyXLinkList", "ChangingTargets"));
    auto* kept = dynamic_cast<App::PropertyXLink*>(
        _ownerA->addDynamicProperty("App::PropertyXLink", "KeptTarget"));
    ASSERT_NE(links, nullptr);
    ASSERT_NE(kept, nullptr);
    kept->setValue(first);
    links->appendPair(first, nullptr);

    links->set1Value(0, second, {"Face1"});
    EXPECT_EQ(kept->getValue(), first);
    EXPECT_EQ(links->getSubValues(second), (std::vector<std::string> {"Face1"}));
    EXPECT_EQ(first->getInList(), (std::vector<App::DocumentObject*> {_ownerA}));
    ASSERT_EQ(first->getInListProp().size(), 1U);
    EXPECT_EQ(first->getInListProp().front().fromProp, "KeptTarget");
    EXPECT_EQ(second->getInList(), (std::vector<App::DocumentObject*> {_ownerA}));

    links->set1Value(0, _ownerC);
    EXPECT_TRUE(second->getInList().empty());
    EXPECT_TRUE(second->getInListProp().empty());
    EXPECT_EQ(_ownerC->getInList(), (std::vector<App::DocumentObject*> {_ownerA}));
}

TEST_F(PropertyLinksReferenceRegistryTest, UnresolvedXLinkNameWithdrawsOnlyVisibleBacklinks)
{
    auto* target = _doc->addObject<App::FeatureTest>("NamedTarget");
    ASSERT_NE(target, nullptr);
    auto* visible = dynamic_cast<App::PropertyXLink*>(
        _ownerA->addDynamicProperty("App::PropertyXLink", "VisibleExternal"));
    auto* hidden = dynamic_cast<App::PropertyXLink*>(
        _ownerA->addDynamicProperty("App::PropertyXLink", "HiddenExternal"));
    ASSERT_NE(visible, nullptr);
    ASSERT_NE(hidden, nullptr);
    hidden->setScope(App::LinkScope::Hidden);
    visible->setValue(target, "Face1");
    hidden->setValue(target, "Face2");
    const auto visibleEdges = target->getInListProp();
    ASSERT_EQ(visibleEdges.size(), 1U);
    ASSERT_EQ(target->getInList(), std::vector<App::DocumentObject*> {_ownerA});

    hidden->setValue(std::string(), std::string("MissingHidden"), {"Face2"});
    EXPECT_EQ(hidden->getValue(), nullptr);
    EXPECT_STREQ(hidden->getObjectName(), "MissingHidden");
    EXPECT_EQ(target->getInList(), std::vector<App::DocumentObject*> {_ownerA});
    EXPECT_EQ(target->getInListProp(), visibleEdges);

    visible->setValue(std::string(), std::string("MissingVisible"), {"Face1"});
    EXPECT_EQ(visible->getValue(), nullptr);
    EXPECT_STREQ(visible->getObjectName(), "MissingVisible");
    EXPECT_TRUE(target->getInList().empty());
    EXPECT_TRUE(target->getInListProp().empty());

    visible->setValue(std::string(), std::string("NamedTarget"), {"Face3"});
    EXPECT_EQ(visible->getValue(), target);
    EXPECT_STREQ(visible->getSubName(), "Face3");
    EXPECT_EQ(target->getInList(), std::vector<App::DocumentObject*> {_ownerA});
    EXPECT_EQ(target->getInListProp(), visibleEdges);
}

TEST_F(PropertyLinksReferenceRegistryTest, NamedExternalRebindingAndCompoundEnumeration)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    ForeignDocument source("named_external_source");
    ASSERT_NE(source.document, nullptr);
    auto* foreign = source.document->addObject<App::FeatureTest>("ForeignTarget");
    auto* local = _doc->addObject<App::FeatureTest>("LocalTarget");
    ASSERT_NE(foreign, nullptr);
    ASSERT_NE(local, nullptr);
    const auto path = directory.filePath(QStringLiteral("source.FCStd")).toStdString();
    ASSERT_TRUE(source.document->saveAs(path.c_str()));
    _doc->FileName.setValue(directory.filePath(QStringLiteral("owner.FCStd")).toStdString());
    auto* link = dynamic_cast<App::PropertyXLink*>(
        _ownerA->addDynamicProperty("App::PropertyXLink", "NamedLink"));
    auto* compound = dynamic_cast<App::PropertyXLinkList*>(
        _ownerA->addDynamicProperty("App::PropertyXLinkList", "NamedList"));
    ASSERT_NE(link, nullptr);
    ASSERT_NE(compound, nullptr);

    link->setValue(std::string {}, std::string {"LocalTarget"}, std::vector<std::string> {});
    ASSERT_EQ(link->getValue(), local);
    EXPECT_EQ(local->getInList(), (std::vector<App::DocumentObject*> {_ownerA}));
    link->setValue(std::string {path}, std::string {"ForeignTarget"},
                   std::vector<std::string> {"Face1"});
    ASSERT_EQ(link->getValue(), foreign);
    EXPECT_STREQ(link->getSubName(), "Face1");
    EXPECT_TRUE(local->getInList().empty());
    EXPECT_EQ(foreign->getInList(), (std::vector<App::DocumentObject*> {_ownerA}));
    compound->append(foreign);
    compound->append(nullptr);
    compound->append(local);
    std::vector<App::DocumentObject*> objects;
    compound->getLinks(objects);
    EXPECT_EQ(objects, (std::vector<App::DocumentObject*> {foreign, local}));
    std::vector<std::string> subs;
    objects.clear();
    compound->getLinks(objects, false, &subs);
    EXPECT_EQ(objects, (std::vector<App::DocumentObject*> {foreign, local}));
    EXPECT_EQ(subs, (std::vector<std::string> {"", ""}));
    auto* hidden = dynamic_cast<App::PropertyXLinkList*>(
        _ownerA->addDynamicProperty("App::PropertyXLinkList", "HiddenList"));
    ASSERT_NE(hidden, nullptr);
    hidden->setScope(App::LinkScope::Hidden);
    hidden->append(foreign);
    hidden->append(local);
    objects.clear();
    hidden->getLinks(objects);
    EXPECT_TRUE(objects.empty());
    hidden->getLinks(objects, true);
    EXPECT_EQ(objects, (std::vector<App::DocumentObject*> {foreign, local}));
    link->setValue(std::string {}, std::string {}, std::vector<std::string> {});
    EXPECT_EQ(link->getValue(), nullptr);
    EXPECT_EQ(foreign->getInList(), (std::vector<App::DocumentObject*> {_ownerA, _ownerA}));
}

TEST_F(PropertyLinksReferenceRegistryTest, DirectLinkSetterExcludesOwnerDocumentClose)
{
    auto* owner = _doc->addObject<App::FeatureTest>("CloseOwner");
    auto* target = _doc->addObject<App::FeatureTest>("CloseTarget");
    ASSERT_NE(owner, nullptr);
    ASSERT_NE(target, nullptr);
    auto* link = dynamic_cast<App::PropertyLink*>(
        owner->addDynamicProperty("App::PropertyLink", "CloseLink"));
    ASSERT_NE(link, nullptr);
    const auto otherName = App::GetApplication().getUniqueDocumentName("link_other");
    ASSERT_NE(App::GetApplication().newDocument(otherName.c_str(), "testUser"), nullptr);

    int calls = 0;
    auto connection = owner->signalBeforeChange.connect(
        [&](const App::DocumentObject&, const App::Property& property) {
            if (&property != link) {
                return;
            }
            ++calls;
            EXPECT_FALSE(App::GetApplication().closeDocument(_docName.c_str()));
            EXPECT_TRUE(App::GetApplication().closeDocument(otherName.c_str()));
        });
    link->setValue(target);
    connection.disconnect();
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(link->getValue(), target);
    EXPECT_EQ(_doc->getObject("CloseOwner"), owner);
    EXPECT_TRUE(App::GetApplication().closeDocument(_docName.c_str()));
}

TEST_F(PropertyLinksReferenceRegistryTest, RemovingXLinkContainerPropertyRetiresForeignInList)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    ForeignDocument foreign("xlink_container_foreign");
    ASSERT_NE(foreign.document, nullptr);
    auto* target = foreign.document->addObject<App::FeatureTest>("Target");
    ASSERT_NE(target, nullptr);
    const auto sourcePath = directory.filePath(QStringLiteral("source.FCStd")).toStdString();
    ASSERT_TRUE(foreign.document->saveAs(sourcePath.c_str()));
    _doc->FileName.setValue(directory.filePath(QStringLiteral("owner.FCStd")).toStdString());

    auto* property = new XLinkContainerProbe;
    property->setContainer(_ownerA);
    property->addExternalLink(target);
    ASSERT_EQ(target->getInList(), (std::vector<App::DocumentObject*> {_ownerA}));
    ASSERT_EQ(target->getInListProp().size(), 1U);

    CleanerCallbackContainer callbackContainer;
    std::vector<std::unique_ptr<unsigned char[]>> poison;
    callbackContainer.callback = [&] {
        App::Property::destroy(property);
        _doc->removeObject(_ownerA->getNameInDocument());
        for (int index = 0; index < 64; ++index) {
            auto block = std::make_unique<unsigned char[]>(sizeof(App::FeatureTest));
            std::memset(block.get(), 0xAB, sizeof(App::FeatureTest));
            poison.push_back(std::move(block));
        }
    };

    App::PropertyInteger driver;
    driver.setContainer(&callbackContainer);
    driver.setValue(1);

    EXPECT_EQ(_doc->getObject("OwnerA"), nullptr);
    EXPECT_TRUE(target->getInList().empty());
    EXPECT_TRUE(target->getInListProp().empty());
}

TEST_F(PropertyLinksReferenceRegistryTest, RestoreMappedSubListAfterMissingObjectKeepsMappingIndex)
{
    auto* target = _doc->addObject("App::GeoFeature", "RestoreMappedTarget");
    ASSERT_NE(target, nullptr);
    std::stringstream data;
    data << "<Property name='LinkSubList' type='App::PropertyLinkSubList'>"
            "<LinkSubList count='2'>"
            "<Link obj='Missing' sub='Edge0'/>"
            "<Link obj='RestoreMappedTarget' sub='Edge1' mapped='1'/>"
            "</LinkSubList>"
            "</Property>";
    Base::XMLReader reader("Document.xml", data);
    _ownerA->LinkSubList.Restore(reader);

    ASSERT_EQ(_ownerA->LinkSubList.getSize(), 1);
    ASSERT_TRUE(_ownerA->LinkSubList.referenceChanged());
    _ownerA->LinkSubList.updateElementReference(target, true);
    EXPECT_TRUE(_ownerA->LinkSubList.referenceChanged());
}

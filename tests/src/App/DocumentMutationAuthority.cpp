// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>

#include <App/Application.h>
#include <App/CollaborativeOperationRegistry.h>
#include <App/Document.h>
#include <App/DocumentCollaborationService.h>
#include <App/DocumentExecutionLane.h>
#include <App/DocumentObject.h>
#include <App/DocumentObjectGroup.h>
#include <App/DocumentWouldBlock.h>
#include <App/FeatureTest.h>
#include <App/MainThreadSignal.h>
#include <App/MutationClassification.h>
#include <App/ObjectIdentifier.h>
#include <App/PropertyFile.h>
#include <App/PropertyLinks.h>
#include <App/PropertyStandard.h>
#include <App/PropertyUnits.h>
#include <App/RecoveryAdmission.h>
#include <App/private/CollaborativeOperationRegistryInternal.h>
#include <App/private/MainThreadSignalTestHooks.h>
#include <App/private/RecomputeBacklinkTarget.h>
#include <Base/Exception.h>
#include <Base/Interpreter.h>
#include <Base/Tools.h>
#include <src/App/InitApplication.h>
#include <src/TimeScale.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>

namespace App
{
namespace
{

class CollaborationAuthorityRemovalTest: public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        tests::initApplication();
    }

    void SetUp() override
    {
        static unsigned int sequence = 0;
        _name = "CollaborationAuthorityRemoval" + std::to_string(++sequence);
        _document = GetApplication().newDocument(_name.c_str());
        ASSERT_NE(_document, nullptr);
    }

    void TearDown() override
    {
        if (GetApplication().getDocument(_name.c_str())) {
            GetApplication().closeDocument(_name.c_str());
        }
    }

    Document& document() const
    {
        return *_document;
    }

private:
    std::string _name;
    Document* _document {nullptr};
};

TEST_F(CollaborationAuthorityRemovalTest, ordinaryDocumentOperationsNeedNoExternalCapability)
{
    auto* object = document().addObject("App::FeatureTest", "Feature");
    ASSERT_NE(object, nullptr);

    EXPECT_NO_THROW(object->Label.setValue("Changed without an external capability"));
    EXPECT_NO_THROW(document().openTransaction("ordinary edit"));
    EXPECT_NO_THROW(object->Label.setValue("Transactional edit"));
    EXPECT_NO_THROW(document().commitTransaction());
    EXPECT_NO_THROW(document().recompute());
    EXPECT_NO_THROW(document().removeObject(object->getNameInDocument()));
}

TEST_F(CollaborationAuthorityRemovalTest, failedUnsavedExternalLinkReleasesSetterAdmission)
{
    auto* owner = document().addObject<DocumentObject>("Owner");
    auto* localTarget = document().addObject<DocumentObject>("LocalTarget");
    ASSERT_NE(owner, nullptr);
    ASSERT_NE(localTarget, nullptr);
    auto* link = dynamic_cast<PropertyXLink*>(
        owner->addDynamicProperty("App::PropertyXLink", "Target"));
    ASSERT_NE(link, nullptr);

    const auto foreignName = GetApplication().getUniqueDocumentName("UnsavedLinkTarget");
    auto* foreign = GetApplication().newDocument(foreignName.c_str());
    ASSERT_NE(foreign, nullptr);
    Base::ScopeGuard closeForeign([&] { GetApplication().closeDocument(foreignName.c_str()); });
    auto* foreignTarget = foreign->addObject<DocumentObject>("Target");
    ASSERT_NE(foreignTarget, nullptr);
    EXPECT_THROW(link->setValue(foreignTarget), Base::RuntimeError);

    EXPECT_NO_THROW(link->setValue(localTarget));
    EXPECT_EQ(link->getValue(), localTarget);
    EXPECT_NO_THROW({
        beginAtomicPresentationMutationTarget(document());
        endAtomicPresentationMutationTarget(document());
    });
}

TEST_F(CollaborationAuthorityRemovalTest, failedIncludedFileRenameReleasesSetterAdmission)
{
    auto* owner = document().addObject<DocumentObject>("Owner");
    ASSERT_NE(owner, nullptr);
    auto* file = dynamic_cast<PropertyFileIncluded*>(
        owner->addDynamicProperty("App::PropertyFileIncluded", "File"));
    ASSERT_NE(file, nullptr);

    const auto source = std::filesystem::path(document().TransientDir.getValue()) / "Source.txt";
    {
        std::ofstream output(source);
        output << "ordinary included file";
        ASSERT_TRUE(output.good());
    }

    // The destination parent directory does not exist.
    EXPECT_THROW(file->setValue(source.string().c_str(), "MissingDirectory/Embedded.txt"),
                 Base::FileSystemError);
    ASSERT_TRUE(std::filesystem::is_regular_file(source));
    EXPECT_NO_THROW(file->setValue(source.string().c_str(), "Embedded.txt"));
    EXPECT_TRUE(std::filesystem::is_regular_file(file->getValue()));
    EXPECT_NO_THROW({
        beginAtomicPresentationMutationTarget(document());
        endAtomicPresentationMutationTarget(document());
    });
}

TEST_F(CollaborationAuthorityRemovalTest, ordinaryIntegerSetAndMaterialSettersPreserveValues)
{
    auto* object = document().addObject<DocumentObject>("Properties");
    ASSERT_NE(object, nullptr);
    auto* numbers = dynamic_cast<PropertyIntegerSet*>(
        object->addDynamicProperty("App::PropertyIntegerSet", "Numbers"));
    auto* material = dynamic_cast<PropertyMaterial*>(
        object->addDynamicProperty("App::PropertyMaterial", "Material"));
    auto* materials = dynamic_cast<PropertyMaterialList*>(
        object->addDynamicProperty("App::PropertyMaterialList", "Materials"));
    ASSERT_NE(numbers, nullptr);
    ASSERT_NE(material, nullptr);
    ASSERT_NE(materials, nullptr);

    numbers->addValue(7);
    numbers->addValue(3);
    numbers->addValue(7);
    EXPECT_EQ(numbers->getValues(), (std::set<long>{3, 7}));
    numbers->setValue(9);
    EXPECT_EQ(numbers->getValues(), (std::set<long>{9}));

    const Base::Color color(0.25F, 0.5F, 0.75F, 1.0F);
    const uint32_t packed = 0x336699ff;
    Base::Color packedColor;
    packedColor.setPackedValue(packed);
#define CHECK_MATERIAL_COLOR(Name) \
    material->set##Name##Color(color); \
    EXPECT_EQ(material->get##Name##Color().getPackedValue(), color.getPackedValue()); \
    material->set##Name##Color(0.25F, 0.5F, 0.75F, 1.0F); \
    EXPECT_EQ(material->get##Name##Color().getPackedValue(), color.getPackedValue()); \
    material->set##Name##Color(packed); \
    EXPECT_EQ(material->get##Name##Color().getPackedValue(), packedColor.getPackedValue())
    CHECK_MATERIAL_COLOR(Ambient);
    CHECK_MATERIAL_COLOR(Diffuse);
    CHECK_MATERIAL_COLOR(Specular);
    CHECK_MATERIAL_COLOR(Emissive);
#undef CHECK_MATERIAL_COLOR
    material->setShininess(0.4F);
    material->setTransparency(0.3F);
    EXPECT_FLOAT_EQ(material->getShininess(), 0.4F);
    EXPECT_FLOAT_EQ(material->getTransparency(), 0.3F);

    materials->setValues({});
    EXPECT_EQ(materials->getSize(), 1);
    materials->setValue(0, material->getValue());
    EXPECT_FLOAT_EQ(materials->getTransparency(0), 0.3F);
#define CHECK_MATERIAL_LIST_COLOR(Name) \
    materials->set##Name##Color(color); \
    EXPECT_EQ(materials->get##Name##Color(0).getPackedValue(), color.getPackedValue()); \
    materials->set##Name##Color(0.25F, 0.5F, 0.75F, 1.0F); \
    EXPECT_EQ(materials->get##Name##Color(0).getPackedValue(), color.getPackedValue()); \
    materials->set##Name##Color(packed); \
    EXPECT_EQ(materials->get##Name##Color(0).getPackedValue(), packedColor.getPackedValue()); \
    materials->set##Name##Color(0, color); \
    EXPECT_EQ(materials->get##Name##Color(0).getPackedValue(), color.getPackedValue()); \
    materials->set##Name##Color(0, 0.25F, 0.5F, 0.75F, 1.0F); \
    EXPECT_EQ(materials->get##Name##Color(0).getPackedValue(), color.getPackedValue()); \
    materials->set##Name##Color(0, packed); \
    EXPECT_EQ(materials->get##Name##Color(0).getPackedValue(), packedColor.getPackedValue())
    CHECK_MATERIAL_LIST_COLOR(Ambient);
    CHECK_MATERIAL_LIST_COLOR(Diffuse);
    CHECK_MATERIAL_LIST_COLOR(Specular);
    CHECK_MATERIAL_LIST_COLOR(Emissive);
#undef CHECK_MATERIAL_LIST_COLOR
    materials->setShininess(0.6F);
    EXPECT_FLOAT_EQ(materials->getShininess(0), 0.6F);
    materials->setShininess(0, 0.7F);
    EXPECT_FLOAT_EQ(materials->getShininess(0), 0.7F);
    materials->setTransparency(0.2F);
    EXPECT_FLOAT_EQ(materials->getTransparency(0), 0.2F);
    materials->setTransparency(0, 0.8F);
    EXPECT_FLOAT_EQ(materials->getTransparency(0), 0.8F);
    EXPECT_NO_THROW({
        beginAtomicPresentationMutationTarget(document());
        endAtomicPresentationMutationTarget(document());
    });
}

TEST_F(CollaborationAuthorityRemovalTest, ordinaryPathAndMapMutationsPreserveValues)
{
    auto* object = document().addObject<DocumentObject>("Properties");
    ASSERT_NE(object, nullptr);
    auto* path = dynamic_cast<PropertyPath*>(
        object->addDynamicProperty("App::PropertyPath", "Path"));
    auto* map = dynamic_cast<PropertyMap*>(
        object->addDynamicProperty("App::PropertyMap", "Entries"));
    auto* first = dynamic_cast<PropertyIntegerSet*>(
        object->addDynamicProperty("App::PropertyIntegerSet", "First"));
    auto* second = dynamic_cast<PropertyIntegerSet*>(
        object->addDynamicProperty("App::PropertyIntegerSet", "Second"));
    ASSERT_NE(path, nullptr);
    ASSERT_NE(map, nullptr);
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);

    const std::filesystem::path expectedPath("directory/example.txt");
    path->setValue(expectedPath);
    EXPECT_EQ(path->getValue(), expectedPath);
    map->setValue(std::map<std::string, std::string>{{"one", "1"}, {"two", "2"}});
    map->setValue(std::string("one"), std::string("updated"));
    EXPECT_EQ(map->getValue("one"), "updated");
    EXPECT_TRUE(map->deleteValue("two"));
    EXPECT_FALSE(map->deleteValue("missing"));
    EXPECT_EQ(map->getSize(), 1);
    first->setValues({2, 4});
    second->Paste(*first);
    EXPECT_EQ(second->getValues(), (std::set<long>{2, 4}));
    EXPECT_NO_THROW({
        beginAtomicPresentationMutationTarget(document());
        endAtomicPresentationMutationTarget(document());
    });
}

TEST_F(CollaborationAuthorityRemovalTest, atomicPresentationStillRejectsCrossDocumentMutation)
{
    const std::string otherName = "CollaborationAuthorityRemovalOther";
    if (GetApplication().getDocument(otherName.c_str())) {
        GetApplication().closeDocument(otherName.c_str());
    }
    auto* other = GetApplication().newDocument(otherName.c_str());
    ASSERT_NE(other, nullptr);

    beginAtomicPresentationMutationTarget(document());
    EXPECT_NO_THROW(enforceAtomicPresentationMutationTarget(document()));
    try {
        enforceAtomicPresentationMutationTarget(*other);
        FAIL() << "cross-document mutation unexpectedly admitted";
    }
    catch (const Base::RuntimeError& error) {
        const std::string message = error.what();
        EXPECT_NE(message.find(document().getName()), std::string::npos);
        EXPECT_NE(message.find(other->getName()), std::string::npos);
    }
    endAtomicPresentationMutationTarget(document());

    EXPECT_NO_THROW(other->addObject("App::FeatureTest", "AfterAudit"));
    GetApplication().closeDocument(otherName.c_str());
}

TEST_F(CollaborationAuthorityRemovalTest, preparedLifecycleErrorNamesTargetAndRecoveryTool)
{
    beginAtomicPresentationMutationTarget(document());
    try {
        enforceCollaborationLifecycleMutationAllowed();
        FAIL() << "document lifecycle mutation unexpectedly admitted";
    }
    catch (const Base::RuntimeError& error) {
        const std::string message = error.what();
        EXPECT_NE(message.find(document().getName()), std::string::npos);
        EXPECT_NE(message.find("create_document"), std::string::npos);
    }
    endAtomicPresentationMutationTarget(document());
}

TEST_F(CollaborationAuthorityRemovalTest, atomicPresentationGuardAcceptsNullMutationFunnels)
{
    beginAtomicPresentationMutationTarget(document());
    EXPECT_NO_THROW(enforceAtomicPresentationMutationTarget(nullptr));
    endAtomicPresentationMutationTarget(document());
}

TEST_F(CollaborationAuthorityRemovalTest, atomicPresentationAdmissionActiveTracksAnyTarget)
{
    EXPECT_FALSE(atomicPresentationMutationAdmissionActive());

    beginAtomicPresentationMutationTarget(document());
    EXPECT_TRUE(atomicPresentationMutationAdmissionActive());
    // Admission is process-scoped: other threads must see it as well.
    bool activeOnWorker = false;
    std::thread worker([&] { activeOnWorker = atomicPresentationMutationAdmissionActive(); });
    worker.join();
    EXPECT_TRUE(activeOnWorker);

    beginAtomicPresentationMutationTarget(document());
    endAtomicPresentationMutationTarget(document());
    EXPECT_TRUE(atomicPresentationMutationAdmissionActive()) << "nested end released admission";

    endAtomicPresentationMutationTarget(document());
    EXPECT_FALSE(atomicPresentationMutationAdmissionActive());
}

TEST_F(CollaborationAuthorityRemovalTest,
       nestedLivePresentationRefreshKeepsAdmissionOutUntilOuterScopeEnds)
{
    const auto tryAdmission = [&] {
        beginAtomicPresentationMutationTarget(document());
        endAtomicPresentationMutationTarget(document());
    };

    {
        LivePresentationRefreshScope outer;
        ASSERT_TRUE(outer.acquired());
        EXPECT_FALSE(atomicPresentationMutationAdmissionActive());
        // Admission on the refresh thread must also refuse: a provider may
        // re-enter from its callback before the outer refresh has returned.
        EXPECT_THROW(tryAdmission(), Base::RuntimeError);
        {
            LivePresentationRefreshScope inner;
            ASSERT_TRUE(inner.acquired());
            EXPECT_THROW(tryAdmission(), Base::RuntimeError);
        }
        EXPECT_THROW(tryAdmission(), Base::RuntimeError)
            << "nested refresh teardown released the outer reservation";
    }
    EXPECT_NO_THROW(tryAdmission());
}

TEST_F(CollaborationAuthorityRemovalTest,
       livePresentationRefreshExceptionUnwindReleasesNestedReservations)
{
    bool outerAcquired = false;
    bool innerAcquired = false;
    EXPECT_THROW(
        [&] {
            LivePresentationRefreshScope outer;
            outerAcquired = outer.acquired();
            LivePresentationRefreshScope inner;
            innerAcquired = inner.acquired();
            throw Base::RuntimeError("presentation callback failed");
        }(),
        Base::RuntimeError);
    EXPECT_TRUE(outerAcquired);
    EXPECT_TRUE(innerAcquired);
    EXPECT_FALSE(atomicPresentationMutationAdmissionActive());
    EXPECT_NO_THROW({
        beginAtomicPresentationMutationTarget(document());
        endAtomicPresentationMutationTarget(document());
    });
    LivePresentationRefreshScope afterUnwind;
    EXPECT_TRUE(afterUnwind.acquired());
}

struct AdmissionContender
{
    explicit AdmissionContender(Document& document)
        : _thread([this, &document] {
            while (!_stop.load(std::memory_order_relaxed)) {
                try {
                    beginAtomicPresentationMutationTarget(document);
                    endAtomicPresentationMutationTarget(document);
                    _admitted.fetch_add(1, std::memory_order_relaxed);
                }
                catch (const LivePresentationRefreshInProgress&) {
                    _attempts.fetch_add(1, std::memory_order_relaxed);
                }
            }
        })
    {}

    ~AdmissionContender()
    {
        _stop.store(true, std::memory_order_relaxed);
        _thread.join();
    }

    void waitForContention() const
    {
        while (_attempts.load(std::memory_order_relaxed) < 10) {
            std::this_thread::yield();
        }
    }

    int admitted() const
    {
        return _admitted.load(std::memory_order_relaxed);
    }

    std::atomic<bool> _stop {false};
    std::atomic<int> _attempts {0};
    std::atomic<int> _admitted {0};
    std::thread _thread;
};

TEST_F(CollaborationAuthorityRemovalTest,
       nestedLivePresentationRefreshSucceedsUnderAdmissionMutexContention)
{
    {
        LivePresentationRefreshScope outer;
        ASSERT_TRUE(outer.acquired());
        AdmissionContender contender(document());
        contender.waitForContention();

        int nestedFailures = 0;
        for (int i = 0; i < 5000; ++i) {
            LivePresentationRefreshScope inner;
            if (!inner.acquired()) {
                ++nestedFailures;
            }
            else {
                LivePresentationRefreshScope deep;
                if (!deep.acquired()) {
                    ++nestedFailures;
                }
            }
        }
        EXPECT_EQ(nestedFailures, 0);
        EXPECT_EQ(contender.admitted(), 0);
    }

    EXPECT_NO_THROW({
        beginAtomicPresentationMutationTarget(document());
        endAtomicPresentationMutationTarget(document());
    });
}

TEST_F(CollaborationAuthorityRemovalTest,
       nestedLivePresentationRefreshInsideRecoveryAdmissionUnderContention)
{
    const auto verifyNestedScopes = [&] {
        AdmissionContender contender(document());
        contender.waitForContention();
        int nestedFailures = 0;
        for (int i = 0; i < 5000; ++i) {
            LivePresentationRefreshScope inner;
            if (!inner.acquired()) {
                ++nestedFailures;
            }
        }
        EXPECT_EQ(nestedFailures, 0);
        EXPECT_EQ(contender.admitted(), 0);
    };

    {
        RecoveryAdmission recovery;
        ASSERT_TRUE(recovery.tryAcquire());
        verifyNestedScopes();
    }

    std::atomic<bool> workerDone {false};
    std::thread worker([&] {
        RecoveryAdmission recovery;
        recovery.acquire();
        verifyNestedScopes();
        workerDone.store(true, std::memory_order_release);
    });
    worker.join();
    EXPECT_TRUE(workerDone.load(std::memory_order_acquire));

    EXPECT_NO_THROW({
        beginAtomicPresentationMutationTarget(document());
        endAtomicPresentationMutationTarget(document());
    });
}

TEST_F(CollaborationAuthorityRemovalTest,
       livePresentationRefreshCannotBypassReadOnlyMutationTarget)
{
    auto* object = document().addObject("App::FeatureTest", "RefreshReadOnlyTarget");
    ASSERT_NE(object, nullptr);
    const auto labelBefore = object->Label.getStrValue();

    beginCollaborationReadOnlyMutationTarget(document());
    {
        LivePresentationRefreshScope refresh;
        EXPECT_FALSE(refresh.acquired());
        EXPECT_TRUE(atomicPresentationMutationAdmissionActive());
        EXPECT_THROW(object->Label.setValue("Forbidden refresh write"), Base::RuntimeError);
        EXPECT_EQ(object->Label.getStrValue(), labelBefore);
    }
    EXPECT_TRUE(atomicPresentationMutationAdmissionActive());
    endCollaborationReadOnlyMutationTarget(document());

    EXPECT_NO_THROW(object->Label.setValue("Ordinary write after validation"));
    LivePresentationRefreshScope refresh;
    EXPECT_TRUE(refresh.acquired());
    EXPECT_NO_THROW(object->Label.setValue("Ordinary refresh write"));
    EXPECT_EQ(object->Label.getStrValue(), "Ordinary refresh write");
}

// Regression: closing a document on its lane thread marks every object Destroy
// in ~Document(); while another document held atomic presentation admission the
// guard threw from that destructor and std::terminate aborted TestArchGui.
TEST_F(CollaborationAuthorityRemovalTest, destroyStatusIgnoresForeignAtomicPresentation)
{
    const auto otherName = GetApplication().getUniqueDocumentName("DestroyStatusOther");
    auto* other = GetApplication().newDocument(otherName.c_str());
    ASSERT_NE(other, nullptr);
    auto* object = other->addObject("App::FeatureTest", "Doomed");
    ASSERT_NE(object, nullptr);

    beginAtomicPresentationMutationTarget(document());
    EXPECT_NO_THROW(object->setStatus(ObjectStatus::Destroy, true));
    // Other status changes on the foreign document stay guarded.
    EXPECT_THROW(object->setStatus(ObjectStatus::Error, true), Base::RuntimeError);
    endAtomicPresentationMutationTarget(document());

    object->setStatus(ObjectStatus::Destroy, false);
    GetApplication().closeDocument(otherName.c_str());
}

TEST_F(CollaborationAuthorityRemovalTest, runtimeLockerStatusBitsIgnoreForeignAtomicPresentation)
{
    auto* object = document().addObject("App::FeatureTest", "LockerTarget");
    ASSERT_NE(object, nullptr);
    const auto otherName = GetApplication().getUniqueDocumentName("RuntimeLockerOther");
    auto* other = GetApplication().newDocument(otherName.c_str());
    ASSERT_NE(other, nullptr);

    using PropertyStatusLocker = Base::ObjectStatusLocker<Property::Status, Property>;
    beginAtomicPresentationMutationTarget(*other);
    // An ObjectStatusLocker destructor that throws terminates the process.
    EXPECT_NO_THROW({
        PropertyStatusLocker locker(Property::User1, &object->Label);
        EXPECT_TRUE(object->Label.testStatus(Property::User1));
    });
    EXPECT_FALSE(object->Label.testStatus(Property::User1));
    // Persisted status bits stay guarded.
    EXPECT_THROW(object->Label.setStatus(Property::ReadOnly, true), Base::RuntimeError);
    EXPECT_FALSE(object->Label.testStatus(Property::ReadOnly));
    endAtomicPresentationMutationTarget(*other);

    GetApplication().closeDocument(otherName.c_str());
}

TEST_F(CollaborationAuthorityRemovalTest,
       concurrentSecondDocumentCannotAcquirePreparedMutationAdmission)
{
    const auto otherName =
        GetApplication().getUniqueDocumentName("ConcurrentAdmissionOther");
    auto* other = GetApplication().newDocument(otherName.c_str());
    ASSERT_NE(other, nullptr);

    bool rejected = false;
    beginAtomicPresentationMutationTarget(document());
    std::thread worker([&] {
        try {
            beginAtomicPresentationMutationTarget(*other);
            endAtomicPresentationMutationTarget(*other);
        }
        catch (const Base::Exception&) {
            rejected = true;
        }
    });
    worker.join();
    endAtomicPresentationMutationTarget(document());

    EXPECT_TRUE(rejected);
    EXPECT_NO_THROW(beginAtomicPresentationMutationTarget(*other));
    endAtomicPresentationMutationTarget(*other);
    GetApplication().closeDocument(otherName.c_str());
}

TEST_F(CollaborationAuthorityRemovalTest,
       deniedRevisionReservationCommitAndCancelReleaseForeignIndexImmediately)
{
    const auto otherName =
        GetApplication().getUniqueDocumentName("RevisionReservationOther");
    auto* other = GetApplication().newDocument(otherName.c_str());
    ASSERT_NE(other, nullptr);
    const auto key = DocumentRevisionKey::unknownModelMutation();
    const auto revisionBefore = other->collaborationRevisions().current(key);

    auto deniedCommit = other->collaborationRevisions().reservePublication(
        {}, {{key, std::nullopt}});
    ASSERT_TRUE(deniedCommit.ready());
    beginAtomicPresentationMutationTarget(document());
    const auto observations = deniedCommit.commit();
    EXPECT_TRUE(observations.empty());
    EXPECT_FALSE(deniedCommit.ready());
    EXPECT_EQ(other->collaborationRevisions().current(key), revisionBefore);
    endAtomicPresentationMutationTarget(document());

    auto deniedCancel = other->collaborationRevisions().reservePublication(
        {}, {{key, std::nullopt}});
    ASSERT_TRUE(deniedCancel.ready());
    beginAtomicPresentationMutationTarget(document());
    deniedCancel.cancel();
    EXPECT_FALSE(deniedCancel.ready());
    EXPECT_EQ(other->collaborationRevisions().current(key), revisionBefore);
    endAtomicPresentationMutationTarget(document());

    GetApplication().closeDocument(otherName.c_str());
}

TEST_F(CollaborationAuthorityRemovalTest,
       revisionAdmissionIsAtomicWithTheIndexedMutation)
{
    const auto otherName =
        GetApplication().getUniqueDocumentName("AtomicRevisionAdmissionOther");
    auto* other = GetApplication().newDocument(otherName.c_str());
    ASSERT_NE(other, nullptr);
    auto& index = other->collaborationRevisions();
    const auto revisionBefore =
        index.current(DocumentRevisionKey::unknownModelMutation());
    const auto identityBefore = index.documentIdentity();
    ASSERT_TRUE(identityBefore.has_value());

    auto bindBlocker = index.reservePublication({}, {});
    ASSERT_TRUE(bindBlocker.ready());
    std::atomic_bool bindStarted {false};
    std::atomic_bool bindRejected {false};
    std::thread bindWorker([&] {
        bindStarted.store(true, std::memory_order_release);
        try {
            index.bindDocumentIdentity(identityBefore->documentInstanceId,
                                       identityBefore->lifecycleEpoch + 1);
        }
        catch (const Base::Exception&) {
            bindRejected.store(true, std::memory_order_release);
        }
    });
    while (!bindStarted.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    beginAtomicPresentationMutationTarget(document());
    bindBlocker.cancel();
    bindWorker.join();
    EXPECT_TRUE(bindRejected.load(std::memory_order_acquire));
    const auto identityAfterDeniedBind = index.documentIdentity();
    ASSERT_TRUE(identityAfterDeniedBind.has_value());
    EXPECT_EQ(identityAfterDeniedBind->lifecycleEpoch,
              identityBefore->lifecycleEpoch);
    endAtomicPresentationMutationTarget(document());

    auto reserveBlocker = index.reservePublication({}, {});
    ASSERT_TRUE(reserveBlocker.ready());
    std::atomic_bool reserveStarted {false};
    std::atomic_bool reserveRejected {false};
    std::thread reserveWorker([&] {
        reserveStarted.store(true, std::memory_order_release);
        try {
            auto denied = index.reservePublication(
                {}, {{DocumentRevisionKey::unknownModelMutation(), std::nullopt}});
            denied.cancel();
        }
        catch (const Base::Exception&) {
            reserveRejected.store(true, std::memory_order_release);
        }
    });
    while (!reserveStarted.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    beginAtomicPresentationMutationTarget(document());
    reserveBlocker.cancel();
    reserveWorker.join();
    EXPECT_TRUE(reserveRejected.load(std::memory_order_acquire));
    EXPECT_EQ(index.current(DocumentRevisionKey::unknownModelMutation()), revisionBefore);
    endAtomicPresentationMutationTarget(document());

    auto afterBoundary = index.reservePublication({}, {});
    EXPECT_TRUE(afterBoundary.ready());
    afterBoundary.cancel();
    GetApplication().closeDocument(otherName.c_str());
}

TEST_F(CollaborationAuthorityRemovalTest, recomputeBecomesStableAfterPendingRemoval)
{
    auto* object = document().addObject("App::FeatureTest", "PendingRemoval");
    ASSERT_NE(object, nullptr);
    object->setStatus(ObjectStatus::PendingRecompute, true);
    document().removeObject(object);
    object->setStatus(ObjectStatus::PendingRecompute, false);

    int stableCalls = 0;
    auto stableConnection = document().signalBecameStable.connect([&](const Document&) {
        ++stableCalls;
        EXPECT_EQ(document().getObject("PendingRemoval"), nullptr);
        EXPECT_TRUE(document().getMutationReadiness().ready);
    });

    document().recompute();
    stableConnection.disconnect();

    EXPECT_EQ(stableCalls, 1);
    EXPECT_EQ(document().getObject("PendingRemoval"), nullptr);
}

TEST_F(CollaborationAuthorityRemovalTest,
       preparedMutationTargetRequeuesRejectedForeignPendingRemoval)
{
    const auto otherName =
        GetApplication().getUniqueDocumentName("PendingRemovalOther");
    auto* other = GetApplication().newDocument(otherName.c_str());
    ASSERT_NE(other, nullptr);
    auto* object = other->addObject("App::FeatureTest", "PendingRemoval");
    ASSERT_NE(object, nullptr);
    object->setStatus(ObjectStatus::PendingRecompute, true);
    other->removeObject(object);
    object->setStatus(ObjectStatus::PendingRecompute, false);

    int otherStableCalls = 0;
    auto stableConnection = other->signalBecameStable.connect([&](const Document&) {
        ++otherStableCalls;
        EXPECT_TRUE(other->getMutationReadiness().ready);
    });
    EXPECT_TRUE(other->getMutationReadiness().pendingRemoval);
    EXPECT_FALSE(other->getMutationReadiness().ready);
    EXPECT_FALSE(other->canWriteRecoverySnapshot());

    beginAtomicPresentationMutationTarget(document());
    EXPECT_NO_THROW(document().recompute());
    endAtomicPresentationMutationTarget(document());
    EXPECT_EQ(other->getObject("PendingRemoval"), object);
    EXPECT_TRUE(other->getMutationReadiness().pendingRemoval);
    EXPECT_FALSE(other->getMutationReadiness().ready);
    EXPECT_EQ(otherStableCalls, 0);

    document().recompute();

    EXPECT_EQ(other->getObject("PendingRemoval"), nullptr);
    EXPECT_FALSE(other->getMutationReadiness().pendingRemoval);
    EXPECT_TRUE(other->getMutationReadiness().ready);
    EXPECT_EQ(otherStableCalls, 1);
    stableConnection.disconnect();
    GetApplication().closeDocument(otherName.c_str());
}

TEST_F(CollaborationAuthorityRemovalTest,
       recomputeDrainsForeignPendingRemovalAndWakesThatDocument)
{
    const auto otherName =
        GetApplication().getUniqueDocumentName("PendingRemovalDrainOther");
    auto* other = GetApplication().newDocument(otherName.c_str());
    ASSERT_NE(other, nullptr);
    const auto laterName =
        GetApplication().getUniqueDocumentName("ZZPendingRemovalLaterDocument");
    auto* later = GetApplication().newDocument(laterName.c_str());
    ASSERT_NE(later, nullptr);
    auto* object = other->addObject("App::FeatureTest", "PendingRemoval");
    ASSERT_NE(object, nullptr);
    object->setStatus(ObjectStatus::PendingRecompute, true);
    other->removeObject(object);
    object->setStatus(ObjectStatus::PendingRecompute, false);

    int otherStableCalls = 0;
    bool deletionObserved = false;
    bool deletionObservedBlocked = false;
    bool deletionRecoveryBlocked = false;
    bool nestedCommitBusy = false;
    bool activeCommitBusy = false;
    bool laterCommitBusy = false;
    bool deletionCloseRejected = false;
    bool stableCloseRejected = false;
    bool deletionActiveCloseRejected = false;
    bool deletionLaterCloseRejected = false;
    bool stableActiveCloseRejected = false;
    bool stableLaterCloseRejected = false;
    bool concurrentDeletionCloseRejected = false;
    bool deletionSnapshotReadinessBlocked = false;
    int nestedRecomputeResult = -1;
    int activeStableCalls = 0;
    auto activeStableConnection = document().signalBecameStable.connect(
        [&](const Document&) {
            ++activeStableCalls;
            EXPECT_TRUE(document().getMutationReadiness().ready);
        });
    auto deletedConnection = other->signalDeletedObject.connect(
        [&](const DocumentObject&) {
            deletionObserved = true;
            const auto readiness = other->getMutationReadiness();
            deletionObservedBlocked = readiness.pendingRemoval && !readiness.ready;
            deletionRecoveryBlocked = !other->canWriteRecoverySnapshot();
            const auto activeReadiness = document().getMutationReadiness();
            const auto laterReadiness = later->getMutationReadiness();
            deletionSnapshotReadinessBlocked = activeReadiness.recomputing
                && !activeReadiness.ready && laterReadiness.recomputing
                && !laterReadiness.ready;
            nestedRecomputeResult = document().recompute();
            const auto attemptCommit = [](Document& target) {
                CollaborationCompatibilityMutation mutation;
                mutation.scope = CollaborationCompatibilityScope::UnknownModel;
                return target.collaborationService().commitCompatibilityMutation(
                    std::move(mutation), [] {});
            };
            nestedCommitBusy =
                attemptCommit(*other).status == DocumentCommitStatus::Busy;
            activeCommitBusy =
                attemptCommit(document()).status == DocumentCommitStatus::Busy;
            laterCommitBusy =
                attemptCommit(*later).status == DocumentCommitStatus::Busy;
            deletionCloseRejected =
                !GetApplication().closeDocument(otherName.c_str());
            deletionActiveCloseRejected =
                !GetApplication().closeDocument(document().getName());
            deletionLaterCloseRejected =
                !GetApplication().closeDocument(laterName.c_str());
            std::thread concurrentClose([&] {
                concurrentDeletionCloseRejected =
                    !GetApplication().closeDocument(otherName.c_str());
            });
            concurrentClose.join();
        });
    auto stableConnection = other->signalBecameStable.connect([&](const Document&) {
        ++otherStableCalls;
        EXPECT_EQ(other->getObject("PendingRemoval"), nullptr);
        EXPECT_TRUE(other->getMutationReadiness().ready);
        EXPECT_TRUE(document().getMutationReadiness().ready);
        EXPECT_TRUE(later->getMutationReadiness().ready);
        stableCloseRejected =
            !GetApplication().closeDocument(otherName.c_str());
        stableActiveCloseRejected =
            !GetApplication().closeDocument(document().getName());
        stableLaterCloseRejected =
            !GetApplication().closeDocument(laterName.c_str());
    });

    EXPECT_TRUE(other->getMutationReadiness().pendingRemoval);
    EXPECT_NO_THROW(document().recompute());

    stableConnection.disconnect();
    activeStableConnection.disconnect();
    deletedConnection.disconnect();
    EXPECT_EQ(otherStableCalls, 1);
    EXPECT_TRUE(deletionObserved);
    EXPECT_TRUE(deletionObservedBlocked);
    EXPECT_TRUE(deletionRecoveryBlocked);
    EXPECT_TRUE(nestedCommitBusy);
    EXPECT_TRUE(activeCommitBusy);
    EXPECT_TRUE(laterCommitBusy);
    EXPECT_TRUE(deletionCloseRejected);
    EXPECT_TRUE(stableCloseRejected);
    EXPECT_TRUE(deletionActiveCloseRejected);
    EXPECT_TRUE(deletionLaterCloseRejected);
    EXPECT_TRUE(stableActiveCloseRejected);
    EXPECT_TRUE(stableLaterCloseRejected);
    EXPECT_TRUE(concurrentDeletionCloseRejected);
    EXPECT_TRUE(deletionSnapshotReadinessBlocked);
    EXPECT_EQ(nestedRecomputeResult, 0);
    EXPECT_EQ(activeStableCalls, 1);
    EXPECT_EQ(other->getObject("PendingRemoval"), nullptr);
    EXPECT_TRUE(other->getMutationReadiness().ready);
    GetApplication().closeDocument(otherName.c_str());
    GetApplication().closeDocument(laterName.c_str());
}

TEST_F(CollaborationAuthorityRemovalTest,
       queuedPendingRemovalDoesNotPreventOrdinaryDocumentClose)
{
    const auto otherName =
        GetApplication().getUniqueDocumentName("QueuedRemovalClose");
    auto* other = GetApplication().newDocument(otherName.c_str());
    ASSERT_NE(other, nullptr);
    auto* object = other->addObject("App::FeatureTest", "PendingRemoval");
    ASSERT_NE(object, nullptr);
    object->setStatus(ObjectStatus::PendingRecompute, true);
    other->removeObject(object);
    object->setStatus(ObjectStatus::PendingRecompute, false);
    ASSERT_TRUE(other->getMutationReadiness().pendingRemoval);

    EXPECT_TRUE(GetApplication().closeDocument(otherName.c_str()));
    EXPECT_EQ(GetApplication().getDocument(otherName.c_str()), nullptr);
}

DocumentCommitResult commitStructuralStatus(
    Document& document,
    CollaborationCompatibilityCallback callback)
{
    CollaborationCompatibilityMutation mutation;
    mutation.scope = CollaborationCompatibilityScope::Structural;
    return document.collaborationService().commitCompatibilityMutation(
        std::move(mutation),
        std::move(callback));
}

std::atomic<unsigned int> foreignOwnerReads {0};
std::atomic<const DocumentObject*> foreignOwnerProbe {nullptr};

void countForeignOwnerRead(const DocumentObject* object)
{
    if (object == foreignOwnerProbe.load(std::memory_order_relaxed)) {
        foreignOwnerReads.fetch_add(1, std::memory_order_relaxed);
    }
}

TEST_F(CollaborationAuthorityRemovalTest, removingGroupAdmissionIgnoresForeignBacklinkOwners)
{
    auto* child = document().addObject<DocumentObject>("Child");
    ASSERT_NE(child, nullptr);
    auto* property = child->addDynamicProperty("App::PropertyString", "Extra");
    ASSERT_NE(property, nullptr);
    const auto localPath = Application::getTempFileName() + ".FCStd";
    const auto foreignPath = Application::getTempFileName() + ".FCStd";
    Base::ScopeGuard removeSavedFiles([&] {
        std::error_code error;
        std::filesystem::remove(localPath, error);
        std::filesystem::remove(foreignPath, error);
    });
    ASSERT_TRUE(document().saveAs(localPath.c_str()));
    const auto foreignName = GetApplication().getUniqueDocumentName("removalAdmissionForeign");
    auto* foreign = GetApplication().newDocument(foreignName.c_str());
    ASSERT_NE(foreign, nullptr);
    Base::ScopeGuard closeForeign([&] { GetApplication().closeDocument(foreignName.c_str()); });
    auto* foreignOwner = foreign->addObject<DocumentObject>("ForeignOwner");
    ASSERT_NE(foreignOwner, nullptr);
    auto* link = dynamic_cast<PropertyXLink*>(
        foreignOwner->addDynamicProperty("App::PropertyXLink", "Target"));
    ASSERT_NE(link, nullptr);
    ASSERT_TRUE(foreign->saveAs(foreignPath.c_str()));
    ASSERT_NO_THROW(link->setValue(child));
    foreignOwner->setStatus(ObjectStatus::Remove, true);
    Base::ScopeGuard restoreForeignStatus([&] {
        foreignOwner->setStatus(ObjectStatus::Remove, false);
    });

    auto attempt = [&] {
        CollaborationCompatibilityMutation mutation;
        mutation.scope = CollaborationCompatibilityScope::Structural;
        return document().collaborationService().commitCompatibilityMutationWithPolicy(
            std::move(mutation),
            [&] {
                foreignOwnerReads.store(0, std::memory_order_relaxed);
                foreignOwnerProbe.store(foreignOwner, std::memory_order_relaxed);
                Internal::documentObjectGetDocumentTestHook().store(&countForeignOwnerRead);
                Base::ScopeGuard reset([&] {
                    Internal::documentObjectGetDocumentTestHook().store(nullptr);
                    foreignOwnerProbe.store(nullptr, std::memory_order_relaxed);
                });
                property->setStatus(Property::Hidden, true);
            },
            CollaborationCompatibilityRecomputePolicy::Deferred);
    };

    const auto rejected = attempt();
    EXPECT_EQ(rejected.status, DocumentCommitStatus::ApplyFailed) << rejected.message;
    EXPECT_NE(rejected.message.find("kind=Restricted"), std::string::npos) << rejected.message;
    EXPECT_EQ(foreignOwnerReads.load(std::memory_order_relaxed), 0U);
    EXPECT_FALSE(property->testStatus(Property::Hidden));

    auto* group = document().addObject<DocumentObjectGroup>("RemovingGroup");
    ASSERT_NE(group, nullptr);
    ASSERT_FALSE(group->addObject(child).empty());
    group->setStatus(ObjectStatus::Remove, true);
    const auto accepted = attempt();
    group->setStatus(ObjectStatus::Remove, false);
    EXPECT_EQ(accepted.status, DocumentCommitStatus::Committed) << accepted.message;
    EXPECT_EQ(foreignOwnerReads.load(std::memory_order_relaxed), 0U);
    EXPECT_TRUE(property->testStatus(Property::Hidden));
}

TEST_F(CollaborationAuthorityRemovalTest, groundedPlacementAdmissionIgnoresForeignBacklinkOwners)
{
    auto* grounded = document().addObject<DocumentObject>("Grounded");
    ASSERT_NE(grounded, nullptr);
    auto* placement = grounded->addDynamicProperty("App::PropertyPlacement", "Placement");
    ASSERT_NE(placement, nullptr);
    const auto localPath = Application::getTempFileName() + ".FCStd";
    const auto foreignPath = Application::getTempFileName() + ".FCStd";
    Base::ScopeGuard removeSavedFiles([&] {
        std::error_code error;
        std::filesystem::remove(localPath, error);
        std::filesystem::remove(foreignPath, error);
    });
    ASSERT_TRUE(document().saveAs(localPath.c_str()));
    const auto foreignName = GetApplication().getUniqueDocumentName("groundAdmissionForeign");
    auto* foreign = GetApplication().newDocument(foreignName.c_str());
    ASSERT_NE(foreign, nullptr);
    Base::ScopeGuard closeForeign([&] { GetApplication().closeDocument(foreignName.c_str()); });
    auto* foreignOwner = foreign->addObject<DocumentObject>("ForeignOwner");
    ASSERT_NE(foreignOwner, nullptr);
    auto* foreignLink = dynamic_cast<PropertyXLink*>(
        foreignOwner->addDynamicProperty("App::PropertyXLink", "Target"));
    ASSERT_NE(foreignLink, nullptr);
    ASSERT_TRUE(foreign->saveAs(foreignPath.c_str()));
    ASSERT_NO_THROW(foreignLink->setValue(grounded));

    auto attempt = [&] {
        CollaborationCompatibilityMutation mutation;
        mutation.scope = CollaborationCompatibilityScope::Structural;
        return document().collaborationService().commitCompatibilityMutationWithPolicy(
            std::move(mutation),
            [&] {
                foreignOwnerReads.store(0, std::memory_order_relaxed);
                foreignOwnerProbe.store(foreignOwner, std::memory_order_relaxed);
                Internal::documentObjectGetDocumentTestHook().store(&countForeignOwnerRead);
                Base::ScopeGuard reset([&] {
                    Internal::documentObjectGetDocumentTestHook().store(nullptr);
                    foreignOwnerProbe.store(nullptr, std::memory_order_relaxed);
                });
                placement->setStatus(Property::ReadOnly, true);
            },
            CollaborationCompatibilityRecomputePolicy::Deferred);
    };

    const auto rejected = attempt();
    EXPECT_EQ(rejected.status, DocumentCommitStatus::ApplyFailed) << rejected.message;
    EXPECT_NE(rejected.message.find("kind=Restricted"), std::string::npos) << rejected.message;
    EXPECT_EQ(foreignOwnerReads.load(std::memory_order_relaxed), 0U);
    EXPECT_FALSE(placement->testStatus(Property::ReadOnly));

    auto* joint = document().addObject<DocumentObject>("GroundedJoint");
    ASSERT_NE(joint, nullptr);
    auto* link = dynamic_cast<PropertyLinkGlobal*>(
        joint->addDynamicProperty("App::PropertyLinkGlobal", "ObjectToGround"));
    ASSERT_NE(link, nullptr);
    link->setValue(grounded);
    const auto accepted = attempt();
    EXPECT_EQ(accepted.status, DocumentCommitStatus::Committed) << accepted.message;
    EXPECT_EQ(foreignOwnerReads.load(std::memory_order_relaxed), 0U);
    EXPECT_TRUE(placement->testStatus(Property::ReadOnly));
}

Property* staticFloat(DocumentObject& object)
{
    auto* property = object.getPropertyByName("Float");
    EXPECT_NE(property, nullptr);
    EXPECT_FALSE(property->testStatus(Property::PropDynamic));
    return property;
}

TEST_F(CollaborationAuthorityRemovalTest, quantityPathValueCompletesOrdinaryCommit)
{
    auto* object = document().addObject("App::FeatureTest", "Feature");
    ASSERT_NE(object, nullptr);
    auto* length = dynamic_cast<PropertyLength*>(
        object->addDynamicProperty("App::PropertyLength", "TestLength"));
    ASSERT_NE(length, nullptr);
    const ObjectIdentifier path(*length);

    const auto result = commitStructuralStatus(document(), [&] {
        length->setPathValue(path, Base::Quantity(12.0, Base::Unit::Length));
    });

    ASSERT_EQ(result.status, DocumentCommitStatus::Committed) << result.message;
    EXPECT_DOUBLE_EQ(length->getValue(), 12.0);
    EXPECT_EQ(length->getUnit(), Base::Unit::Length);
}

TEST_F(CollaborationAuthorityRemovalTest, staticPropertyStatusChangesOutsideACommit)
{
    auto* object = document().addObject("App::FeatureTest", "Feature");
    ASSERT_NE(object, nullptr);
    auto* property = staticFloat(*object);
    ASSERT_NE(property, nullptr);

    EXPECT_NO_THROW(property->setReadOnly(true));
    EXPECT_TRUE(property->isReadOnly());
    EXPECT_NO_THROW(property->setReadOnly(false));
    EXPECT_FALSE(property->isReadOnly());
}

TEST_F(CollaborationAuthorityRemovalTest, staticPropertyStatusChangesInsideACollaborativeCommit)
{
    auto* object = document().addObject("App::FeatureTest", "Feature");
    ASSERT_NE(object, nullptr);
    auto* property = staticFloat(*object);
    ASSERT_NE(property, nullptr);

    const auto result = commitStructuralStatus(document(), [&] {
        property->setReadOnly(true);
    });

    EXPECT_EQ(result.status, DocumentCommitStatus::Committed) << result.message;
    EXPECT_TRUE(property->isReadOnly());
    ASSERT_TRUE(document().undo());
    EXPECT_FALSE(property->isReadOnly());
    ASSERT_TRUE(document().redo());
    EXPECT_TRUE(property->isReadOnly());
}

TEST_F(CollaborationAuthorityRemovalTest, staticPropertyStatusRollsBackWhenTheTransactionAborts)
{
    auto* object = document().addObject("App::FeatureTest", "Feature");
    ASSERT_NE(object, nullptr);
    auto* property = staticFloat(*object);
    ASSERT_NE(property, nullptr);

    ASSERT_NE(document().openTransaction("static status"), 0);
    property->setReadOnly(true);
    property->setStatus(Property::Hidden, true);
    ASSERT_TRUE(property->isReadOnly());
    ASSERT_TRUE(property->testStatus(Property::Hidden));
    document().abortTransaction();

    EXPECT_FALSE(property->isReadOnly());
    EXPECT_FALSE(property->testStatus(Property::Hidden));
}

TEST_F(CollaborationAuthorityRemovalTest, abortedCollaborativeCommitRestoresStaticPropertyStatus)
{
    auto* object = document().addObject("App::FeatureTest", "Feature");
    ASSERT_NE(object, nullptr);
    auto* property = staticFloat(*object);
    ASSERT_NE(property, nullptr);

    bool changed = false;
    const auto result = commitStructuralStatus(document(), [&] {
        property->setReadOnly(true);
        changed = property->isReadOnly();
        throw std::runtime_error("abort after status");
    });

    EXPECT_EQ(result.status, DocumentCommitStatus::ApplyFailed) << result.message;
    EXPECT_NE(result.message.find("abort after status"), std::string::npos) << result.message;
    EXPECT_TRUE(changed) << result.message;
    EXPECT_FALSE(property->isReadOnly());
}

TEST_F(CollaborationAuthorityRemovalTest, undoOfAValueChangeLeavesALaterStaticStatusChange)
{
    auto* object = document().addObject("App::FeatureTest", "Feature");
    ASSERT_NE(object, nullptr);
    auto* feature = dynamic_cast<FeatureTest*>(object);
    ASSERT_NE(feature, nullptr);
    const double original = feature->Float.getValue();

    ASSERT_NE(document().openTransaction("value"), 0);
    feature->Float.setValue(original + 4.0);
    document().commitTransaction();
    feature->Float.setReadOnly(true);
    ASSERT_TRUE(feature->Float.isReadOnly());

    ASSERT_TRUE(document().undo());
    EXPECT_DOUBLE_EQ(feature->Float.getValue(), original);
    EXPECT_TRUE(feature->Float.isReadOnly());
}

TEST_F(CollaborationAuthorityRemovalTest, dynamicPropertyStatusStaysRestrictedInsideACollaborativeCommit)
{
    auto* object = document().addObject("App::FeatureTest", "Feature");
    ASSERT_NE(object, nullptr);
    auto* property = object->addDynamicProperty("App::PropertyString", "Extra");
    ASSERT_NE(property, nullptr);

    const auto result = commitStructuralStatus(document(), [&] {
        property->setReadOnly(true);
    });

    EXPECT_EQ(result.status, DocumentCommitStatus::ApplyFailed) << result.message;
    EXPECT_NE(result.message.find("kind=Restricted"), std::string::npos) << result.message;
    EXPECT_NE(result.message.find("mutation=propertyStatus"), std::string::npos) << result.message;
    EXPECT_FALSE(property->isReadOnly());
}

TEST_F(CollaborationAuthorityRemovalTest, addingADynamicPropertyStaysRestrictedInsideACollaborativeCommit)
{
    auto* object = document().addObject("App::FeatureTest", "Feature");
    ASSERT_NE(object, nullptr);

    const auto result = commitStructuralStatus(document(), [&] {
        if (!object->addDynamicProperty("App::PropertyString", "Extra")) {
            throw std::runtime_error("addDynamicProperty returned null");
        }
    });

    EXPECT_EQ(result.status, DocumentCommitStatus::ApplyFailed) << result.message;
    EXPECT_NE(result.message.find("kind=Restricted"), std::string::npos) << result.message;
    EXPECT_EQ(object->getPropertyByName("Extra"), nullptr);
}

constexpr std::string_view SetterSpanProbeOperationType = "App.Test.SetterSpanAdmissionProbe";

std::mutex setterSpanWaitMutex;
std::condition_variable setterSpanWaitCv;
std::atomic<std::thread::id> setterSpanExpectedThread {};
std::atomic<bool> setterSpanWaitObserved {false};

void recordSetterSpanWait()
{
    if (std::this_thread::get_id() != setterSpanExpectedThread.load(std::memory_order_acquire)) {
        return;
    }
    {
        std::lock_guard lock(setterSpanWaitMutex);
        setterSpanWaitObserved.store(true, std::memory_order_release);
    }
    setterSpanWaitCv.notify_all();
}

class SetterSpanWaitProbe final
{
public:
    explicit SetterSpanWaitProbe(std::thread::id expectedThread)
    {
        setterSpanWaitObserved.store(false, std::memory_order_release);
        setterSpanExpectedThread.store(expectedThread, std::memory_order_release);
        Internal::setAdmissionBlockedHookForTesting(&recordSetterSpanWait);
    }

    ~SetterSpanWaitProbe()
    {
        Internal::setAdmissionBlockedHookForTesting(nullptr);
        setterSpanExpectedThread.store(std::thread::id {}, std::memory_order_release);
    }

    SetterSpanWaitProbe(const SetterSpanWaitProbe&) = delete;
    SetterSpanWaitProbe& operator=(const SetterSpanWaitProbe&) = delete;

    [[nodiscard]] bool wait() const
    {
        std::unique_lock lock(setterSpanWaitMutex);
        return setterSpanWaitCv.wait_for(
            lock,
            tests::scaledTimeout(std::chrono::seconds(5)),
            [] { return setterSpanWaitObserved.load(std::memory_order_acquire); });
    }
};

struct SetterSpanApplyProbe
{
    std::atomic<int> calls {0};
};

std::mutex setterSpanProbeMutex;
std::unordered_map<std::string, std::shared_ptr<SetterSpanApplyProbe>> setterSpanProbes;

class SetterSpanProbeOperation final: public CollaborativeOperation
{
public:
    SetterSpanProbeOperation(std::string targetName,
                             std::string targetIdentity,
                             long newValue,
                             std::string token)
        : _targetName(std::move(targetName))
        , _targetIdentity(std::move(targetIdentity))
        , _newValue(newValue)
        , _token(std::move(token))
    {}

    [[nodiscard]] std::string_view typeId() const noexcept override
    {
        return SetterSpanProbeOperationType;
    }

    void apply(Document& document) const override
    {
        std::shared_ptr<SetterSpanApplyProbe> probe;
        {
            std::lock_guard lock(setterSpanProbeMutex);
            const auto found = setterSpanProbes.find(_token);
            if (found != setterSpanProbes.end()) {
                probe = found->second;
            }
        }
        if (probe) {
            probe->calls.fetch_add(1, std::memory_order_acq_rel);
        }
        auto* target = dynamic_cast<FeatureTest*>(document.getObject(_targetName.c_str()));
        if (!target || document.collaborationObjectIdentity(*target) != _targetIdentity) {
            throw std::runtime_error("setter-span probe target became stale");
        }
        target->Integer.setValue(_newValue);
    }

    [[nodiscard]] CollaborativePostconditionResult
    checkPostcondition(const Document& document) const override
    {
        const auto* target = dynamic_cast<const FeatureTest*>(
            document.getObject(_targetName.c_str()));
        return {target && document.collaborationObjectIdentity(*target) == _targetIdentity
                    && target->Integer.getValue() == _newValue,
                "setter-span probe integer must match prepared value"};
    }

private:
    std::string _targetName;
    std::string _targetIdentity;
    long _newValue;
    std::string _token;
};

void ensureSetterSpanProbeRegistered()
{
    static std::once_flag once;
    std::call_once(once, [] {
        static_cast<void>(Internal::CollaborativeOperationRegistrar::registerAdapter(
            std::string(SetterSpanProbeOperationType),
            [](const Document& document, const CollaborativeOperationIntent& intent) {
                const auto& targetName = intent.arguments.at("target");
                const long value = std::stol(intent.arguments.at("value"));
                const auto& token = intent.arguments.at("token");
                const auto* target = document.getObject(targetName.c_str());
                if (!target) {
                    throw std::invalid_argument("setter-span probe target missing");
                }
                const std::string identity = document.collaborationObjectIdentity(*target);
                const auto propKey = DocumentRevisionKey::objectProperty(targetName, "Integer");
                const auto modelKey = DocumentRevisionKey::objectModel(targetName);
                return CollaborativeOperationPreparation {
                    {DocumentRevisionKey::objectExistence(targetName),
                     modelKey,
                     propKey,
                     DocumentRevisionKey::objectStructure(targetName),
                     DocumentRevisionKey::unknownModelMutation()},
                    {modelKey, propKey},
                    {{modelKey, identity}, {propKey, identity}},
                    std::make_unique<const SetterSpanProbeOperation>(
                        targetName, identity, value, token)};
            }));
    });
}

std::atomic<std::thread::id> setterSpanGuiThreadId {};

bool setterSpanIsGuiThread()
{
    return std::this_thread::get_id() == setterSpanGuiThreadId.load(std::memory_order_acquire);
}

void setterSpanInvoke(std::function<void()>&& fn, bool)
{
    fn();
}

void setterSpanService(std::chrono::milliseconds)
{}

class ScopedSetterSpanGuiHooks final
{
public:
    ScopedSetterSpanGuiHooks()
    {
        setterSpanGuiThreadId.store(std::this_thread::get_id(), std::memory_order_release);
        _previous = Test::exchangeMainThreadSignalHooks(
            {&setterSpanIsGuiThread, &setterSpanInvoke, &setterSpanService});
    }

    ~ScopedSetterSpanGuiHooks()
    {
        static_cast<void>(Test::exchangeMainThreadSignalHooks(_previous));
        setterSpanGuiThreadId.store(std::thread::id {}, std::memory_order_release);
    }

    ScopedSetterSpanGuiHooks(const ScopedSetterSpanGuiHooks&) = delete;
    ScopedSetterSpanGuiHooks& operator=(const ScopedSetterSpanGuiHooks&) = delete;

private:
    Test::MainThreadSignalHooks _previous {};
};

TEST_F(CollaborationAuthorityRemovalTest,
       pythonBeforeChangeObserverWaitDrainsBeforePreparedEditAndRefusesStaleCommit)
{
    ensureSetterSpanProbeRegistered();
    auto* feature = document().addObject<FeatureTest>("Target");
    ASSERT_NE(feature, nullptr);
    feature->Integer.setValue(10);
    document().recompute();

    const auto propKey = DocumentRevisionKey::objectProperty("Target", "Integer");
    const auto revBefore = document().collaborationRevisions().current(propKey);

    auto session = document().collaborationService().beginEditSession("py-observer-784");
    auto probe = std::make_shared<SetterSpanApplyProbe>();
    const std::string token = std::string(document().getName()) + "-py-784";
    {
        std::lock_guard lock(setterSpanProbeMutex);
        setterSpanProbes[token] = probe;
    }
    struct ProbeCleanup
    {
        std::string key;
        ~ProbeCleanup()
        {
            std::lock_guard lock(setterSpanProbeMutex);
            setterSpanProbes.erase(key);
        }
    } cleanup {token};

    CollaborativeOperationIntent intent;
    intent.operationType = std::string(SetterSpanProbeOperationType);
    intent.arguments = {{"target", "Target"}, {"value", "50"}, {"token", token}};
    auto prepared = document().collaborationService().prepareEdit(
        session.sessionId(), "py-setter-overlap-check", intent, "issue-784-test");

    const std::string docName = document().getName();
    {
        Base::PyGILStateLocker gil;
        Base::Interpreter().runString(
            ("import FreeCAD, threading\n"
             "_fc784_entered = threading.Event()\n"
             "_fc784_release = threading.Event()\n"
             "_fc784_error = None\n"
             "class _Fc784Observer:\n"
             "    def slotBeforeChangeObject(self, obj, prop):\n"
             "        if obj.Document.Name == '"
             + docName
             + "' and prop == 'Integer':\n"
               "            _fc784_entered.set()\n"
               "            _fc784_release.wait(5.0)\n"
               "_fc784_obs = _Fc784Observer()\n"
               "FreeCAD.addDocumentObserver(_fc784_obs)\n")
                .c_str());
    }
    struct ObserverCleanup
    {
        ~ObserverCleanup()
        {
            Base::PyGILStateLocker gil;
            try {
                Base::Interpreter().runString(
                    "import FreeCAD\n"
                    "if '_fc784_release' in globals(): _fc784_release.set()\n"
                    "if '_fc784_obs' in globals(): FreeCAD.removeDocumentObserver(_fc784_obs)\n");
            }
            catch (...) {
            }
        }
    } observerCleanup;

    std::thread pySetter([&] {
        Base::PyGILStateLocker gil;
        try {
            Base::Interpreter().runString(
                ("import FreeCAD\n"
                 "FreeCAD.getDocument('"
                 + docName
                 + "').getObject('Target').Integer = 99\n")
                    .c_str());
        }
        catch (const Base::Exception& exc) {
            Base::Interpreter().runString(
                (std::string("_fc784_error = ") + "'" + exc.what() + "'\n").c_str());
        }
    });

    bool entered = false;
    {
        Base::PyGILStateLocker gil;
        Base::Interpreter().runString("_fc784_entered_ok = _fc784_entered.wait(5.0)\n");
        PyObject* mainMod = PyImport_AddModule("__main__");
        PyObject* flag = PyObject_GetAttrString(mainMod, "_fc784_entered_ok");
        entered = flag && PyObject_IsTrue(flag);
        Py_XDECREF(flag);
    }

    auto* lane = document().executionLane();
    ASSERT_NE(lane, nullptr);
    SetterSpanWaitProbe blocked(lane->ownerThreadId());

    DocumentCommitResult commitResult;
    std::thread committer([&] {
        commitResult = document().collaborationService().commitEdit(session.sessionId(), prepared);
    });

    const bool waitedOnSetter = entered && blocked.wait();
    const int applyCallsWhilePaused = probe->calls.load(std::memory_order_acquire);
    const long valueWhilePaused = feature->Integer.getValue();

    {
        Base::PyGILStateLocker gil;
        Base::Interpreter().runString("_fc784_release.set()\n");
    }
    pySetter.join();
    committer.join();

    ASSERT_TRUE(entered);
    EXPECT_TRUE(waitedOnSetter) << "prepared edit acquired target while Python setter was paused";
    EXPECT_EQ(applyCallsWhilePaused, 0) << "prepared edit ran apply() during paused Python setter";
    EXPECT_EQ(valueWhilePaused, 10) << "raw integer store changed while setter was paused";
    EXPECT_EQ(commitResult.status, DocumentCommitStatus::Conflict) << commitResult.message;
    EXPECT_EQ(probe->calls.load(std::memory_order_acquire), 0);
    EXPECT_EQ(feature->Integer.getValue(), 99);
    const auto revAfter = document().collaborationRevisions().current(propKey);
    EXPECT_GT(revAfter, revBefore);
    const auto conflict = std::find_if(
        commitResult.conflicts.begin(),
        commitResult.conflicts.end(),
        [&](const DocumentRevisionConflict& item) { return item.key == propKey; });
    ASSERT_NE(conflict, commitResult.conflicts.end());
    EXPECT_EQ(conflict->expected, revBefore);
    EXPECT_EQ(conflict->current, revAfter);
}

TEST_F(CollaborationAuthorityRemovalTest,
       nativeCppSetterObserverWaitDrainsForeignMutationTargetWithoutRawStoreOverlap)
{
    auto* feature = document().addObject<FeatureTest>("Target");
    ASSERT_NE(feature, nullptr);
    feature->Integer.setValue(10);

    std::promise<void> entered;
    auto enteredFuture = entered.get_future();
    std::promise<void> release;
    auto releaseFuture = release.get_future();
    bool signaled = false;

    auto connection = document().signalBeforeChangeObject.connect(
        [&](const DocumentObject& obj, const Property& prop) {
            if (&obj != feature || &prop != &feature->Integer || signaled) {
                return;
            }
            signaled = true;
            entered.set_value();
            releaseFuture.wait();
        });

    std::thread setter([&] { feature->Integer.setValue(77); });
    const auto timeout = tests::scaledTimeout(std::chrono::seconds(5));
    const bool setterPaused = enteredFuture.wait_for(timeout) == std::future_status::ready;

    std::atomic<bool> targetEntered {false};
    long observedDuringTarget = -1;
    std::promise<std::thread::id> targetIdPromise;
    auto targetIdFuture = targetIdPromise.get_future();
    std::promise<void> startTarget;
    auto startTargetFuture = startTarget.get_future();

    std::thread targetThread([&] {
        targetIdPromise.set_value(std::this_thread::get_id());
        startTargetFuture.wait();
        beginAtomicPresentationMutationTarget(document());
        targetEntered.store(true, std::memory_order_release);
        observedDuringTarget = feature->Integer.getValue();
        endAtomicPresentationMutationTarget(document());
    });

    SetterSpanWaitProbe blocked(targetIdFuture.get());
    startTarget.set_value();

    const bool targetWaited = setterPaused && blocked.wait();
    const bool enteredBeforeRelease = targetEntered.load(std::memory_order_acquire);
    const long valueBeforeRelease = feature->Integer.getValue();

    release.set_value();
    setter.join();
    targetThread.join();
    connection.disconnect();

    ASSERT_TRUE(setterPaused);
    EXPECT_TRUE(targetWaited);
    EXPECT_FALSE(enteredBeforeRelease);
    EXPECT_EQ(valueBeforeRelease, 10);
    EXPECT_TRUE(targetEntered.load(std::memory_order_acquire));
    EXPECT_EQ(observedDuringTarget, 77);
    EXPECT_EQ(feature->Integer.getValue(), 77);
}

TEST_F(CollaborationAuthorityRemovalTest,
       beforeChangeObserverCannotReenterMutationTargetOnSameThread)
{
    auto* feature = document().addObject<FeatureTest>("Target");
    ASSERT_NE(feature, nullptr);
    feature->Integer.setValue(10);

    bool sawBeforeChange = false;
    bool writeTargetRejected = false;
    bool readOnlyTargetRejected = false;
    auto connection = document().signalBeforeChangeObject.connect(
        [&](const DocumentObject& obj, const Property& prop) {
            if (&obj != feature || &prop != &feature->Integer) {
                return;
            }
            sawBeforeChange = true;
            try {
                beginAtomicPresentationMutationTarget(document());
                endAtomicPresentationMutationTarget(document());
            }
            catch (const Base::RuntimeError&) {
                writeTargetRejected = true;
            }
            try {
                beginCollaborationReadOnlyMutationTarget(document());
                endCollaborationReadOnlyMutationTarget(document());
            }
            catch (const Base::RuntimeError&) {
                readOnlyTargetRejected = true;
            }
        });

    EXPECT_NO_THROW(feature->Integer.setValue(33));
    connection.disconnect();

    EXPECT_TRUE(sawBeforeChange);
    EXPECT_TRUE(writeTargetRejected);
    EXPECT_TRUE(readOnlyTargetRejected);
    EXPECT_EQ(feature->Integer.getValue(), 33);
    EXPECT_NO_THROW({
        beginAtomicPresentationMutationTarget(document());
        endAtomicPresentationMutationTarget(document());
    });
}

TEST_F(CollaborationAuthorityRemovalTest,
       guiThreadRefusesMutationTargetImmediatelyWhileForeignSetterIsActive)
{
    auto* feature = document().addObject<FeatureTest>("Target");
    ASSERT_NE(feature, nullptr);
    feature->Integer.setValue(10);

    std::promise<void> entered;
    auto enteredFuture = entered.get_future();
    std::promise<void> release;
    auto releaseFuture = release.get_future();

    auto connection = document().signalBeforeChangeObject.connect(
        [&](const DocumentObject& obj, const Property& prop) {
            if (&obj != feature || &prop != &feature->Integer) {
                return;
            }
            entered.set_value();
            releaseFuture.wait();
        });

    std::thread setter([&] { feature->Integer.setValue(44); });
    const bool setterPaused =
        enteredFuture.wait_for(tests::scaledTimeout(std::chrono::seconds(5)))
        == std::future_status::ready;

    bool guiRejected = false;
    if (setterPaused) {
        ScopedSetterSpanGuiHooks gui;
        ASSERT_TRUE(DocumentWouldBlock::isGuiThread());
        try {
            beginAtomicPresentationMutationTarget(document());
            endAtomicPresentationMutationTarget(document());
        }
        catch (const Base::RuntimeError&) {
            guiRejected = true;
        }
    }

    release.set_value();
    setter.join();
    connection.disconnect();

    ASSERT_TRUE(setterPaused);
    EXPECT_TRUE(guiRejected);
    EXPECT_EQ(feature->Integer.getValue(), 44);
    EXPECT_NO_THROW({
        beginAtomicPresentationMutationTarget(document());
        endAtomicPresentationMutationTarget(document());
    });
}

TEST_F(CollaborationAuthorityRemovalTest,
       propertyTouchAndStatusObserversHoldSetterSpanUntilCompletion)
{
    auto* feature = document().addObject<FeatureTest>("Target");
    ASSERT_NE(feature, nullptr);

    {
        std::promise<void> entered;
        auto enteredFuture = entered.get_future();
        std::promise<void> release;
        auto releaseFuture = release.get_future();
        auto connection = feature->signalEarlyChanged.connect(
            [&](const DocumentObject&, const Property& prop) {
                if (&prop != &feature->Integer) {
                    return;
                }
                entered.set_value();
                releaseFuture.wait();
            });

        std::thread toucher([&] { feature->Integer.touch(); });
        const bool paused =
            enteredFuture.wait_for(tests::scaledTimeout(std::chrono::seconds(5)))
            == std::future_status::ready;

        std::promise<std::thread::id> idPromise;
        auto idFuture = idPromise.get_future();
        std::promise<void> startTarget;
        auto startTargetFuture = startTarget.get_future();
        std::atomic<bool> targetEntered {false};
        std::thread targetThread([&] {
            idPromise.set_value(std::this_thread::get_id());
            startTargetFuture.wait();
            beginAtomicPresentationMutationTarget(document());
            targetEntered.store(true, std::memory_order_release);
            endAtomicPresentationMutationTarget(document());
        });

        SetterSpanWaitProbe blocked(idFuture.get());
        startTarget.set_value();
        const bool waited = paused && blocked.wait();
        const bool enteredWhilePaused = targetEntered.load(std::memory_order_acquire);

        release.set_value();
        toucher.join();
        targetThread.join();
        connection.disconnect();

        ASSERT_TRUE(paused);
        EXPECT_TRUE(waited);
        EXPECT_FALSE(enteredWhilePaused);
        EXPECT_TRUE(targetEntered.load(std::memory_order_acquire));
    }

    {
        std::promise<void> entered;
        auto enteredFuture = entered.get_future();
        std::promise<void> release;
        auto releaseFuture = release.get_future();
        auto connection = GetApplication().signalChangePropertyEditor.connect(
            [&](const Document&, const Property& prop) {
                if (&prop != &feature->Integer) {
                    return;
                }
                entered.set_value();
                releaseFuture.wait();
            });

        std::thread statusSetter([&] { feature->Integer.setStatus(Property::ReadOnly, true); });
        const bool paused =
            enteredFuture.wait_for(tests::scaledTimeout(std::chrono::seconds(5)))
            == std::future_status::ready;

        std::promise<std::thread::id> idPromise;
        auto idFuture = idPromise.get_future();
        std::promise<void> startTarget;
        auto startTargetFuture = startTarget.get_future();
        std::atomic<bool> targetEntered {false};
        std::thread targetThread([&] {
            idPromise.set_value(std::this_thread::get_id());
            startTargetFuture.wait();
            beginAtomicPresentationMutationTarget(document());
            targetEntered.store(true, std::memory_order_release);
            endAtomicPresentationMutationTarget(document());
        });

        SetterSpanWaitProbe blocked(idFuture.get());
        startTarget.set_value();
        const bool waited = paused && blocked.wait();
        const bool enteredWhilePaused = targetEntered.load(std::memory_order_acquire);

        release.set_value();
        statusSetter.join();
        targetThread.join();
        connection.disconnect();

        ASSERT_TRUE(paused);
        EXPECT_TRUE(waited);
        EXPECT_FALSE(enteredWhilePaused);
        EXPECT_TRUE(targetEntered.load(std::memory_order_acquire));
        EXPECT_TRUE(feature->Integer.isReadOnly());
    }

    // purgeTouched() also acquires a setter span and enforces target admission.
    feature->Integer.touch();
    ASSERT_TRUE(feature->Integer.isTouched());
    beginCollaborationReadOnlyMutationTarget(document());
    EXPECT_THROW(feature->Integer.purgeTouched(), Base::RuntimeError);
    endCollaborationReadOnlyMutationTarget(document());
    EXPECT_TRUE(feature->Integer.isTouched());
    EXPECT_NO_THROW(feature->Integer.purgeTouched());
    EXPECT_FALSE(feature->Integer.isTouched());
}

TEST_F(CollaborationAuthorityRemovalTest,
       throwingBeforeChangeAndChangedObserversReleaseSetterSpan)
{
    auto* feature = document().addObject<FeatureTest>("Target");
    ASSERT_NE(feature, nullptr);
    feature->Integer.setValue(10);

    auto beforeConnection = document().signalBeforeChangeObject.connect(
        [&](const DocumentObject& obj, const Property& prop) {
            if (&obj == feature && &prop == &feature->Integer) {
                throw std::runtime_error("before-change failed");
            }
        });
    EXPECT_THROW(feature->Integer.setValue(88), std::runtime_error);
    beforeConnection.disconnect();
    EXPECT_EQ(feature->Integer.getValue(), 10);
    EXPECT_NO_THROW({
        beginAtomicPresentationMutationTarget(document());
        endAtomicPresentationMutationTarget(document());
    });

    auto changedConnection = feature->Integer.signalChanged.connect([](const Property&) {
        throw std::runtime_error("changed failed");
    });
    EXPECT_THROW(feature->Integer.setValue(89), std::runtime_error);
    changedConnection.disconnect();
    EXPECT_EQ(feature->Integer.getValue(), 89);
    EXPECT_NO_THROW({
        beginAtomicPresentationMutationTarget(document());
        endAtomicPresentationMutationTarget(document());
    });
}

TEST_F(CollaborationAuthorityRemovalTest,
       crossDocumentSetterDrainsBeforeForeignMutationTarget)
{
    const auto otherName = GetApplication().getUniqueDocumentName("CrossDocSetterOther");
    auto* other = GetApplication().newDocument(otherName.c_str());
    ASSERT_NE(other, nullptr);
    auto* feature = document().addObject<FeatureTest>("Target");
    ASSERT_NE(feature, nullptr);
    feature->Integer.setValue(10);

    std::promise<void> entered;
    auto enteredFuture = entered.get_future();
    std::promise<void> release;
    auto releaseFuture = release.get_future();
    auto connection = document().signalBeforeChangeObject.connect(
        [&](const DocumentObject& obj, const Property& prop) {
            if (&obj == feature && &prop == &feature->Integer) {
                entered.set_value();
                releaseFuture.wait();
            }
        });

    std::thread setter([&] { feature->Integer.setValue(55); });
    const bool paused =
        enteredFuture.wait_for(tests::scaledTimeout(std::chrono::seconds(5)))
        == std::future_status::ready;

    std::promise<std::thread::id> idPromise;
    auto idFuture = idPromise.get_future();
    std::promise<void> startTarget;
    auto startTargetFuture = startTarget.get_future();
    std::atomic<bool> targetEntered {false};
    std::thread targetThread([&] {
        idPromise.set_value(std::this_thread::get_id());
        startTargetFuture.wait();
        beginAtomicPresentationMutationTarget(*other);
        targetEntered.store(true, std::memory_order_release);
        endAtomicPresentationMutationTarget(*other);
    });

    SetterSpanWaitProbe blocked(idFuture.get());
    startTarget.set_value();
    const bool waited = paused && blocked.wait();
    const bool enteredBeforeRelease = targetEntered.load(std::memory_order_acquire);

    release.set_value();
    setter.join();
    targetThread.join();
    connection.disconnect();

    ASSERT_TRUE(paused);
    EXPECT_TRUE(waited);
    EXPECT_FALSE(enteredBeforeRelease);
    EXPECT_TRUE(targetEntered.load(std::memory_order_acquire));
    EXPECT_EQ(feature->Integer.getValue(), 55);
    GetApplication().closeDocument(otherName.c_str());
}

TEST_F(CollaborationAuthorityRemovalTest,
       readOnlyTargetCannotNestWhileOwnerSetterIsActive)
{
    auto* feature = document().addObject<FeatureTest>("Target");
    ASSERT_NE(feature, nullptr);
    feature->Integer.setValue(10);

    beginAtomicPresentationMutationTarget(document());
    {
        CollaborationPropertyMutationScope ownerSetter(document());
        EXPECT_THROW(beginCollaborationReadOnlyMutationTarget(document()), Base::RuntimeError);
    }
    EXPECT_NO_THROW({
        beginCollaborationReadOnlyMutationTarget(document());
        endCollaborationReadOnlyMutationTarget(document());
    });
    endAtomicPresentationMutationTarget(document());

    // A real property setter inside an admitted compatibility commit succeeds cleanly.
    const auto commitResult = document().collaborationService().commitCompatibilityMutation(
        {CollaborationCompatibilityScope::ObjectModel,
         "Target",
         document().collaborationObjectIdentity(*feature),
         "Integer"},
        [&] { feature->Integer.setValue(66); });
    EXPECT_EQ(commitResult.status, DocumentCommitStatus::Committed) << commitResult.message;
    EXPECT_EQ(feature->Integer.getValue(), 66);
}

TEST_F(CollaborationAuthorityRemovalTest,
       mutationTargetWaitReleasesGilForForeignPropertySetter)
{
    auto* feature = document().addObject<FeatureTest>("Target");
    ASSERT_NE(feature, nullptr);
    feature->Integer.setValue(10);

    std::promise<void> entered;
    auto enteredFuture = entered.get_future();
    std::promise<void> release;
    auto releaseFuture = release.get_future();
    auto connection = document().signalBeforeChangeObject.connect(
        [&](const DocumentObject& obj, const Property& prop) {
            if (&obj == feature && &prop == &feature->Integer) {
                entered.set_value();
                releaseFuture.wait();
            }
        });

    std::thread setter([&] { feature->Integer.setValue(123); });
    const bool paused =
        enteredFuture.wait_for(tests::scaledTimeout(std::chrono::seconds(5)))
        == std::future_status::ready;

    std::promise<std::thread::id> idPromise;
    auto idFuture = idPromise.get_future();
    std::promise<void> startTarget;
    auto startTargetFuture = startTarget.get_future();
    std::promise<void> gilAcquired;
    auto gilFuture = gilAcquired.get_future();

    Base::PyGILStateLocker gil;
    Base::PyGILStateRelease releaseMainGil;

    std::thread targetThread([&] {
        idPromise.set_value(std::this_thread::get_id());
        startTargetFuture.wait();
        Base::PyGILStateLocker workerGil;
        beginAtomicPresentationMutationTarget(document());
        endAtomicPresentationMutationTarget(document());
    });

    SetterSpanWaitProbe blocked(idFuture.get());
    startTarget.set_value();
    const bool waited = paused && blocked.wait();

    std::thread gilContender([&] {
        Base::PyGILStateLocker contenderGil;
        gilAcquired.set_value();
    });
    const bool gilAcquiredWhileWaiting =
        gilFuture.wait_for(tests::scaledTimeout(std::chrono::seconds(5)))
        == std::future_status::ready;

    release.set_value();
    setter.join();
    targetThread.join();
    gilContender.join();
    connection.disconnect();

    ASSERT_TRUE(paused);
    EXPECT_TRUE(waited);
    EXPECT_TRUE(gilAcquiredWhileWaiting);
    EXPECT_EQ(feature->Integer.getValue(), 123);
}

class OpenSpanProbeProperty final: public PropertyInteger,
                                   public AtomicPropertyChangeInterface<OpenSpanProbeProperty>
{
public:
    using atomic_change = AtomicPropertyChangeInterface<OpenSpanProbeProperty>::AtomicPropertyChange;
    friend atomic_change;

    void beginOpenSpan()
    {
        aboutToSetValue();
    }

    void finishOpenSpan()
    {
        hasSetValue();
    }

    void openAndCancelAtomic()
    {
        atomic_change outer(*this);
        {
            atomic_change inner(*this);
            inner.cancel();
        }
        outer.cancel();
    }

    bool failCompletion {false};

protected:
    void hasSetValue() override
    {
        if (failCompletion) {
            throw std::runtime_error("property completion failed");
        }
        PropertyInteger::hasSetValue();
    }
};

TEST_F(CollaborationAuthorityRemovalTest, unownedNotificationFailureLeavesAdmissionAvailable)
{
    auto* feature = document().addObject<FeatureTest>("Target");
    ASSERT_NE(feature, nullptr);
    OpenSpanProbeProperty probe;
    probe.setContainer(feature);

    EXPECT_THROW(
        [&] {
            probe.beginOpenSpan();
            throw std::runtime_error("aborted before hasSetValue");
        }(),
        std::runtime_error);
    EXPECT_NO_THROW({
        beginAtomicPresentationMutationTarget(document());
        endAtomicPresentationMutationTarget(document());
    });
}

TEST_F(CollaborationAuthorityRemovalTest, atomicGroupCompletionFailureReleasesPendingSpan)
{
    auto* feature = document().addObject<FeatureTest>("Target");
    ASSERT_NE(feature, nullptr);
    OpenSpanProbeProperty probe;
    probe.setContainer(feature);

    OpenSpanProbeProperty::atomic_change outer(probe, false);
    {
        OpenSpanProbeProperty::atomic_change inner(probe);
    }
    // The first change was opened by the nested guard but owned by the outer group.
    EXPECT_THROW({
        beginAtomicPresentationMutationTarget(document());
        endAtomicPresentationMutationTarget(document());
    }, Base::RuntimeError);

    probe.failCompletion = true;
    EXPECT_THROW(outer.tryInvoke(), std::runtime_error);
    EXPECT_NO_THROW({
        beginAtomicPresentationMutationTarget(document());
        endAtomicPresentationMutationTarget(document());
    });
}

TEST_F(CollaborationAuthorityRemovalTest,
       propertyMutationScopeUnwindsDanglingSpansAndSupportsOwnerLaneHop)
{
    auto* feature = document().addObject<FeatureTest>("Target");
    ASSERT_NE(feature, nullptr);

    // Null scope is inert and does not block admission.
    {
        CollaborationPropertyMutationScope inert(nullptr);
        EXPECT_NO_THROW({
            beginAtomicPresentationMutationTarget(document());
            endAtomicPresentationMutationTarget(document());
        });
    }

    // Nested scopes keep admission out until the outermost scope exits.
    {
        CollaborationPropertyMutationScope outer(document());
        EXPECT_THROW(beginAtomicPresentationMutationTarget(document()), Base::RuntimeError);
        {
            CollaborationPropertyMutationScope inner(&document());
            EXPECT_THROW(beginAtomicPresentationMutationTarget(document()), Base::RuntimeError);
        }
        EXPECT_THROW(beginAtomicPresentationMutationTarget(document()), Base::RuntimeError);
    }
    EXPECT_NO_THROW({
        beginAtomicPresentationMutationTarget(document());
        endAtomicPresentationMutationTarget(document());
    });

    // Watermark unwinds a pending aboutToSetValue() span when an exception skips hasSetValue().
    OpenSpanProbeProperty probe;
    probe.setContainer(feature);
    Property::ValueChangeGuard valueChange(probe);
    EXPECT_THROW(
        [&] {
            CollaborationPropertyMutationScope scope(document());
            probe.beginOpenSpan();
            // Standalone property destruction while another span is pending must not disturb it.
            {
                PropertyInteger standalone;
                standalone.setValue(1);
            }
            throw std::runtime_error("aborted before hasSetValue");
        }(),
        std::runtime_error);
    EXPECT_NO_THROW({
        beginAtomicPresentationMutationTarget(document());
        endAtomicPresentationMutationTarget(document());
    });

    // AtomicPropertyChange::cancel() releases its pending span cleanly.
    probe.openAndCancelAtomic();
    EXPECT_NO_THROW({
        beginAtomicPresentationMutationTarget(document());
        endAtomicPresentationMutationTarget(document());
    });

    // Deleting a property while its pending span is open releases the span via ~Property().
    {
        auto doomed = std::make_unique<OpenSpanProbeProperty>();
        doomed->setContainer(feature);
        Property::ValueChangeGuard valueChange(*doomed);
        doomed->beginOpenSpan();
        EXPECT_THROW(beginAtomicPresentationMutationTarget(document()), Base::RuntimeError);
        doomed.reset();
    }
    EXPECT_NO_THROW({
        beginAtomicPresentationMutationTarget(document());
        endAtomicPresentationMutationTarget(document());
    });

    // Thread exit cleans up an unclosed pending span and unblocks waiting target admission.
    std::promise<void> leakedEntered;
    auto leakedEnteredFuture = leakedEntered.get_future();
    std::promise<void> allowExit;
    auto allowExitFuture = allowExit.get_future();
    std::thread leakyWorker([&] {
        Internal::beginPropertyValueMutationAdmission(&document(), &feature->Integer, true);
        leakedEntered.set_value();
        allowExitFuture.wait();
    });
    ASSERT_EQ(leakedEnteredFuture.wait_for(tests::scaledTimeout(std::chrono::seconds(5))),
              std::future_status::ready);

    std::promise<std::thread::id> waiterId;
    auto waiterIdFuture = waiterId.get_future();
    std::promise<void> startWaiter;
    auto startWaiterFuture = startWaiter.get_future();
    std::atomic<bool> waiterEntered {false};
    std::thread waiter([&] {
        waiterId.set_value(std::this_thread::get_id());
        startWaiterFuture.wait();
        beginAtomicPresentationMutationTarget(document());
        waiterEntered.store(true, std::memory_order_release);
        endAtomicPresentationMutationTarget(document());
    });
    SetterSpanWaitProbe blocked(waiterIdFuture.get());
    startWaiter.set_value();
    EXPECT_TRUE(blocked.wait());
    EXPECT_FALSE(waiterEntered.load(std::memory_order_acquire));
    allowExit.set_value();
    leakyWorker.join();
    waiter.join();
    EXPECT_TRUE(waiterEntered.load(std::memory_order_acquire));

    // Null arguments to internal begin/end helpers are safe no-ops.
    EXPECT_NO_THROW(Internal::beginPropertyValueMutationAdmission(nullptr, &feature->Integer, true));
    EXPECT_NO_THROW(Internal::beginPropertyValueMutationAdmission(&document(), nullptr, true));
    EXPECT_NO_THROW(Internal::endPropertyValueMutationAdmission(nullptr));

    // Foreign thread and owner-lane hop enforcement while a target is active.
    auto* lane = document().executionLane();
    ASSERT_NE(lane, nullptr);
    beginAtomicPresentationMutationTarget(document());
    bool foreignRejected = false;
    std::thread foreign([&] {
        try {
            CollaborationPropertyMutationScope scope(document());
        }
        catch (const Base::RuntimeError&) {
            foreignRejected = true;
        }
    });
    foreign.join();
    EXPECT_TRUE(foreignRejected);
    bool laneHopAdmitted = false;
    lane->dispatchToOwner([&] {
        CollaborationPropertyMutationScope scope(document());
        CollaborationPropertyMutationScope nested(document());
        laneHopAdmitted = true;
    });
    EXPECT_TRUE(laneHopAdmitted);
    endAtomicPresentationMutationTarget(document());
}

TEST_F(CollaborationAuthorityRemovalTest,
       setterObserverSynchronousFeatureRecomputeCompletes)
{
    auto* feature = document().addObject<FeatureTest>("Target");
    ASSERT_NE(feature, nullptr);
    feature->Integer.setValue(10);
    feature->enforceRecompute();
    const long executionsBefore = feature->ExecCount.getValue();

    bool observerRan = false;
    bool recomputed = false;
    auto connection = document().signalBeforeChangeObject.connect(
        [&](const DocumentObject& obj, const Property& prop) {
            if (&obj != feature || &prop != &feature->Integer) {
                return;
            }
            observerRan = true;
            recomputed = feature->recomputeFeature(false);
        });

    EXPECT_NO_THROW(feature->Integer.setValue(77));
    connection.disconnect();

    EXPECT_TRUE(observerRan);
    EXPECT_TRUE(recomputed);
    EXPECT_EQ(feature->Integer.getValue(), 77);
    EXPECT_EQ(feature->ExecCount.getValue(), executionsBefore + 1);
    EXPECT_FALSE(atomicPresentationMutationAdmissionActive());
}

TEST_F(CollaborationAuthorityRemovalTest,
       setterObserverSynchronousDocumentRecomputeCompletes)
{
    auto* feature = document().addObject<FeatureTest>("Target");
    ASSERT_NE(feature, nullptr);
    feature->Integer.setValue(10);
    feature->enforceRecompute();
    const long executionsBefore = feature->ExecCount.getValue();

    bool observerRan = false;
    auto connection = document().signalBeforeChangeObject.connect(
        [&](const DocumentObject& obj, const Property& prop) {
            if (&obj != feature || &prop != &feature->Integer) {
                return;
            }
            observerRan = true;
            document().recompute();
        });

    EXPECT_NO_THROW(feature->Integer.setValue(88));
    connection.disconnect();

    EXPECT_TRUE(observerRan);
    EXPECT_EQ(feature->Integer.getValue(), 88);
    EXPECT_EQ(feature->ExecCount.getValue(), executionsBefore + 1);
    EXPECT_FALSE(atomicPresentationMutationAdmissionActive());
}

TEST_F(CollaborationAuthorityRemovalTest,
       setterObserverGuiSynchronousFeatureRecomputeCompletes)
{
    auto* feature = document().addObject<FeatureTest>("Target");
    ASSERT_NE(feature, nullptr);
    feature->Integer.setValue(10);
    feature->enforceRecompute();
    const long executionsBefore = feature->ExecCount.getValue();

    ScopedSetterSpanGuiHooks gui;
    ASSERT_TRUE(DocumentWouldBlock::isGuiThread());
    bool observerRan = false;
    bool recomputed = false;
    auto connection = document().signalBeforeChangeObject.connect(
        [&](const DocumentObject& obj, const Property& prop) {
            if (&obj != feature || &prop != &feature->Integer) {
                return;
            }
            observerRan = true;
            recomputed = feature->recomputeFeature(false);
        });

    EXPECT_NO_THROW(feature->Integer.setValue(55));
    connection.disconnect();

    EXPECT_TRUE(observerRan);
    EXPECT_TRUE(recomputed);
    EXPECT_EQ(feature->Integer.getValue(), 55);
    EXPECT_EQ(feature->ExecCount.getValue(), executionsBefore + 1);
    EXPECT_FALSE(atomicPresentationMutationAdmissionActive());
}

}  // namespace
}  // namespace App
